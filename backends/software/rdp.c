#include "rdp.h"
#include "rdp_commands.h"
#include "rdp_triangle.h"
#include "worker.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef SOFTWARE_RDP_SSE2
#include <emmintrin.h>
#endif

enum { NATIVE_SAMPLE = SOFTWARE_RDP_SAMPLES };

static unsigned cycle_type(const SoftwareRdp *s) {
    return (s->high >> 20) & 3;
}

static int clamp8(int v) {
    return v < 0 ? 0 : v > 255 ? 255 : v;
}

static unsigned color_factor(const Color inputs[7], unsigned source, unsigned channel, unsigned lod) {
    if (source < 6)
        return inputs[source].c[channel];
    if (source >= 7 && source <= 12)
        return inputs[source - 7].c[3];
    return source == 14 ? lod : 0;
}

static void prepare_combiner(CombineCycle *mux) {
    unsigned mul = mux->mul;
    bool rgb_multiplier = mul < 6 || (mul >= 7 && mul <= 12) || mul == 14;
    /* RGB source six is one in A and zero in B. */
    mux->rgb_product = rgb_multiplier && (mux->a != mux->b || mux->a == 6);
    mux->alpha_product = mux->alpha_mul > 0 && mux->alpha_mul < 7 && mux->alpha_a != mux->alpha_b;

    unsigned sources = (1u << mux->add) | (1u << mux->alpha_add);
    if (mux->rgb_product) {
        sources |= (1u << mux->a) | (1u << mux->b);
        if (mul < 13)
            sources |= 1u << (mul < 6 ? mul : mul - 7);
    }
    if (mux->alpha_product)
        sources |= (1u << mux->alpha_a) | (1u << mux->alpha_b) | (1u << mux->alpha_mul);
    mux->textures = (sources >> 1) & 3;
}

static unsigned texture_reads(const SoftwareRdp *s, unsigned cycle) {
    if (cycle == 2)
        return 1;
    unsigned second = s->combine[1].textures;
    if (cycle == 1)
        return s->combine[0].textures | ((second & 1) << 1) | ((second & 2) >> 1);
    return second;
}

#ifdef SOFTWARE_RDP_SSE2
static inline __m128i color_words(Color color) {
    int32_t packed;
    memcpy(&packed, color.c, sizeof(packed));
    return _mm_unpacklo_epi8(_mm_cvtsi32_si128(packed), _mm_setzero_si128());
}

static inline Color color_bytes(__m128i channels) {
    __m128i words = _mm_packs_epi32(channels, channels);
    int32_t packed = _mm_cvtsi128_si32(_mm_packus_epi16(words, words));
    Color color;
    memcpy(color.c, &packed, sizeof(packed));
    return color;
}

static inline Color combine_rgb(const Color inputs[7], const CombineCycle *mux, unsigned lod, Color add) {
    const __m128i zero = _mm_setzero_si128();
    __m128i a = mux->a < 7 ? color_words(inputs[mux->a]) : zero;
    __m128i b = mux->b < 6 ? color_words(inputs[mux->b]) : zero;
    __m128i factor =
        mux->mul < 6 ? color_words(inputs[mux->mul]) : _mm_set1_epi16((short)color_factor(inputs, mux->mul, 0, lod));
    __m128i delta = _mm_sub_epi16(a, b);
    __m128i product = _mm_unpacklo_epi16(_mm_mullo_epi16(delta, factor), _mm_mulhi_epi16(delta, factor));
    __m128i d = _mm_unpacklo_epi16(color_words(add), zero);
    __m128i numerator = _mm_add_epi32(product, _mm_sub_epi32(_mm_slli_epi32(d, 8), d));
    numerator = _mm_add_epi32(numerator, _mm_set1_epi32(127));
    numerator = _mm_andnot_si128(_mm_cmpgt_epi32(zero, numerator), numerator);
    /* Exact division by 255 through the range where the result fits in a byte.
     * Larger quotients saturate in color_bytes. */
    __m128i quotient = _mm_add_epi32(_mm_add_epi32(numerator, _mm_set1_epi32(1)), _mm_srli_epi32(numerator, 8));
    return color_bytes(_mm_srli_epi32(quotient, 8));
}

static inline Color interpolate_shade(__m128 a, __m128 b, __m128 c, float fa, float fb, float fc) {
    __m128 value = _mm_add_ps(_mm_mul_ps(a, _mm_set1_ps(fa)), _mm_mul_ps(b, _mm_set1_ps(fb)));
    value = _mm_add_ps(value, _mm_mul_ps(c, _mm_set1_ps(fc)));
    value = _mm_min_ps(_mm_max_ps(value, _mm_setzero_ps()), _mm_set1_ps(1.f));
    value = _mm_add_ps(_mm_mul_ps(value, _mm_set1_ps(255.f)), _mm_set1_ps(0.5f));
    return color_bytes(_mm_cvttps_epi32(value));
}
#endif

