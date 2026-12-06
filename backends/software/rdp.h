#ifndef RECOMP_SOFTWARE_RDP_H
#define RECOMP_SOFTWARE_RDP_H
#include "rdp_tile.h"
#include "recomp.h"

#if defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
#define SOFTWARE_RDP_SSE2 1
#endif

enum {
    SOFTWARE_RDP_SCALE = 2,
    SOFTWARE_RDP_SAMPLES = SOFTWARE_RDP_SCALE * SOFTWARE_RDP_SCALE,
    SOFTWARE_RDP_PAGE_WORDS = 1024
};

typedef struct {
    uint8_t c[4];
} Color;

typedef struct {
    uint32_t address;
    unsigned width, size, format;
} RdpImage;

typedef struct {
    unsigned a, b, mul, add, alpha_a, alpha_b, alpha_mul, alpha_add;
    unsigned textures;
    bool rgb_product, alpha_product;
} CombineCycle;

/* For each native RDRAM word, keep the original value and one copy at each
 * subpixel position. Color and depth clears can alias the same guest memory. */
typedef struct {
    uint32_t native, samples[SOFTWARE_RDP_SAMPLES];
} SoftwareRdpWord;

typedef struct {
    uint8_t *ram;
    size_t ram_size;
    /* One bit per guest byte written by an asynchronous batch. */
    uint64_t *written;
    /* Allocate shadow pages only for RDRAM touched by the rasterizer. */
    SoftwareRdpWord **pages;
    size_t page_count;
    struct SoftwareRasterWorkers *workers;
    void (*fail)(const char *, uint32_t);
    RdpImage color, image;
    uint32_t depth_address, high, low, fill;
    unsigned x0, y0, x1, y1, prim_lod; /* Scissor coordinates are in quarter pixels. */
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

const SoftwareRdpWord *software_rdp_scanout_word(SoftwareRdp *, uint32_t address, unsigned bytes, uint32_t native);

static inline unsigned software_rdp_sample_index(unsigned x, unsigned y) {
    return (y % SOFTWARE_RDP_SCALE) * SOFTWARE_RDP_SCALE + x % SOFTWARE_RDP_SCALE;
}

static inline unsigned software_rdp_pixel_shift(uint32_t address, unsigned bytes) {
    return (~address & (4 - bytes)) * 8;
}

static inline uint32_t software_rdp_pixel_mask(unsigned bytes) {
    return UINT32_MAX >> ((4 - bytes) * 8);
}

static inline Color rgba32(uint32_t bits) {
    return (Color){{bits >> 24, bits >> 16, bits >> 8, bits}};
}

static inline Color rgba16(unsigned bits, bool ia) {
    Color color;
    pixel16(bits, color.c, ia);
    return color;
}

#endif
