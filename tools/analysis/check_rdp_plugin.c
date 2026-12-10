/* ROM-free check through the same loader and raw RDP/VI path as a game. */
#include "host.h"
#include "hq2x.h"
#include "rdp_tile.h"
#include "renderer.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

uint64_t recomp_game_monotonic(void) {
    return recomp_monotonic_ns();
}

static bool capture_is_red(const char *path) {
    FILE *file = fopen(path, "rb");
    if (!file)
        return false;
    unsigned width, height;
    uint8_t rgb[3];
    bool ok = fscanf(file, "P6\n%u %u\n255", &width, &height) == 2 && fgetc(file) == '\n' && width > 1 && height > 1 &&
              width <= 8192 && height <= 8192 &&
              fseek(file, (long)(3 * ((height / 2) * width + width / 2)), SEEK_CUR) == 0 &&
              fread(rgb, 1, sizeof(rgb), file) == sizeof(rgb) && rgb[0] >= 240 && rgb[1] < 16 && rgb[2] < 16;
    fclose(file);
    return ok;
}

/* Compare a 4x4 region of the displayed image with the actual RGBA16
 * framebuffer. Two native pixels of context cover both HQ2x neighborhoods. */
static bool check_upscaled_region(Runtime *rt, const char *path, uint32_t fb, unsigned x0, unsigned y0) {
    uint8_t native[8][8][4];
    uint32_t filtered[16][16], twice[32][32];
    for (unsigned y = 0; y < 8; y++)
        for (unsigned x = 0; x < 8; x++) {
            uint32_t address = fb + 2 * ((y0 + y - 2) * 320 + x0 + x - 2);
            pixel16(recomp_load16(rt, 0x80000000u | address), native[y][x], false);
            native[y][x][3] = 255;
        }
    const char *option = getenv("RECOMP_SOFTWARE_HQ2X");
    bool hq2x = !option || strcmp(option, "0");
    unsigned scale = option && !strcmp(option, "2") ? 4 : 2;
    if (hq2x)
        recomp_hq2x(&native[0][0][0], 8, 8, false, false, &filtered[0][0]);
    if (scale == 4)
        recomp_hq2x((const uint8_t *)filtered, 16, 16, false, false, &twice[0][0]);
    FILE *file = fopen(path, "rb");
    if (!file)
        return false;
    unsigned w, h;
    bool ok = fscanf(file, "P6\n%u %u\n255", &w, &h) == 2 && fgetc(file) == '\n' && w == 320 * scale && h == 240 * scale;
    long start = ftell(file);
    unsigned span = 4 * scale;
    for (unsigned y = 0; ok && y < span; y++) {
        uint8_t row[16][3];
        ok = start >= 0 && fseek(file, start + 3L * ((scale * y0 + y) * w + scale * x0), SEEK_SET) == 0 &&
             fread(row, sizeof(row[0]), span, file) == span;
        for (unsigned x = 0; ok && x < span; x++) {
            const uint8_t *expected = native[y / scale + 2][x / scale + 2];
            if (scale == 4)
                expected = (const uint8_t *)&twice[y + 8][x + 8];
            else if (hq2x)
                expected = (const uint8_t *)&filtered[y + 4][x + 4];
            ok = memcmp(row[x], expected, 3) == 0;
        }
    }
    fclose(file);
    return ok;
}

static bool check_software_samples(RecompRenderer *renderer, Runtime *rt, const char *path, uint32_t list, uint32_t fb,
                                   const RecompViRegisters *vi) {
    const uint32_t depth = 0x40000, pixel = (10 * 320 + 10) * 2;
    const uint32_t color_pixel = 0x80000000u | (fb + pixel), depth_pixel = 0x80000000u | (depth + pixel);
    const uint32_t commands[] = {
        0xfe000000, depth,      /* Depth image. */
        0xef000000, 0x34,       /* Compare and update depth using primitive Z. */
        0xfc000000, 0xc3,       /* Combine primitive RGB and alpha. */
        0xee000000, 0x20000000, /* Near green triangle. */
        0xfa000000, 0x00ff00ff, 0xc800002b, 0x00280028, 0x000ac000, 0xffff0000, 0x000a0000,
        0,          0,          0,          0xee000000, 0x60000000, /* Repeat the same triangle farther away in blue. */
        0xfa000000, 0x0000ffff, 0xc800002b, 0x00280028, 0x000ac000, 0xffff0000, 0x000a0000,
        0,          0,          0,          0xe9000000, 0,
    };
    /* The triangle covers (10.25, 10.25) and misses the native center at
     * (10.5, 10.5). The guest color and depth samples must both survive. */
    recomp_store16(rt, depth_pixel, 0xfffc);
    for (size_t i = 0; i < sizeof(commands) / sizeof(*commands); i++)
        recomp_store32(rt, 0x80000000u | (list + (uint32_t)i * 4), commands[i]);
    if (!recomp_renderer_submit_rdp(renderer, list, list + sizeof(commands), vi, fb) ||
        recomp_load16(rt, color_pixel) != 0xf801 || recomp_load16(rt, depth_pixel) != 0xfffc)
        return false;

    /* The 2x image must also include CPU writes to the native framebuffer. */
    recomp_store16(rt, color_pixel + 2, 0x003f);
    return recomp_renderer_present(renderer) && recomp_renderer_capture(renderer, path) &&
           check_upscaled_region(rt, path, fb, 9, 9);
}