/* inputs: combined, texel 0, texel 1, primitive, shade, environment, one. */
static Color combine_pixel(const SoftwareRdp *s, Color shade, Color tex0, Color tex1) {
    Color inputs[7] = {{{0}}, tex0, tex1, s->prim, shade, s->env, {{255, 255, 255, 255}}};
    for (unsigned i = cycle_type(s) == 1 ? 0 : 1; i < 2; i++) {
        const CombineCycle *mux = &s->combine[i];
        Color result = mux->add < 7 ? inputs[mux->add] : (Color){{0}};
        if (mux->rgb_product) {
#ifdef SOFTWARE_RDP_SSE2
            result = combine_rgb(inputs, mux, s->prim_lod, result);
#else
            for (unsigned k = 0; k < 3; k++) {
                int a = mux->a < 7 ? inputs[mux->a].c[k] : 0;
                int b = mux->b < 6 ? inputs[mux->b].c[k] : 0;
                int factor = color_factor(inputs, mux->mul, k, s->prim_lod);
                result.c[k] = clamp8(((a - b) * factor + result.c[k] * 255 + 127) / 255);
            }
#endif
        }
        int alpha = mux->alpha_add < 7 ? inputs[mux->alpha_add].c[3] : 0;
        if (mux->alpha_product) {
            int a = mux->alpha_a < 7 ? inputs[mux->alpha_a].c[3] : 0;
            int b = mux->alpha_b < 7 ? inputs[mux->alpha_b].c[3] : 0;
            unsigned m = mux->alpha_mul;
            int factor = m == 6 ? s->prim_lod : inputs[m].c[3];
            alpha = clamp8(((a - b) * factor + alpha * 255 + 127) / 255);
        }
        result.c[3] = (uint8_t)alpha;
        inputs[0] = result;
        inputs[1] = tex1;
        inputs[2] = tex0;
    }
    return inputs[0];
}

static uint16_t encode_depth(float depth) {
    depth = depth < 1.f ? depth : 1.f;
    unsigned z = (unsigned)((depth > 0.f ? depth : 0.f) * 262143.0f);
    unsigned exponent = 0;
    while (exponent < 7 && (z & (0x20000u >> exponent)))
        exponent++;
    unsigned shift = exponent < 6 ? 6 - exponent : 0;
    return (uint16_t)((exponent << 13) | (((z >> shift) & 2047) << 2));
}

static Color decode_color(uint32_t value, unsigned bytes) {
    if (bytes == 4)
        return rgba32(value);
    if (bytes == 2)
        return rgba16(value, false);
    uint8_t intensity = (uint8_t)value;
    return (Color){{intensity, intensity, intensity, 255}};
}

static Color blend_pixel(const SoftwareRdp *s, Color pixel, Color memory, unsigned shade_alpha, unsigned cycle) {
    unsigned mode = s->low << (cycle * 2);
    Color colors[] = {pixel, memory, s->blend, s->fog};
    unsigned alphas[] = {pixel.c[3], s->fog.c[3], shade_alpha, 0};
    unsigned a = alphas[(mode >> 26) & 3];
    unsigned weights[] = {255 - a, memory.c[3], 255, 0};
    unsigned b = weights[(mode >> 18) & 3];
    Color p = colors[(mode >> 30) & 3], m = colors[(mode >> 22) & 3];
    unsigned total = a + b;
    if (!total)
        return pixel;
    if (!a || !b) {
        Color source = a ? p : m;
        for (unsigned k = 0; k < 3; k++)
            pixel.c[k] = source.c[k];
    } else if (total == 255) {
        for (unsigned k = 0; k < 3; k++)
            pixel.c[k] = (uint8_t)((p.c[k] * a + m.c[k] * b) / 255u);
    } else {
        for (unsigned k = 0; k < 3; k++)
            pixel.c[k] = (uint8_t)((p.c[k] * a + m.c[k] * b) / total);
    }
    return pixel;
}

/* Invalidate pixels changed by guest stores or DMA. RGBA16 pixels share a
 * word, so a write to one half must preserve the other half's subpixels. */
static void sync_word(SoftwareRdpWord *word, uint32_t native, unsigned bytes) {
    uint32_t changed = word->native ^ native;
    if (!changed)
        return;
    uint32_t mask = 0;
    if (bytes == 4 || (changed >> 16))
        mask |= 0xffff0000u;
    if (bytes == 4 || (changed & 0xffff))
        mask |= 0xffffu;
    for (unsigned i = 0; i < SOFTWARE_RDP_SAMPLES; i++)
        word->samples[i] = (word->samples[i] & ~mask) | (native & mask);
    word->native = native;
}

const SoftwareRdpWord *software_rdp_scanout_word(SoftwareRdp *s, uint32_t address, unsigned bytes, uint32_t native) {
    unsigned index = address / 4;
    SoftwareRdpWord *page = s->pages[index / SOFTWARE_RDP_PAGE_WORDS];
    if (!page)
        return NULL;
    SoftwareRdpWord *word = page + index % SOFTWARE_RDP_PAGE_WORDS;
    sync_word(word, native, bytes);
    return word;
}

