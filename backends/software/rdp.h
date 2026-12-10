#ifndef RECOMP_SOFTWARE_RDP_H
#define RECOMP_SOFTWARE_RDP_H
#include "rdp_tile.h"
#include "recomp.h"

#if defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
#define SOFTWARE_RDP_SSE2 1
#endif

typedef union {
    uint8_t c[4];
    uint32_t packed;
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

typedef struct {
    float shift[2], origin[2], minimum[2], maximum[2];
    uint32_t mask[2], mirror[2];
} SoftwareTileCoords;

typedef struct {
    uint8_t *ram;
    size_t ram_size;
    /* One bit per guest byte written by an asynchronous batch. */
    uint64_t *written;
    struct SoftwareRasterWorkers *workers;
    void (*fail)(const char *, uint32_t);
    RdpImage color, image;
    uint32_t depth_address, high, low, fill;
    unsigned x0, y0, x1, y1, prim_lod; /* Scissor coordinates are in quarter pixels. */
    float primitive_z;
    bool depth_set, sync;
    Color prim, env, blend, fog;
    CombineCycle combine[2];
    bool texel_lod_shade, shade_fog_blend;
    Tile tiles[8];
    uint8_t tmem[4096];
    struct SoftwareTextureCache *texture_cache;
    struct SoftwareDecodedTile *decoded[8];
    SoftwareTileCoords coords[8];
    unsigned prepared_tiles;
} SoftwareRdp;

void software_rdp_draw(SoftwareRdp *s, const uint32_t *words, size_t count);
void software_rdp_load(SoftwareRdp *s, Tile *t, uint32_t w0, uint32_t w1);
struct SoftwareTextureCache *software_texture_cache_create(void);
void software_texture_cache_destroy(struct SoftwareTextureCache *cache);
void software_rdp_prepare_tile(SoftwareRdp *s, unsigned tile);
Color software_rdp_sample(const SoftwareRdp *s, unsigned tile, float u, float v);

static inline unsigned software_rdp_pixel_shift(uint32_t address, unsigned bytes) {
    return (~address & (4 - bytes)) * 8;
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
