#include "rdp.h"
#include "rdp_commands.h"
#include <stdlib.h>
#include <string.h>
#ifdef SOFTWARE_RDP_SSE2
#include <emmintrin.h>
#endif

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
    s->tmem[dst & 4095] = (uint8_t)value;
}

void software_rdp_load(SoftwareRdp *s, Tile *t, uint32_t w0, uint32_t w1) {
    unsigned op = rdp_opcode(w0);
    TextureTransfer dma = rdp_texture_transfer(s->image.width, s->image.size, t->siz, w0, w1);
    if (!dma.rows || !s->image.width)
        return;
    if (op == RDP_CMD_LOAD_BLOCK) {
        unsigned dxt = w1 & 4095;
        for (unsigned i = 0; i < dma.row_bits / 8; i++) {
            unsigned row = (i / 8 * dxt) >> 11;
            unsigned base = (t->tmem + row * t->line) * 8;
            unsigned dst = t->siz == 3 ? tmem_byte(base, i / 4, 3, i & 3, row) : tmem_byte(base, i, 1, 0, row);
            store_tmem(s, dst, source_byte(s, dma.first_bit / 8 + i));
        }
        return;
    }
    unsigned bits = op == RDP_CMD_LOAD_TLUT ? 16 : 4u << s->image.size;
    for (unsigned y = 0; y < dma.rows; y++) {
        uint64_t first = dma.first_bit + y * dma.stride_bits;
        unsigned base = (t->tmem + y * t->line) * 8;
        for (unsigned x = 0; x < dma.width; x++) {
            uint64_t bit = first + x * bits;
            if (op == RDP_CMD_LOAD_TLUT) {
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

/* Each worker owns its cache. Four ways let unrelated tiles that hash to the
 * same set coexist; only occupied entries allocate texture and key storage. */
enum { CACHE_SETS = 64, CACHE_WAYS = 4, MAX_CACHED_TEXELS = 8192 };

typedef struct {
    uint32_t width, height, line, mode;
    uint8_t data[4096];
} TextureKey;

_Static_assert(offsetof(TextureKey, data) % sizeof(uint64_t) == 0, "TMEM key header occupies whole words");

typedef struct SoftwareDecodedTile {
    uint32_t *pixels; /* Decoded native RGBA8 followed by the exact source key. */
    const uint8_t *key;
    size_t key_size;
    unsigned width;
    uint64_t hash, used;
} SoftwareDecodedTile;

typedef struct SoftwareTextureCache {
    SoftwareDecodedTile tiles[CACHE_SETS][CACHE_WAYS];
    TextureKey key;
    uint64_t clock;
} SoftwareTextureCache;

struct SoftwareTextureCache *software_texture_cache_create(void) {
    return calloc(1, sizeof(SoftwareTextureCache));
}

void software_texture_cache_destroy(SoftwareTextureCache *cache) {
    if (cache) {
        for (unsigned i = 0; i < CACHE_SETS; i++)
            for (unsigned j = 0; j < CACHE_WAYS; j++)
                free(cache->tiles[i][j].pixels);
        free(cache);
    }
}

static unsigned tile_extent(unsigned low, unsigned high, unsigned mode, unsigned mask) {
    unsigned extent = high >= low ? (high - low) / 4 + 1 : 1;
    unsigned period = 1u << mask;
    return mask && (!(mode & 2) || period < extent) ? period : extent;
}

static void copy_bank(uint8_t *dst, const uint8_t *bank, unsigned base, unsigned size, unsigned count) {
    unsigned first = size - base;
    if (count <= first) {
        memcpy(dst, bank + base, count);
    } else {
        memcpy(dst, bank + base, first);
        memcpy(dst + first, bank, count - first);
    }
}

/* Gather the raw TMEM that decode_texel can read. Round the last row out
 * to a word for the odd-row swap of 32-bit halves. Bank-relative copies allow the
 * same texture to be reused at different TMEM addresses. */
static size_t make_texture_key(TextureKey *key, const SoftwareRdp *s, const Tile *t, unsigned w, unsigned h) {
    unsigned tlut = t->siz <= 1 ? (s->high >> 14) & 3 : 0;
    bool indexed = tlut >= 2, split = t->siz == 3;
    unsigned bank_size = indexed || split ? 2048 : 4096;
    unsigned bits = split ? 16 : 4u << t->siz;
    unsigned span = ((w * bits + 63) / 64 + (h - 1) * t->line) * 8;
    if (span > bank_size)
        span = bank_size;
    unsigned base = t->tmem * 8 % bank_size;
    key->width = w;
    key->height = h;
    key->line = t->line;
    key->mode = t->fmt | (t->siz << 3) | (tlut << 5);
    copy_bank(key->data, s->tmem, base, bank_size, span);
    unsigned size = span;
    if (split) {
        copy_bank(key->data + size, s->tmem + 2048, base, bank_size, span);
        size += span;
    } else if (indexed) {
        unsigned offset = t->siz ? 0 : t->palette * 128;
        unsigned palette_bytes = t->siz ? 2048 : 128;
        memcpy(key->data + size, s->tmem + 2048 + offset, palette_bytes);
        size += palette_bytes;
    }
    return offsetof(TextureKey, data) + size;
}

/* Keys contain a four-word header and whole 64-bit TMEM words. The hash
 * selects candidates; a byte comparison is authoritative on every hit. */
static uint64_t texture_hash(const TextureKey *key, size_t size) {
    const uint8_t *bytes = (const uint8_t *)key;
    uint64_t hash = UINT64_C(14695981039346656037);
    for (size_t i = 0; i < size; i += sizeof(uint64_t)) {
        uint64_t word;
        memcpy(&word, bytes + i, sizeof(word));
        hash = (hash ^ word) * UINT64_C(1099511628211);
    }
    hash ^= hash >> 33;
    hash *= UINT64_C(0xff51afd7ed558ccd);
    return hash ^ (hash >> 33);
}

static const float shift_scale[16] = {0x1p0f,  0x1p-1f, 0x1p-2f,  0x1p-3f, 0x1p-4f, 0x1p-5f, 0x1p-6f, 0x1p-7f,
                                      0x1p-8f, 0x1p-9f, 0x1p-10f, 0x1p5f,  0x1p4f,  0x1p3f,  0x1p2f,  0x1p1f};

static void prepare_axis(SoftwareTileCoords *coords, unsigned axis, unsigned shift, unsigned low, unsigned high,
                         unsigned mode, unsigned mask) {
    coords->shift[axis] = shift_scale[shift];
    coords->origin[axis] = low * 0.25f;
    unsigned extent = (high >= low ? (high - low) / 4 : 0) + 1;
    unsigned period = 1u << mask;
    bool clamp = !mask || (mode & 2);
    coords->minimum[axis] = clamp ? 0.f : -16777216.f;
    coords->maximum[axis] = clamp ? (float)(extent - 1) : 16777215.f;
    coords->mask[axis] = mask ? period - 1 : UINT32_MAX;
    coords->mirror[axis] = mask && (mode & 1) ? period : 0;
}

void software_rdp_prepare_tile(SoftwareRdp *s, unsigned index) {
    SoftwareTextureCache *cache = s->texture_cache;
    if (s->prepared_tiles & (1u << index)) {
        if (s->decoded[index])
            s->decoded[index]->used = ++cache->clock;
        return;
    }
    const Tile *t = &s->tiles[index];
    unsigned w = tile_extent(t->sl, t->sh, t->cs, t->ms);
    unsigned h = tile_extent(t->tl, t->th, t->ct, t->mt);
    s->prepared_tiles |= 1u << index;
    s->decoded[index] = NULL;
    prepare_axis(&s->coords[index], 0, t->ss, t->sl, t->sh, t->cs, t->ms);
    prepare_axis(&s->coords[index], 1, t->st, t->tl, t->th, t->ct, t->mt);
    if (!cache || w * h > MAX_CACHED_TEXELS)
        return;
    size_t key_size = make_texture_key(&cache->key, s, t, w, h);
    uint64_t hash = texture_hash(&cache->key, key_size);
    SoftwareDecodedTile *set = cache->tiles[hash % CACHE_SETS], *oldest = set;
    for (unsigned i = 0; i < CACHE_WAYS; i++) {
        SoftwareDecodedTile *entry = &set[i];
        if (entry->hash == hash && entry->key_size == key_size && !memcmp(entry->key, &cache->key, key_size)) {
            entry->used = ++cache->clock;
            s->decoded[index] = entry;
            return;
        }
        if (entry->used < oldest->used)
            oldest = entry;
    }
    size_t texels = (size_t)w * h;
    uint32_t *pixels = realloc(oldest->pixels, texels * sizeof(*pixels) + key_size);
    if (!pixels)
        return;
    for (unsigned i = 0; i < 8; i++) {
        if (s->decoded[i] == oldest) {
            s->decoded[i] = NULL;
            s->prepared_tiles &= ~(1u << i);
        }
    }
    for (unsigned y = 0; y < h; y++) {
        for (unsigned x = 0; x < w; x++) {
            Color color = decode_texel(s, t, x, y);
            memcpy(&pixels[y * w + x], &color, sizeof(color));
        }
    }
    uint8_t *stored_key = (uint8_t *)(pixels + texels);
    memcpy(stored_key, &cache->key, key_size);
    *oldest = (SoftwareDecodedTile){pixels, stored_key, key_size, w, hash, ++cache->clock};
    s->decoded[index] = oldest;
}

#ifdef SOFTWARE_RDP_SSE2
static inline __m128 load_pair(const float pair[2]) {
    return _mm_castsi128_ps(_mm_loadl_epi64((const __m128i *)pair));
}
#endif

/* Apply clamp before the mask and mirror. Correct truncation to floor for
 * negative native texel coordinates. */
static void sample_coords(const SoftwareTileCoords *coords, float u, float v, unsigned *x, unsigned *y) {
#ifdef SOFTWARE_RDP_SSE2
    __m128 local =
        _mm_sub_ps(_mm_mul_ps(_mm_setr_ps(u, v, 0.f, 0.f), load_pair(coords->shift)), load_pair(coords->origin));
    local = _mm_min_ps(_mm_max_ps(local, load_pair(coords->minimum)), load_pair(coords->maximum));
    __m128i pos = _mm_cvttps_epi32(local);
    pos = _mm_add_epi32(pos, _mm_castps_si128(_mm_cmplt_ps(local, _mm_cvtepi32_ps(pos))));
    __m128i mirrors = _mm_loadl_epi64((const __m128i *)coords->mirror);
    __m128i flip = _mm_cmpgt_epi32(_mm_and_si128(pos, mirrors), _mm_setzero_si128());
    pos = _mm_and_si128(_mm_xor_si128(pos, flip), _mm_loadl_epi64((const __m128i *)coords->mask));
    *x = (unsigned)_mm_cvtsi128_si32(pos);
    *y = (unsigned)_mm_cvtsi128_si32(_mm_srli_si128(pos, 4));
#else
    const float uv[] = {u, v};
    unsigned result[2];
    for (unsigned i = 0; i < 2; i++) {
        float local = uv[i] * coords->shift[i] - coords->origin[i];
        local = local > coords->minimum[i] ? local : coords->minimum[i];
        local = local < coords->maximum[i] ? local : coords->maximum[i];
        int pos = (int)local;
        pos -= pos > local;
        unsigned value = (unsigned)pos;
        result[i] = ((value & coords->mirror[i]) ? ~value : value) & coords->mask[i];
    }
    *x = result[0];
    *y = result[1];
#endif
}

Color software_rdp_sample(const SoftwareRdp *s, unsigned tile, float u, float v) {
    const Tile *t = &s->tiles[tile];
    const SoftwareDecodedTile *cached = s->decoded[tile];
    unsigned x, y;
    sample_coords(&s->coords[tile], u, v, &x, &y);
    if (!cached)
        return decode_texel(s, t, x, y);

    Color color;
    memcpy(&color, &cached->pixels[y * cached->width + x], sizeof(color));
    return color;
}