static SoftwareRdpWord *shadow_page(SoftwareRdp *s, unsigned index) {
    SoftwareRdpWord **page = &s->pages[index];
    if (!*page) {
        *page = calloc(SOFTWARE_RDP_PAGE_WORDS, sizeof(**page));
        if (!*page) {
            s->fail("Software RDP shadow allocation failed", index * SOFTWARE_RDP_PAGE_WORDS * 4);
            abort();
        }
    }
    return *page;
}

static SoftwareRdpWord *raster_word(SoftwareRdp *s, uint32_t address, unsigned bytes) {
    unsigned index = address / 4;
    SoftwareRdpWord *word = shadow_page(s, index / SOFTWARE_RDP_PAGE_WORDS) + index % SOFTWARE_RDP_PAGE_WORDS;
    sync_word(word, recomp_ram_load32(s->ram, address & ~3u), bytes);
    return word;
}

/* Color and depth stores are naturally aligned and never straddle a 64-byte group. */
static void mark_write(SoftwareRdp *s, uint32_t address, unsigned bytes) {
    if (s->written)
        s->written[address / 64] |= ((UINT64_C(1) << bytes) - 1) << (address & 63);
}

/* An aligned fill covers all four 2x samples of every native pixel. Copy
 * the fill pattern once per RDRAM word, including clears of depth images. */
static void fill_span(SoftwareRdp *s, uint32_t start, uint32_t end, unsigned bytes) {
    if (end > s->ram_size)
        end = (uint32_t)s->ram_size;
    if (start >= end)
        return;
    for (uint32_t address = start & ~3u; address < end; address += 4) {
        unsigned first = address < start ? start - address : 0;
        unsigned limit = end - address < 4 ? end - address : 4;
        uint32_t mask = (UINT32_MAX >> (first * 8)) & (UINT32_MAX << ((4 - limit) * 8));
        uint32_t fill = s->fill & mask;
        SoftwareRdpWord *word = raster_word(s, address, bytes);
        for (unsigned sample = 0; sample < SOFTWARE_RDP_SAMPLES; sample++)
            word->samples[sample] = (word->samples[sample] & ~mask) | fill;
        word->native = (word->native & ~mask) | fill;
        mark_write(s, address + first, limit - first);
        recomp_ram_store32(s->ram, address, word->native);
    }
}

static uint32_t read_pixel(const SoftwareRdpWord *word, unsigned sample, uint32_t address, unsigned bytes) {
    uint32_t value = sample == NATIVE_SAMPLE ? word->native : word->samples[sample];
    return (value >> software_rdp_pixel_shift(address, bytes)) & software_rdp_pixel_mask(bytes);
}

static void write_pixel(SoftwareRdp *s, SoftwareRdpWord *word, uint32_t address, unsigned bytes, unsigned sample,
                        uint32_t value) {
    unsigned shift = software_rdp_pixel_shift(address, bytes);
    uint32_t mask = software_rdp_pixel_mask(bytes);
    uint32_t *pixel = sample == NATIVE_SAMPLE ? &word->native : &word->samples[sample];
    *pixel = (*pixel & ~(mask << shift)) | ((value & mask) << shift);
    if (sample == NATIVE_SAMPLE) {
        /* Rasterization owns this word in a private snapshot or while the
         * guest is parked. Collect publishes only the requested bytes. */
        mark_write(s, address, bytes);
        recomp_ram_store32(s->ram, address & ~3u, *pixel);
    }
}

static bool uses_depth(const SoftwareRdp *s, bool depth, unsigned cycle) {
    return cycle < 2 && (s->low & 0x30) && s->depth_set && (depth || (s->low & 4));
}

typedef struct {
    SoftwareRdpWord *word;
    uint32_t address;
    uint16_t encoded;
} DepthSample;

static bool test_depth(SoftwareRdp *s, unsigned index, unsigned sample, float z, DepthSample *result) {
    uint32_t address = s->depth_address + index * 2;
    if (address + 2 > s->ram_size)
        return false;
    SoftwareRdpWord *word = raster_word(s, address, 2);
    uint16_t encoded = encode_depth(s->low & 4 ? s->primitive_z : z);
    if ((s->low & 0x10) && encoded > (read_pixel(word, sample, address, 2) & 0xfffc))
        return false;
    *result = (DepthSample){word, address, encoded};
    return true;
}

