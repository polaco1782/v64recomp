#ifndef RECOMP_WINDOW_FPS_H
#define RECOMP_WINDOW_FPS_H
#include "rdp_commands.h"
#include <SDL.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

/* Track the image actually scanned out. A draw into the displayed buffer
 * is a new native frame even when it produces identical pixels. A VI flip
 * or a CPU-written image can also change scanout without any RDP draw. */
typedef struct RecompScanoutFrames {
    uint64_t revision, presented;
    uint32_t target, address;
    unsigned width, height;
    bool redrawn;
} RecompScanoutFrames;

static inline void recomp_scanout_completed(RecompScanoutFrames *f, const uint32_t *words, size_t count) {
    for (size_t i = 0; i < count;) {
        unsigned op = rdp_opcode(words[i]);
        size_t n = rdp_packet_words(words[i]);
        if (n > count - i)
            break;
        if (op == RDP_CMD_SET_COLOR_IMAGE)
            f->target = words[i + 1] & 0x03ffffff;
        else if (f->target == f->address &&
                 ((op >= RDP_CMD_TRI_FILL && op <= RDP_CMD_TRI_SHADE_TEX_Z) || op == RDP_CMD_FILL_RECT ||
                  op == RDP_CMD_TEX_RECT || op == RDP_CMD_TEX_RECT_FLIP))
            f->redrawn = true;
        i += n;
    }
}

/* Both scanouts are packed RGBA32. Compare pixels only when the source and
 * dimensions were repeated and the RDP didn't already account for a redraw. */
static inline void recomp_scanout_native(RecompScanoutFrames *f, uint32_t address, unsigned w, unsigned h,
                                         const void *pixels, const void *previous) {
    if (w && h &&
        (f->redrawn || f->address != address || f->width != w || f->height != h || !previous ||
         memcmp(pixels, previous, (size_t)w * h * 4) != 0))
        ++f->revision;
    f->address = address;
    f->width = w;
    f->height = h;
    f->redrawn = false;
}

static inline void recomp_scanout_midpoint(RecompScanoutFrames *f) {
    ++f->revision;
    f->redrawn = true; /* The next native endpoint follows this intermediate image. */
}

static inline bool recomp_scanout_presented(RecompScanoutFrames *f) {
    bool changed = f->revision != f->presented;
    f->presented = f->revision;
    return changed;
}

typedef struct RecompWindowFps {
    uint64_t sample_start, frames;
} RecompWindowFps;

static inline void recomp_window_fps(RecompWindowFps *fps, SDL_Window *window, const char *title, uint32_t frames) {
    uint64_t now = SDL_GetPerformanceCounter();
    uint64_t frequency = SDL_GetPerformanceFrequency();
    if (!fps->sample_start)
        fps->sample_start = now;
    fps->frames += frames;
    uint64_t elapsed = now - fps->sample_start;
    if (!frequency || elapsed < frequency)
        return;

    size_t capacity = strlen(title) + 32;
    char *caption = (char *)SDL_malloc(capacity);
    if (caption) {
        SDL_snprintf(caption, capacity, "%s | %.1f FPS", title,
                     (double)fps->frames * (double)frequency / (double)elapsed);
        SDL_SetWindowTitle(window, caption);
        SDL_free(caption);
    }
    fps->sample_start = now;
    fps->frames = 0;
}
#endif
