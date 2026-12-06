/* ROM-free check through the same loader and raw RDP/VI path as a game. */
#include "host.h"
#include "renderer.h"
#include <inttypes.h>
#include <stdio.h>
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

    /* A CPU write to the other RGBA16 pixel in the same word should show
     * through without erasing the green subpixel or reviving the blue draw. */
    recomp_store16(rt, color_pixel + 2, 0x003f);
    if (!recomp_renderer_present(renderer) || !recomp_renderer_capture(renderer, path))
        return false;
    FILE *file = fopen(path, "rb");
    if (!file)
        return false;
    unsigned width, height;
    bool ok =
        fscanf(file, "P6\n%u %u\n255", &width, &height) == 2 && fgetc(file) == '\n' && width == 640 && height == 480;
    long start = ftell(file);
    const uint8_t expected[2][12] = {{0, 255, 0, 255, 0, 0, 0, 0, 255, 0, 0, 255},
                                     {255, 0, 0, 255, 0, 0, 0, 0, 255, 0, 0, 255}};
    for (unsigned row = 0; row < 2 && ok; row++) {
        uint8_t actual[12];
        ok = start >= 0 && fseek(file, start + (long)(3 * ((20 + row) * width + 20)), SEEK_SET) == 0 &&
             fread(actual, 1, sizeof(actual), file) == sizeof(actual) && !memcmp(actual, expected[row], sizeof(actual));
    }
    fclose(file);
    return ok;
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
        fprintf(stderr, "Software RDP 2x sample, depth or guest framebuffer check failed\n");
        ok = false;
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