static void fragment(SoftwareRdp *s, unsigned index, unsigned sample, Color shade, bool textured, unsigned tile,
                     float u, float v, bool depth, float z, const DepthSample *tested_depth) {
    unsigned bytes = 1u << (s->color.size - 1);
    uint32_t address = s->color.address + index * bytes;
    if (address + bytes > s->ram_size)
        return;
    unsigned cycle = cycle_type(s);
    if (cycle == 3) {
        SoftwareRdpWord *word = raster_word(s, address, bytes);
        write_pixel(s, word, address, bytes, sample, s->fill >> software_rdp_pixel_shift(address, bytes));
        return;
    }
    Color tex0 = {{0}}, tex1 = {{0}};
    if (textured) {
        unsigned reads = texture_reads(s, cycle);
        if (cycle == 1) {
            if (reads & 1)
                tex0 = software_rdp_sample(s, &s->tiles[tile], u, v);
            if (reads & 2)
                tex1 = software_rdp_sample(s, &s->tiles[(tile + 1) & 7], u, v);
        } else if (reads) {
            tex0 = tex1 = software_rdp_sample(s, &s->tiles[tile], u, v);
        }
    }
    Color color = cycle == 2 ? tex0 : combine_pixel(s, shade, tex0, tex1);
    if (((s->low & 1) && (cycle == 2 ? color.c[3] == 0 : color.c[3] < s->blend.c[3])) ||
        (cycle < 2 && (s->low & 0x1000) && !color.c[3]))
        return;
    if (tested_depth || uses_depth(s, depth, cycle)) {
        DepthSample late_depth;
        if (!tested_depth) {
            if (!test_depth(s, index, sample, z, &late_depth))
                return;
            tested_depth = &late_depth;
        }
        if (s->low & 0x20)
            write_pixel(s, tested_depth->word, tested_depth->address, 2, sample, tested_depth->encoded);
    }
    SoftwareRdpWord *word = raster_word(s, address, bytes);
    if (cycle < 2 && (s->low & 0x4000)) {
        Color memory = decode_color(read_pixel(word, sample, address, bytes), bytes);
        if (cycle == 1)
            color = blend_pixel(s, color, memory, shade.c[3], 0);
        color = blend_pixel(s, color, memory, shade.c[3], cycle == 1);
    }
    if (bytes == 4) {
        uint32_t bits = ((uint32_t)color.c[0] << 24) | (color.c[1] << 16) | (color.c[2] << 8) | color.c[3];
        write_pixel(s, word, address, bytes, sample, bits);
    } else if (bytes == 2) {
        unsigned bits = ((color.c[0] >> 3) << 11) | ((color.c[1] >> 3) << 6) | ((color.c[2] >> 3) << 1) | 1;
        write_pixel(s, word, address, bytes, sample, bits);
    } else
        write_pixel(s, word, address, bytes, sample, color.c[0]);
}

/* Clip floating-point edges before conversion, including triangles well outside the target. */
static unsigned bound(float edge, unsigned lo, unsigned hi) {
    return (unsigned)fminf((float)hi, fmaxf((float)lo, ceilf(edge - 0.5f)));
}

static bool drawable(const SoftwareRdp *s) {
    return s->color.width && s->color.size && s->x1 > s->x0 && s->y1 > s->y0;
}

typedef struct {
    unsigned x0, y0, x1, y1;
} RasterBounds;

static RasterBounds raster_scissor(const SoftwareRdp *s, unsigned scale) {
    unsigned width = s->color.width * scale;
    RasterBounds bounds = {(s->x0 * scale + 3) / 4, (s->y0 * scale + 3) / 4, (s->x1 * scale + 3) / 4,
                           (s->y1 * scale + 3) / 4};
    if (bounds.x1 > width)
        bounds.x1 = width;
    return bounds;
}

static RasterBounds band_scissor(const SoftwareRdp *s, unsigned scale, unsigned first, unsigned end) {
    RasterBounds clip = raster_scissor(s, scale);
    clip.y0 = SDL_max(clip.y0, first * scale);
    clip.y1 = SDL_min(clip.y1, end * scale);
    return clip;
}

/* Enclose both sample grids, including pixels touched only by the 2x pass. */
static RasterBounds raster_region(const SoftwareRdp *s, float left, float top, float right, float bottom) {
    RasterBounds clip = raster_scissor(s, 1);
    return (RasterBounds){bound(floorf(left), s->x0 / 4, clip.x1), bound(floorf(top), s->y0 / 4, clip.y1),
                          bound(floorf(right) + 1, s->x0 / 4, clip.x1), bound(floorf(bottom) + 1, s->y0 / 4, clip.y1)};
}

typedef struct {
    uint32_t base;
    unsigned stride, bytes;
} RasterImage;

static uint32_t pixel_address(RasterImage image, unsigned x, unsigned y) {
    return image.base + y * image.stride + x * image.bytes;
}

static bool split_at(RasterImage image, RasterBounds region, unsigned row, unsigned block) {
    return (pixel_address(image, region.x1, row - 1) - 1) / block < pixel_address(image, region.x0, row) / block;
}

static void prepare_shadow(SoftwareRdp *s, uint32_t first, uint32_t end) {
    const unsigned page_bytes = SOFTWARE_RDP_PAGE_WORDS * 4;
    for (unsigned i = first / page_bytes; i <= (end - 1) / page_bytes; i++)
        shadow_page(s, i);
}

