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
