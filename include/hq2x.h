#ifndef RECOMP_HQ2X_H
#define RECOMP_HQ2X_H
#include <stdbool.h>
#include <stdint.h>

/* 4 KiB of N64 TMEM holds at most this many distinct 4-bit texels. */
enum { RECOMP_HQ2X_TILE_TEXELS = 8192 };

// Scale a nonempty, tightly packed RGBA8 image into 2*width by 2*height RGBA8 pixels.
void recomp_hq2x(const uint8_t *rgba, unsigned width, unsigned height, bool wrap_x, bool wrap_y, uint32_t *out);

#endif