static void raster_rows(SoftwareRdp *s, SoftwareRasterRows draw_rows, void *draw, RasterBounds region, bool depth,
                        bool fill) {
    if (region.x0 >= region.x1 || region.y0 >= region.y1)
        return;
    unsigned height = region.y1 - region.y0;
    unsigned bands = (region.x1 - region.x0) * height / (fill ? 16384 : 2048);
    unsigned available = s->workers ? s->workers->count + 1 : 1;
    if (bands > available)
        bands = available;
    if (bands > height)
        bands = height;
    unsigned cuts[SOFTWARE_RASTER_THREADS + 1] = {region.y0};
    unsigned count = 1;

    if (bands >= 2) {
        unsigned bytes = 1u << (s->color.size - 1), width = s->color.width;
        RasterImage color = {s->color.address, width * bytes, bytes};
        RasterImage z = {s->depth_address, width * 2, 2};
        bool z_test = uses_depth(s, depth, cycle_type(s));
        unsigned block = s->written ? 64 : 4;
        uint32_t color_first = pixel_address(color, region.x0, region.y0);
        uint32_t color_end = pixel_address(color, region.x1, region.y1 - 1);
        uint32_t z_first = pixel_address(z, region.x0, region.y0);
        uint32_t z_end = pixel_address(z, region.x1, region.y1 - 1);
        bool separated = (color_end - 1) / block < z_first / block || (z_end - 1) / block < color_first / block;

        /* Workers share shadow words and the write mask, but each owns whole
         * blocks of both images. Aliased color/Z and clipped memory stay serial. */
        if (color_end <= s->ram_size && (!z_test || (z_end <= s->ram_size && separated))) {
            for (unsigned i = 1; i < bands; i++) {
                unsigned row = region.y0 + height * i / bands;
                if (row <= cuts[count - 1])
                    continue;
                while (row < region.y1 &&
                       (!split_at(color, region, row, block) || (z_test && !split_at(z, region, row, block))))
                    row++;
                if (row == region.y1)
                    break;
                cuts[count++] = row;
            }
            if (count > 1) {
                /* Allocate before fan-out: two bands can share a page table
                 * entry even though they access different words in that page. */
                prepare_shadow(s, color_first, color_end);
                if (z_test)
                    prepare_shadow(s, z_first, z_end);
            }
        }
    }

    if (count == 1) {
        draw_rows(draw, region.y0, region.y1);
    } else {
        cuts[count] = region.y1;
        software_raster_workers_draw(s->workers, draw_rows, draw, cuts, count);
    }
}

typedef struct {
    SoftwareRdp *rdp;
    float left, top, right, bottom;
    float u, v, du, dv;
    unsigned tile;
    bool textured, flip, aligned_fill;
} RectangleDraw;

static void rectangle_rows(void *opaque, unsigned first, unsigned end) {
    const RectangleDraw *rect = opaque;
    SoftwareRdp *s = rect->rdp;
    for (unsigned scale = 1; scale <= SOFTWARE_RDP_SCALE; scale *= SOFTWARE_RDP_SCALE) {
        unsigned shift = scale == SOFTWARE_RDP_SCALE;
        RasterBounds scissor = band_scissor(s, scale, first, end);
        unsigned x0 = bound(rect->left * scale, scissor.x0, scissor.x1);
        unsigned x1 = bound(rect->right * scale, scissor.x0, scissor.x1);
        unsigned y0 = bound(rect->top * scale, scissor.y0, scissor.y1);
        unsigned y1 = bound(rect->bottom * scale, scissor.y0, scissor.y1);
        if (rect->aligned_fill) {
            unsigned bytes = 1u << (s->color.size - 1);
            for (unsigned y = y0; y < y1; y++) {
                uint32_t row = s->color.address + y * s->color.width * bytes;
                fill_span(s, row + x0 * bytes, row + x1 * bytes, bytes);
            }
            return;
        }
        float step = 1.0f / scale;
        for (unsigned y = y0; y < y1; y++) {
            unsigned row = (y >> shift) * s->color.width;
            float dy = y * step - rect->top;
            for (unsigned x = x0; x < x1; x++) {
                unsigned sample = shift ? software_rdp_sample_index(x, y) : NATIVE_SAMPLE;
                float dx = x * step - rect->left;
                fragment(s, row + (x >> shift), sample, (Color){{0}}, rect->textured, rect->tile,
                         rect->u + rect->du * (rect->flip ? dy : dx), rect->v + rect->dv * (rect->flip ? dx : dy),
                         false, 0, NULL);
            }
        }
    }
}

