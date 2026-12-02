#ifndef RECOMP_SOFTWARE_RDP_H
#define RECOMP_SOFTWARE_RDP_H
#include "rdp_tile.h"
#include "recomp.h"

typedef struct {
    uint8_t c[4];
} Color;

typedef struct {
    uint32_t address;
    unsigned width, size, format;
} RdpImage;

typedef struct {
    unsigned a, b, mul, add, alpha_a, alpha_b, alpha_mul, alpha_add;
} CombineCycle;

typedef struct {
    uint8_t *ram;
    size_t ram_size;
    /* One bit per guest byte written by an asynchronous batch. */
    uint64_t *written;
    /* Visible RDP primitive at each guest halfword, used only for display. */
    uint32_t *owners;
    uint32_t owner; /* Material color in the high half, primitive serial in the low half. */
    uint16_t primitive;
    uint32_t tmem_image[512]; /* Source image for each 64-bit TMEM word. */
    RdpImage color, image;
    uint32_t depth_address, high, low, fill;
    unsigned x0, y0, x1, y1, prim_lod;
    float primitive_z;
    bool depth_set, sync;
    Color prim, env, blend, fog;
    CombineCycle combine[2];
    Tile tiles[8];
    uint8_t tmem[4096];
} SoftwareRdp;

void software_rdp_draw(SoftwareRdp *s, const uint32_t *words, size_t count);
void software_rdp_load(SoftwareRdp *s, Tile *t, uint32_t w0, uint32_t w1);
Color software_rdp_sample(const SoftwareRdp *s, const Tile *tile, float u, float v);

static inline Color rgba32(uint32_t bits) {
    return (Color){{bits >> 24, bits >> 16, bits >> 8, bits}};
}

static inline Color rgba16(unsigned bits, bool ia) {
    Color color;
    pixel16(bits, color.c, ia);
    return color;
}

#endif