/* At y=20.5 this triangle covers seven native centers. Alternate passing
 * and failing Z across a full group and a tail, with guard pixels at both ends. */
static bool check_depth_span(RecompRenderer *renderer, Runtime *rt, uint32_t list, uint32_t fb,
                             const RecompViRegisters *vi, bool alias) {
    const uint32_t depth = alias ? fb - 2 : 0x40000;
    const uint32_t first = 0x80000000u + 2 * (20 * 320 + 18);
    const uint32_t commands[] = {
        0xfe000000, depth,      0xef000000, alias ? 0x14 : 0x34, 0xfc000000,
        0xc3,       0xee000000, 0x20000000, 0xfa000000,          0x00ff00ff,
        0xc8000054, 0x00500050, 33u << 16,  0xfff20000,          19u << 16,
        0,          0,          0,          0xe9000000,          0,
    };
    for (unsigned i = 0; i < 9; i++) {
        recomp_store16(rt, fb + first + 2 * i, 0xf801);
        if (!alias)
            recomp_store16(rt, depth + first + 2 * i, (i & 1) ? 0xfffc : 0);
    }
    for (size_t i = 0; i < sizeof(commands) / sizeof(*commands); i++)
        recomp_store32(rt, 0x80000000u | (list + (uint32_t)i * 4), commands[i]);
    if (!recomp_renderer_submit_rdp(renderer, list, list + sizeof(commands), vi, fb))
        return false;
    /* With Z one halfword behind color, each green store rejects the next
     * lane. Pre-reading all Z samples would incorrectly turn it green too. */
    for (unsigned i = 0; i < 9; i++) {
        if (recomp_load16(rt, fb + first + 2 * i) != ((i & 1) ? 0x07c1 : 0xf801))
            return false;
        if (!alias && recomp_load16(rt, depth + first + 2 * i) != ((i & 1) ? 0x0ffc : 0))
            return false;
    }
    return true;
}

enum TestTexture { TEST_RGBA16, TEST_CI4, TEST_RGBA32 };

/* Reload the tile, changing just its palette or its second TMEM bank for
 * indexed and RGBA32 inputs. Check the native pixels and upscaled scanout. */
static bool check_software_texture(RecompRenderer *s, Runtime *rt, const char *path, uint32_t list, uint32_t fb,
                                   const RecompViRegisters *vi, enum TestTexture format, bool invert) {
    const uint32_t image = 0x1fe000, palette = image + 128;
    const unsigned type = format == TEST_CI4 ? (2u << 21) : (format == TEST_RGBA32 ? 3u : 2u) << 19;
    /* RGBA32 crosses the end of both banks. CI4 uses palette two. */
    bool wrapped = format == TEST_RGBA32;
    const unsigned tmem = wrapped ? 255 : 0;
    /* For RGBA32, shift S by one, wrap it from -1, and mirror T from row 3. */
    const unsigned modes = wrapped ? 0x00248021 : 0x00280200;
    const unsigned other = 0xef200000 | (format == TEST_CI4 ? 0x8000u : 0u);
    const uint32_t commands[][2] = {
        {0xfd100001, palette},
        {0xf5100120, 0},
        {0xf0000000, 0x00004000}, /* Two RGBA5551 palette entries. */
        {0xfd000003 | type, image},
        {0xf5000200 | type | tmem, modes},
        {0xf4000000, 0x0000c00c},
        {0xf2000000, 0x0000c00c},
        {other, 0},
        {0xe404c04c, 0x00040040}, /* Copy to native pixels (16,16) through (19,19). */
        {wrapped ? 0xffc00060 : 0, wrapped ? 0x20000400 : 0x10000400},
        {0xe9000000, 0},
    };
    const unsigned mirror_rows[8] = {6, 7, 7, 6, 5, 4, 3, 2};
    recomp_store16(rt, 0x80000000u | palette, invert ? 0xffff : 1);
    recomp_store16(rt, 0x80000000u | (palette + 2), invert ? 1 : 0xffff);
    uint8_t source[16][4];
    for (unsigned i = 0; i < 16; i++) {
        bool diagonal = i % 4 > i / 4;
        uint8_t intensity = (diagonal != invert) ? 255 : 0;
        source[i][0] = source[i][1] = format == TEST_RGBA32 ? 0 : intensity;
        source[i][2] = intensity;
        source[i][3] = 255;
        if (format == TEST_CI4) {
            if (!(i & 1)) {
                unsigned next = (i + 1) % 4 > i / 4;
                recomp_store8(rt, 0x80000000u | (image + i / 2), (diagonal << 4) | next);
            }
        } else if (format == TEST_RGBA32)
            recomp_store32(rt, 0x80000000u | (image + i * 4), (uint32_t)intensity << 8 | 255);
        else
            recomp_store16(rt, 0x80000000u | (image + i * 2), intensity ? 0xffff : 1);
    }
    for (unsigned i = 0; i < sizeof(commands) / sizeof(*commands); i++) {
        uint32_t address = 0x80000000u | (list + i * 8);
        recomp_store32(rt, address, commands[i][0]);
        recomp_store32(rt, address + 4, commands[i][1]);
    }
    if (!recomp_renderer_submit_rdp(s, list, list + sizeof(commands), vi, fb) || !recomp_renderer_present(s) ||
        !recomp_renderer_capture(s, path))
        return false;
    for (unsigned i = 0; i < 16; i++) {
        uint32_t address = fb + 2 * ((16 + i / 4) * 320 + 16 + i % 4);
        unsigned j = wrapped ? (mirror_rows[2 * (i / 4)] / 2) * 4 + ((i + 3) % 4) : i;
        unsigned expected = (source[j][0] >> 3) << 11 | (source[j][1] >> 3) << 6 | (source[j][2] >> 3) << 1 | 1;
        if (recomp_load16(rt, 0x80000000u | address) != expected)
            return false;
    }
    return check_upscaled_region(rt, path, fb, 16, 16);
}