static void rectangle(SoftwareRdp *s, const uint32_t *w, bool textured, bool flip) {
    if (!drawable(s))
        return;
    unsigned cycle = cycle_type(s);
    /* Left, top and scissor bounds are in quarter-pixel units. */
    unsigned quarter_pixels = (w[1] >> 12) | w[1] | s->x0 | s->y0 | s->x1 | s->y1;
    RectangleDraw rect = {.rdp = s,
                          .left = ((w[1] >> 12) & 4095) * 0.25f,
                          .top = (w[1] & 4095) * 0.25f,
                          .right = ((w[0] >> 12) & 4095) * 0.25f,
                          .bottom = (w[0] & 4095) * 0.25f,
                          .tile = (w[1] >> 24) & 7,
                          .textured = textured,
                          .flip = flip,
                          .aligned_fill = cycle == 3 && !(quarter_pixels & 3)};
    if (cycle >= 2) {
        rect.right = floorf(rect.right) + 1;
        rect.bottom = floorf(rect.bottom) + 1;
    }
    if (textured) {
        rect.u = (int16_t)(w[2] >> 16) / 32.f;
        rect.v = (int16_t)w[2] / 32.f;
        rect.du = (int16_t)(w[3] >> 16) / (cycle == 2 ? 4096.f : 1024.f);
        rect.dv = (int16_t)w[3] / 1024.f;
    }
    RasterBounds region = raster_region(s, rect.left, rect.top, rect.right, rect.bottom);
    raster_rows(s, rectangle_rows, &rect, region, false, rect.aligned_fill);
}

static double edge(const float a[4], const float b[4], double x, double y) {
    return ((double)b[0] - a[0]) * (y - a[1]) - ((double)b[1] - a[1]) * (x - a[0]);
}

/* Edges shared by the two halves of a band belong to exactly one half. */
static bool top_left(const float a[4], const float b[4]) {
    return a[1] > b[1] || (a[1] == b[1] && a[0] < b[0]);
}

typedef struct {
    double x, y, dx, dy;
} TriangleEdge;

static TriangleEdge triangle_edge(const float a[4], const float b[4]) {
    return (TriangleEdge){a[0], a[1], (double)b[0] - a[0], (double)b[1] - a[1]};
}

static float perspective_coord(float texel, float reciprocal) {
    if (reciprocal <= 0.f)
        return 1023.96875f;
    float coord = texel / reciprocal * 16384.f;
    coord = coord < 1023.96875f ? coord : 1023.96875f;
    return coord > -1024.f ? coord : -1024.f;
}

static void raster_triangle(SoftwareRdp *s, const RecompRdpTriangle *mesh, const RecompRdpVertex *vertices,
                            unsigned scale, unsigned first, unsigned end) {
    const RecompRdpVertex *a = vertices, *b = vertices + 1, *c = vertices + 2;
    double area = edge(a->position, b->position, c->position[0], c->position[1]);
    if (!area)
        return;
    if (area < 0) {
        b = vertices + 2;
        c = vertices + 1;
        area = -area;
    }
    const float *p = a->position, *q = b->position, *r = c->position;
    RasterBounds scissor = band_scissor(s, scale, first, end);
    unsigned x0 = bound(fminf(p[0], fminf(q[0], r[0])) * scale, scissor.x0, scissor.x1);
    unsigned x1 = bound(floorf(fmaxf(p[0], fmaxf(q[0], r[0])) * scale) + 1, scissor.x0, scissor.x1);
    unsigned y0 = bound(fminf(p[1], fminf(q[1], r[1])) * scale, scissor.y0, scissor.y1);
    unsigned y1 = bound(floorf(fmaxf(p[1], fmaxf(q[1], r[1])) * scale) + 1, scissor.y0, scissor.y1);
    bool e0 = top_left(q, r), e1 = top_left(r, p), e2 = top_left(p, q);
    const TriangleEdge ea = triangle_edge(q, r), eb = triangle_edge(r, p), ec = triangle_edge(p, q);
    unsigned cycle = cycle_type(s);
    bool textured = mesh->texture && texture_reads(s, cycle);
    /* Alpha-tested draws must keep their original depth access order. */
    bool early_depth = (s->low & 0x10) && !(s->low & 0x1001) && uses_depth(s, mesh->depth, cycle);
    unsigned bytes = 1u << (s->color.size - 1);
#ifdef SOFTWARE_RDP_SSE2
    const __m128 shade_a = _mm_loadu_ps(a->color), shade_b = _mm_loadu_ps(b->color), shade_c = _mm_loadu_ps(c->color);
    const __m128d ab_x = _mm_set_pd(eb.x, ea.x), ab_y = _mm_set_pd(eb.y, ea.y);
    const __m128d ab_dx = _mm_set_pd(eb.dx, ea.dx), ab_dy = _mm_set_pd(eb.dy, ea.dy);
    const __m128d area_pair = _mm_set1_pd(area), zero = _mm_setzero_pd();
    const int exclusive = (e0 ? 0 : 1) | (e1 ? 0 : 2);
#endif
    unsigned shift = scale == SOFTWARE_RDP_SCALE;
    double step = 1.0 / scale;
    for (unsigned y = y0; y < y1; y++) {
        unsigned row = (y >> shift) * s->color.width;
        double sy = (y + 0.5) * step;
        double cy = ec.dx * (sy - ec.y);
#ifdef SOFTWARE_RDP_SSE2
        const __m128d ab_row = _mm_mul_pd(ab_dx, _mm_sub_pd(_mm_set1_pd(sy), ab_y));
#else
        double ay = ea.dx * (sy - ea.y), by = eb.dx * (sy - eb.y);
#endif
        for (unsigned x = x0; x < x1; x++) {
            double sx = (x + 0.5) * step;
            double wc = cy - ec.dy * (sx - ec.x);
            if (wc < 0 || (!wc && !e2))
                continue;
#ifdef SOFTWARE_RDP_SSE2
            __m128d ab = _mm_sub_pd(ab_row, _mm_mul_pd(ab_dy, _mm_sub_pd(_mm_set1_pd(sx), ab_x)));
            if (_mm_movemask_pd(_mm_cmplt_pd(ab, zero)) || (_mm_movemask_pd(_mm_cmpeq_pd(ab, zero)) & exclusive))
                continue;
            __m128 weights = _mm_cvtpd_ps(_mm_div_pd(ab, area_pair));
            float fa = _mm_cvtss_f32(weights);
            float fb = _mm_cvtss_f32(_mm_shuffle_ps(weights, weights, _MM_SHUFFLE(1, 1, 1, 1)));
#else
            double wa = ay - ea.dy * (sx - ea.x), wb = by - eb.dy * (sx - eb.x);
            if (wa < 0 || wb < 0 || (!wa && !e0) || (!wb && !e1))
                continue;
            float fa = (float)(wa / area), fb = (float)(wb / area);
#endif
            float fc = (float)(wc / area);
            unsigned index = row + (x >> shift);
            unsigned sample = shift ? software_rdp_sample_index(x, y) : NATIVE_SAMPLE;
            float z = fa * p[2] + fb * q[2] + fc * r[2];
            DepthSample depth;
            if (early_depth &&
                (s->color.address + index * bytes + bytes > s->ram_size || !test_depth(s, index, sample, z, &depth)))
                continue;
#ifdef SOFTWARE_RDP_SSE2
            Color shade = interpolate_shade(shade_a, shade_b, shade_c, fa, fb, fc);
#else
            Color shade;
            for (unsigned k = 0; k < 4; k++) {
                float value = fa * a->color[k] + fb * b->color[k] + fc * c->color[k];
                value = value > 0.f ? value : 0.f;
                shade.c[k] = (uint8_t)((value < 1.f ? value : 1.f) * 255 + 0.5f);
            }
#endif
            float u = 0.f, v = 0.f;
            if (textured) {
                u = fa * a->uv[0] + fb * b->uv[0] + fc * c->uv[0];
                v = fa * a->uv[1] + fb * b->uv[1] + fc * c->uv[1];
                if (s->high & 0x80000) {
                    float w = fa * a->reciprocal + fb * b->reciprocal + fc * c->reciprocal;
                    u = perspective_coord(u, w);
                    v = perspective_coord(v, w);
                }
            }
            fragment(s, index, sample, shade, textured, mesh->tile, u, v, mesh->depth, z, early_depth ? &depth : NULL);
        }
    }
}

