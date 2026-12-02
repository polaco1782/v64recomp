#include "rdp.h"
#include "hq2x.h"
#include <stdlib.h>
#include <string.h>
#include <math.h>

_Static_assert(sizeof(Color) == sizeof(uint32_t), "HQ2x requires tightly packed RGBA8 pixels");

/* RGBA32 splits RG and BA across TMEM's two banks. On odd lines the
 * two 32-bit halves of each 64-bit word exchange places. */
static unsigned tmem_byte(unsigned base, unsigned x, unsigned size, unsigned byte, unsigned row) {
    unsigned offset;
    if (size == 3)
        offset = ((base + x * 2 + (byte & 1)) & 2047) | ((byte & 2) << 10);
    else
        offset = (base + ((x << size) >> 1) + byte) & 4095;
    return offset ^ ((row & 1) * 4);
}

static unsigned source_byte(const SoftwareRdp *s, uint64_t offset) {
    uint64_t address = s->image.address + offset;
    return address < s->ram_size ? recomp_ram_load8(s->ram, (uint32_t)address) : 0;
}

static void store_tmem(SoftwareRdp *s, unsigned dst, unsigned value) {
    dst &= 4095;
    s->tmem[dst] = (uint8_t)value;
    s->tmem_image[dst / 8] = s->image.address;
}

void software_rdp_load(SoftwareRdp *s, Tile *t, uint32_t w0, uint32_t w1) {
    unsigned op = (w0 >> 24) & 63;
    TextureTransfer dma = rdp_texture_transfer(s->image.width, s->image.size, t->siz, w0, w1);
    if (!dma.rows || !s->image.width)
        return;
    s->prepared_tiles = 0; /* Tiles and their palettes can alias any updated TMEM words. */
    if (op == 0x33) {
        unsigned dxt = w1 & 4095;
        for (unsigned i = 0; i < dma.row_bits / 8; i++) {
            unsigned row = (i / 8 * dxt) >> 11;
            unsigned base = (t->tmem + row * t->line) * 8;
            unsigned dst = t->siz == 3 ? tmem_byte(base, i / 4, 3, i & 3, row) : tmem_byte(base, i, 1, 0, row);
            store_tmem(s, dst, source_byte(s, dma.first_bit / 8 + i));
        }
        return;
    }
    unsigned bits = op == 0x30 ? 16 : 4u << s->image.size;
    for (unsigned y = 0; y < dma.rows; y++) {
        uint64_t first = dma.first_bit + y * dma.stride_bits;
        unsigned base = (t->tmem + y * t->line) * 8;
        for (unsigned x = 0; x < dma.width; x++) {
            uint64_t bit = first + x * bits;
            if (op == 0x30) {
                unsigned dst = t->tmem * 8 + y * t->line * 32 + x * 8;
                for (unsigned b = 0; b < 8; b++)
                    store_tmem(s, dst + b, source_byte(s, bit / 8 + (b & 1)));
            } else if (bits == 4) {
                unsigned nibble = (source_byte(s, bit / 8) >> ((bit & 4) ? 0 : 4)) & 15;
                unsigned dst = tmem_byte(base, x, 0, 0, y), shift = (x & 1) ? 0 : 4;
                store_tmem(s, dst, (s->tmem[dst] & ~(15u << shift)) | (nibble << shift));
            } else {
                for (unsigned b = 0; b < bits / 8; b++)
                    store_tmem(s, tmem_byte(base, x, s->image.size, b, y), source_byte(s, bit / 8 + b));
            }
        }
    }
}

static Color decode_texel(const SoftwareRdp *s, const Tile *t, unsigned x, unsigned y) {
    unsigned base = (t->tmem + y * t->line) * 8;
    unsigned offset = tmem_byte(base, x, t->siz, 0, y);
    unsigned byte = s->tmem[offset], tlut = (s->high >> 14) & 3;
    unsigned nibble = (byte >> ((x & 1) ? 0 : 4)) & 15;
    if (tlut >= 2 && t->siz <= 1) {
        byte = s->tmem[offset & 2047];
        unsigned index = t->siz ? byte : t->palette * 16 + ((byte >> ((x & 1) ? 0 : 4)) & 15);
        unsigned p = 2048 + index * 8;
        return rgba16((s->tmem[p] << 8) | s->tmem[p + 1], tlut == 3);
    }
    if (t->siz == 3)
        return (Color){{byte, s->tmem[offset + 1], s->tmem[offset + 2048], s->tmem[offset + 2049]}};
    if (t->siz == 2)
        return rgba16((byte << 8) | s->tmem[offset + 1], t->fmt == 3);
    unsigned intensity = t->siz == 0 ? nibble * 17 : byte, alpha = intensity;
    if (t->fmt == 3) {
        intensity = t->siz == 0 ? (nibble >> 1) * 255 / 7 : (byte >> 4) * 17;
        alpha = t->siz == 0 ? (nibble & 1) * 255 : (byte & 15) * 17;
    }
    return (Color){{intensity, intensity, intensity, alpha}};
}

/* Clamp precedes mask/mirror in the guest sampler. The decoded image only
 * needs the part of that range reachable by a sample. */
static unsigned tile_extent(unsigned extent, unsigned mode, unsigned mask) {
    if (!mask)
        return extent;
    unsigned period = 1u << mask;
    return (mode & 2) && extent < period ? extent : period;
}

static unsigned clamp_extent(unsigned low, unsigned high) {
    return high < low ? 1 : 1 + (high - low) / 4;
}