/* Draw a shaded, textured triangle into RGBA32 so both RGB and alpha are observable.
 * Check saturation in both color cycles and all three paths through the fog blender. */
static bool check_software_combiner(RecompRenderer *s, Runtime *rt, uint32_t list, const RecompViRegisters *vi) {
    const uint32_t fb = 0x200000, image = 0x1fe000;
    RecompViRegisters rgba_vi = *vi;
    rgba_vi.status = (rgba_vi.status & ~3u) | 3;
    rgba_vi.origin = fb;
    const uint32_t setup[][2] = {
        {0xff18013f, fb},         {0xfd180000, image},      {0xf5180200, 0x00080200}, {0xf4000000, 0},
        {0xfa000028, 0x0000007f}, {0xfb000000, 0x12f80500}, {0xf8000000, 0x0e59ad00}, {0xfc671604, 0xfffcff78},
    };
    uint32_t triangle[42] = {
        0xce000020,        0,
        0x00080000,        0xffff0000,       /* (0,0), (8,0), (0,8) */
        [8] = 0x00b50061,  [9] = 0x00cc0000, /* Constant shade RGB (181,97,204). */
        [40] = 0xe9000000,
    };
    const unsigned alpha[] = {0, 127, 255, 0};
    const uint32_t expected[] = {0xc7ff5f40, 0x6aac8540, 0x0e59ad40, 0x12f80500};
    recomp_store32(rt, 0x80000000u | image, 0xf0294981);
    for (unsigned i = 0; i < sizeof(setup) / sizeof(*setup); i++) {
        uint32_t address = 0x80000000u | (list + 8 * i);
        recomp_store32(rt, address, setup[i][0]);
        recomp_store32(rt, address + 4, setup[i][1]);
    }
    uint32_t modes = list + (uint32_t)sizeof(setup), tri = modes + 8;
    for (unsigned n = 0; n < 4; n++) {
        triangle[9] = 0x00cc0000 | alpha[n];
        /* With this same mux, one-cycle mode starts with zero combined color. */
        recomp_store32(rt, 0x80000000u | modes, n == 3 ? 0xef000000 : 0xef100000);
        recomp_store32(rt, 0x80000000u | (modes + 4), n == 3 ? 0 : 0xcb024000);
        for (unsigned i = 0; i < sizeof(triangle) / sizeof(*triangle); i++)
            recomp_store32(rt, 0x80000000u | (tri + i * 4), triangle[i]);
        if (!recomp_renderer_submit_rdp(s, list, tri + (uint32_t)sizeof(triangle), &rgba_vi, fb) ||
            recomp_load32(rt, 0x80000000u | (fb + 4 * (320 + 1))) != expected[n])
            return false;
    }
    return true;
}

/* This check uses raw DPC, so no ROM-specific RSP profile is needed. */
void recomp_gles2_configure_game(RecompRenderer *renderer) {
    (void)renderer;
}

