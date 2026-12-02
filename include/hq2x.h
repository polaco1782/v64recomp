#ifndef RECOMP_HQ2X_H
#define RECOMP_HQ2X_H
#include <stdbool.h>
#include <stdint.h>

// Scale a nonempty, tightly packed RGBA8 image into 2*width by 2*height RGBA8 pixels.
void recomp_hq2x(const uint8_t *rgba, unsigned width, unsigned height, bool wrap_x, bool wrap_y, uint32_t *out);

#endif