void software_rdp_prepare_tile(SoftwareRdp *s, unsigned tile) {
    unsigned bit = 1u << tile;
    if (s->prepared_tiles & bit) {
        if (s->bindings[tile])
            s->bindings[tile]->last_used = ++s->texture_clock;
        return;
    }
    s->prepared_tiles |= bit;
    s->bindings[tile] = NULL;
    const Tile *t = &s->tiles[tile];
    unsigned extent_s = clamp_extent(t->sl, t->sh), extent_t = clamp_extent(t->tl, t->th);
    unsigned width = tile_extent(extent_s, t->cs, t->ms);
    unsigned height = tile_extent(extent_t, t->ct, t->mt);
    unsigned count = width * height;
    if (count > SOFTWARE_TILE_TEXELS)
        return;
    bool wrap_s = t->ms && !(t->cs & 1) && (!(t->cs & 2) || extent_s > width);
    bool wrap_t = t->mt && !(t->ct & 1) && (!(t->ct & 2) || extent_t > height);
    for (unsigned y = 0; y < height; y++)
        for (unsigned x = 0; x < width; x++)
            s->decoded[y * width + x] = decode_texel(s, t, x, y);

    /* Cache by the actual decoded colors. Identical tiles can be reloaded at
     * different addresses, and a palette update can recolor unchanged indices. */
    size_t bytes = count * sizeof(uint32_t);
    SoftwareTexture *slot = &s->textures[0];
    for (unsigned i = 0; i < SOFTWARE_TEXTURE_SLOTS; i++) {
        SoftwareTexture *entry = &s->textures[i];
        if (entry->width == width && entry->height == height && entry->wrap_s == wrap_s && entry->wrap_t == wrap_t &&
            !memcmp(entry->pixels, s->decoded, bytes)) {
            entry->last_used = ++s->texture_clock;
            s->bindings[tile] = entry;
            return;
        }
        if (entry->last_used < slot->last_used)
            slot = entry;
    }
    uint32_t *pixels = realloc(slot->pixels, bytes * 5);
    if (!pixels)
        return;
    for (unsigned i = 0; i < 8; i++)
        if (s->bindings[i] == slot) {
            s->bindings[i] = NULL;
            s->prepared_tiles &= ~(1u << i);
        }
    memcpy(pixels, s->decoded, bytes);
    recomp_hq2x((const uint8_t *)s->decoded, width, height, wrap_s, wrap_t, pixels + count);
    *slot = (SoftwareTexture){pixels, width, height, wrap_s, wrap_t, ++s->texture_clock};
    s->bindings[tile] = slot;
}

static float tile_coord(float coord, unsigned shift, unsigned lo) {
    if (shift)
        coord = ldexpf(coord, shift <= 10 ? -(int)shift : 16 - (int)shift);
    return fminf(16777215, fmaxf(-16777216, coord - lo * 0.25f));
}

static unsigned address_coord(int pos, unsigned extent, unsigned mode, unsigned mask, unsigned scale) {
    if (!mask || (mode & 2)) {
        int last = (int)(extent * scale) - 1;
        pos = pos < 0 ? 0 : pos > last ? last : pos;
    }
    unsigned value = (unsigned)pos;
    if (mask) {
        unsigned period = (1u << mask) * scale;
        if ((mode & 1) && (value & period))
            value = ~value;
        value &= period - 1;
    }
    return value;
}

Color software_rdp_sample(const SoftwareRdp *s, const Tile *t, float u, float v) {
    float x = tile_coord(u, t->ss, t->sl), y = tile_coord(v, t->st, t->tl);
    unsigned w = clamp_extent(t->sl, t->sh), h = clamp_extent(t->tl, t->th);
    const SoftwareTexture *image = s->bindings[t - s->tiles];
    /* Copy-cycle rectangles transfer exact guest texels. */
    if (!image || ((s->high >> 20) & 3) >= 2)
        return decode_texel(s, t, address_coord((int)floorf(x), w, t->cs, t->ms, 1),
                            address_coord((int)floorf(y), h, t->ct, t->mt, 1));

    const uint32_t *enhanced = image->pixels + image->width * image->height;
    unsigned stride = 2 * image->width;
    if (!(s->high & 0x2000)) {
        unsigned ix = address_coord((int)floorf(x * 2), w, t->cs, t->ms, 2);
        unsigned iy = address_coord((int)floorf(y * 2), h, t->ct, t->mt, 2);
        Color result;
        memcpy(&result, enhanced + iy * stride + ix, sizeof(result));
        return result;
    }
    /* An integer guest coordinate is the center of a native texel, halfway
     * between the centers of its two enhanced samples on each axis. */
    x = x * 2 + 0.5f;
    y = y * 2 + 0.5f;
    int ix = (int)floorf(x), iy = (int)floorf(y);
    unsigned x0 = address_coord(ix, w, t->cs, t->ms, 2), x1 = address_coord(ix + 1, w, t->cs, t->ms, 2);
    unsigned y0 = address_coord(iy, h, t->ct, t->mt, 2), y1 = address_coord(iy + 1, h, t->ct, t->mt, 2);
    unsigned fx = (unsigned)((x - ix) * 256), fy = (unsigned)((y - iy) * 256);
    const uint8_t *a = (const uint8_t *)(enhanced + y0 * stride + x0);
    const uint8_t *b = (const uint8_t *)(enhanced + y0 * stride + x1);
    const uint8_t *c = (const uint8_t *)(enhanced + y1 * stride + x0);
    const uint8_t *d = (const uint8_t *)(enhanced + y1 * stride + x1);
    Color result;
    for (unsigned k = 0; k < 4; k++) {
        unsigned top = a[k] * (256 - fx) + b[k] * fx;
        unsigned bottom = c[k] * (256 - fx) + d[k] * fx;
        result.c[k] = (uint8_t)((top * (256 - fy) + bottom * fy + 32768) >> 16);
    }
    return result;
}