int main(int argc, char **argv) {
    if (argc < 2 || argc > 4 || (argc > 2 && (argc != 4 || strcmp(argv[2], "--rdp")))) {
        fprintf(stderr, "usage: %s OUTPUT.ppm [--rdp PLUGIN]\n", argv[0]);
        return 2;
    }
    if (argc == 4 && !recomp_renderer_select(argv[3]))
        return 1;
    Runtime rt;
    if (!recomp_runtime_init(&rt, 8u << 20, NULL, 0, NULL, 1))
        return 1;
    const uint8_t rom_stub = 0;
    rt.rom = &rom_stub;
    rt.rom_size = sizeof(rom_stub);
    const RecompClockConfig clock = {.ticks_per_second = 46875000};
    const RecompSchedulerConfig sched = {.thread_tail = 0x80000080};
    const RecompPlatformConfig platform = {.vi_period_ticks = 781250};
    if (!recomp_clock_init(&rt, &clock) || !recomp_scheduler_init(&rt, &sched) ||
        !recomp_platform_init(&rt, &platform)) {
        recomp_runtime_destroy(&rt);
        return 1;
    }
    RecompRenderer *s = recomp_renderer_create_named(&rt, ".", "RDP plugin check");
    if (!s) {
        recomp_runtime_destroy(&rt);
        return 1;
    }

    const uint32_t fb = 0x1000, list = 0x100000, sentinel = 0x1ff000;
    const uint32_t red = 0xf801f801;
    const uint32_t cmds[] = {
        0xff10013f, fb,                                       /* RGBA5551, 320 pixels wide */
        0xed000000, 0x005003c0,                               /* 320x240 scissor */
        0xef300000, 0,                                        /* fill cycle */
        0xf7000000, red,        0xf64fc3bc, 0, 0xe9000000, 0, /* full sync */
    };
    const RecompViRegisters vi = {
        .status = 0x302,
        .origin = fb,
        .width = 320,
        .v_sync = 525,
        .h_start = (108 << 16) | 748,
        .v_start = (37 << 16) | 517,
        .x_scale = 0x200,
        .y_scale = 0x400,
    };
    for (size_t i = 0; i < sizeof(cmds) / sizeof(*cmds); ++i)
        recomp_store32(&rt, 0x80000000u | (list + (uint32_t)i * 4), cmds[i]);
    recomp_store32(&rt, 0x80000000u | sentinel, 0xbaadbeefu);
    bool ok = recomp_renderer_submit_rdp(s, list, list + sizeof(cmds), &vi, fb);
    uint32_t pixel = recomp_load32(&rt, 0x80000000u | (fb + (120 * 320 + 160) * 2));
    ok &= (pixel & 0xfffefffeu) == (red & 0xfffefffeu);
    ok &= recomp_load32(&rt, 0x80000000u | sentinel) == 0xbaadbeefu;
    ok &= recomp_renderer_present(s) && recomp_renderer_capture(s, argv[1]) && capture_is_red(argv[1]);
    if (argc == 4 && !strcmp(argv[3], "software") && !check_software_samples(s, &rt, argv[1], list, fb, &vi)) {
        fprintf(stderr, "Software RDP native coverage, depth or CPU scanout check failed\n");
        ok = false;
    }

    if (argc == 4 && !strcmp(argv[3], "software")) {
        if (!check_depth_span(s, &rt, list, fb, &vi, false) || !check_depth_span(s, &rt, list, fb, &vi, true)) {
            fprintf(stderr, "Software RDP mixed depth span or aliased color/depth check failed\n");
            ok = false;
        }
        for (enum TestTexture format = TEST_RGBA16; format <= TEST_RGBA32; format++) {
            if (!check_software_texture(s, &rt, argv[1], list, fb, &vi, format, false) ||
                !check_software_texture(s, &rt, argv[1], list, fb, &vi, format, true) ||
                !check_software_texture(s, &rt, argv[1], list, fb, &vi, format, false)) {
                fprintf(stderr, "Software RDP HQ2x scanout or native texture check failed (format %d)\\n", (int)format);
                ok = false;
            }
        }
        if (!check_software_combiner(s, &rt, list, &vi)) {
            fprintf(stderr, "Software RDP two-cycle color or fog check failed\\n");
            ok = false;
        }
    }

    const uint32_t no_sync[] = {0xe7000000, 0};
    for (size_t i = 0; i < sizeof(no_sync) / sizeof(*no_sync); ++i)
        recomp_store32(&rt, 0x80000000u | (list + (uint32_t)i * 4), no_sync[i]);
    ok &= !recomp_renderer_submit_rdp(s, list, list + sizeof(no_sync), &vi, fb);
    if (!ok)
        fprintf(stderr, "RDP plugin smoke failed (framebuffer center = 0x%08" PRIx32 ")\n", pixel);
    recomp_renderer_destroy(s);
    recomp_runtime_destroy(&rt);
    return ok ? 0 : 1;
}