typedef struct {
    SoftwareRdp *rdp;
    const RecompRdpTriangle *mesh;
} TriangleDraw;

static void triangle_rows(void *opaque, unsigned first, unsigned end) {
    const TriangleDraw *draw = opaque;
    const RecompRdpTriangle *mesh = draw->mesh;
    /* Keep the original sample order within every band, including coverage
     * from both halves of the decoded triangle. */
    for (unsigned scale = 1; scale <= SOFTWARE_RDP_SCALE; scale *= SOFTWARE_RDP_SCALE)
        for (unsigned n = 0; n < mesh->count; n += 3)
            raster_triangle(draw->rdp, mesh, &mesh->vertices[n], scale, first, end);
}

static void raster_mesh(SoftwareRdp *s, const RecompRdpTriangle *mesh) {
    float left = mesh->vertices[0].position[0], top = mesh->vertices[0].position[1];
    float right = left, bottom = top;
    for (unsigned i = 1; i < mesh->count; i++) {
        const float *p = mesh->vertices[i].position;
        left = fminf(left, p[0]);
        right = fmaxf(right, p[0]);
        top = fminf(top, p[1]);
        bottom = fmaxf(bottom, p[1]);
    }
    TriangleDraw draw = {s, mesh};
    RasterBounds region = raster_region(s, left, top, right, bottom);
    raster_rows(s, triangle_rows, &draw, region, mesh->depth, false);
}

