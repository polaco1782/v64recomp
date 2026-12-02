#ifndef RECOMP_RDP_TILE_H
#define RECOMP_RDP_TILE_H
#include <stdint.h>
#include <stdbool.h>

typedef struct Tile {
    unsigned fmt, siz, line, tmem, palette, cs, ct, ms, mt, ss, st, sl, tl, sh, th;
} Tile;

/* Bit offsets preserve the first nibble of odd 4-bit rows. */
typedef struct TextureTransfer {
    uint64_t first_bit;
    unsigned stride_bits, row_bits, rows, width;
} TextureTransfer;

static inline TextureTransfer rdp_texture_transfer(unsigned image_width, unsigned image_siz, unsigned tile_siz,
                                                   uint32_t w0, uint32_t w1) {
    unsigned sl = (w0 >> 12) & 4095, tl = w0 & 4095, sh = (w1 >> 12) & 4095, th = w1 & 4095;
    unsigned bits = 4u << image_siz;
    unsigned op = (w0 >> 24) | 0xc0;
    if (sh < sl || (op != 0xf3 && th < tl))
        return (TextureTransfer){0};
    if (op == 0xf3) {
        unsigned words = ((sh - sl) >> (4 - tile_siz)) + 1;
        return (TextureTransfer){((uint64_t)tl * image_width + sl) * bits, 0, words * 64, 1, 0};
    }
    unsigned width = (sh - sl) / 4 + 1, height = (th - tl) / 4 + 1;
    if (op == 0xf0) {
        width = (sh >> 2) - (sl >> 2) + 1;
        height = (th >> 2) - (tl >> 2) + 1;
        bits = 16;
    }
    return (TextureTransfer){((uint64_t)(tl >> 2) * image_width + (sl >> 2)) * bits, image_width * bits, width * bits,
                             height, width};
}

static inline uint8_t rdp_expand_5bit(unsigned channel) {
    return (uint8_t)((channel << 3) | (channel >> 2));
}

static inline void pixel16(unsigned bits, uint8_t *p, bool ia) {
    if (ia) {
        p[0] = p[1] = p[2] = (uint8_t)(bits >> 8);
        p[3] = (uint8_t)bits;
    } else {
        p[0] = rdp_expand_5bit((bits >> 11) & 31);
        p[1] = rdp_expand_5bit((bits >> 6) & 31);
        p[2] = rdp_expand_5bit((bits >> 1) & 31);
        p[3] = (bits & 1) ? 255 : 0;
    }
}

#endif