static void command(SoftwareRdp *s, unsigned op, const uint32_t *words) {
    uint32_t a = words[0], b = words[1];
    Tile *t = &s->tiles[(b >> 24) & 7];
    switch (op) {
        case RDP_CMD_TEX_RECT:
        case RDP_CMD_TEX_RECT_FLIP:
        case RDP_CMD_FILL_RECT:
            rectangle(s, words, op != RDP_CMD_FILL_RECT, op == RDP_CMD_TEX_RECT_FLIP);
            break;
        case RDP_CMD_FULL_SYNC:
            s->sync = true;
            break;
        case RDP_CMD_SET_SCISSOR:
            s->x0 = (a >> 12) & 4095;
            s->y0 = a & 4095;
            s->x1 = (b >> 12) & 4095;
            s->y1 = b & 4095;
            break;
        case RDP_CMD_SET_PRIM_DEPTH:
            s->primitive_z = ((b >> 16) & 32767) / 32768.f;
            break;
        case RDP_CMD_SET_OTHER_MODES:
            s->high = a & 0xffffff;
            s->low = b;
            break;
        case RDP_CMD_LOAD_TLUT:
        case RDP_CMD_LOAD_BLOCK:
        case RDP_CMD_LOAD_TILE:
            software_rdp_load(s, t, a, b);
            if (op != RDP_CMD_LOAD_TILE)
                break;
            /* fall through: LoadTile latches sampling bounds */
        case RDP_CMD_SET_TILE_SIZE:
            t->sl = (a >> 12) & 4095;
            t->tl = a & 4095;
            t->sh = (b >> 12) & 4095;
            t->th = b & 4095;
            break;
        case RDP_CMD_SET_TILE:
            t->fmt = (a >> 21) & 7;
            t->siz = (a >> 19) & 3;
            t->line = (a >> 9) & 511;
            t->tmem = a & 511;
            t->palette = (b >> 20) & 15;
            t->ct = (b >> 18) & 3;
            t->mt = (b >> 14) & 15;
            t->st = (b >> 10) & 15;
            t->cs = (b >> 8) & 3;
            t->ms = (b >> 4) & 15;
            t->ss = b & 15;
            break;
        case RDP_CMD_SET_FILL_COLOR:
            s->fill = b;
            break;
        case RDP_CMD_SET_FOG_COLOR:
            s->fog = rgba32(b);
            break;
        case RDP_CMD_SET_BLEND_COLOR:
            s->blend = rgba32(b);
            break;
        case RDP_CMD_SET_PRIM_COLOR:
            s->prim = rgba32(b);
            s->prim_lod = a & 255;
            break;
        case RDP_CMD_SET_ENV_COLOR:
            s->env = rgba32(b);
            break;
        case RDP_CMD_SET_COMBINE:
            s->combine[0] = (CombineCycle){.a = (a >> 20) & 15,
                                           .b = b >> 28,
                                           .mul = (a >> 15) & 31,
                                           .add = (b >> 15) & 7,
                                           .alpha_a = (a >> 12) & 7,
                                           .alpha_b = (b >> 12) & 7,
                                           .alpha_mul = (a >> 9) & 7,
                                           .alpha_add = (b >> 9) & 7};
            s->combine[1] = (CombineCycle){.a = (a >> 5) & 15,
                                           .b = (b >> 24) & 15,
                                           .mul = a & 31,
                                           .add = (b >> 6) & 7,
                                           .alpha_a = (b >> 21) & 7,
                                           .alpha_b = (b >> 3) & 7,
                                           .alpha_mul = (b >> 18) & 7,
                                           .alpha_add = b & 7};
            prepare_combiner(&s->combine[0]);
            prepare_combiner(&s->combine[1]);
            break;
        case RDP_CMD_SET_TEXTURE_IMAGE:
        case RDP_CMD_SET_COLOR_IMAGE: {
            RdpImage image = {b & 0x03ffffff, (a & 4095) + 1, (a >> 19) & 3, (a >> 21) & 7};
            if (op == RDP_CMD_SET_TEXTURE_IMAGE)
                s->image = image;
            else {
                if (image.size >= 2)
                    image.address &= ~((1u << (image.size - 1)) - 1);
                if (!((image.format == 0 && image.size >= 2) ||
                      ((image.format == 2 || image.format == 4) && image.size == 1)))
                    image.width = 0;
                s->color = image;
            }
            break;
        }
        case RDP_CMD_SET_DEPTH_IMAGE:
            s->depth_address = b & 0x03fffffe;
            s->depth_set = true;
            break;
    }
}

void software_rdp_draw(SoftwareRdp *s, const uint32_t *words, size_t count) {
    s->sync = false;
    for (size_t i = 0; i < count;) {
        uint32_t first = words[i] | 0xc0000000u;
        unsigned op = first >> 24;
        size_t triangle_words = recomp_rdp_triangle_words(first);
        size_t length = triangle_words ? triangle_words : op == RDP_CMD_TEX_RECT || op == RDP_CMD_TEX_RECT_FLIP ? 4 : 2;
        if (length > count - i) {
            fprintf(stderr, "Software RDP: truncated opcode %02x at word %zu\n", op & 0x3f, i);
            break;
        }
        if (triangle_words) {
            if (drawable(s)) {
                uint32_t packet[RECOMP_RDP_TRIANGLE_WORDS];
                memcpy(packet, words + i, length * sizeof(*words));
                packet[0] = first;
                RecompRdpTriangle mesh;
                if (recomp_rdp_triangle_decode(packet, length, &mesh) && mesh.count)
                    raster_mesh(s, &mesh);
            }
        } else
            command(s, op, words + i);
        i += length;
    }
}
