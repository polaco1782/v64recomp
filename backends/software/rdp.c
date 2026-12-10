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

/* Prepare on the raster owner before parallel scanline bands read these tiles. */
static void prepare_draw_tiles(SoftwareRdp *s, unsigned tile) {
    unsigned cycle = cycle_type(s), reads = texture_reads(s, cycle);
    if (cycle == 3)
        return;
    if ((reads & 1) || (cycle != 1 && reads))
        software_rdp_prepare_tile(s, tile);
    if (cycle == 1 && (reads & 2))
        software_rdp_prepare_tile(s, (tile + 1) & 7);
}

#ifdef SOFTWARE_RDP_SSE2
static inline __m128i color_words(Color color) {
    return _mm_unpacklo_epi8(_mm_cvtsi32_si128((int32_t)color.packed), _mm_setzero_si128());
}

static inline Color color_bytes(__m128i channels) {
    __m128i words = _mm_packs_epi32(channels, channels);
    return (Color){.packed = (uint32_t)_mm_cvtsi128_si32(_mm_packus_epi16(words, words))};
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

#endif

/* First cycle adds primitive LOD to texel RGB and modulates texel alpha by
 * primitive alpha. The second shades that RGB, adds environment RGB and passes alpha. */
static bool uses_texel_lod_shade(const CombineCycle mux[2]) {
    const CombineCycle *a = &mux[0], *b = &mux[1];
    return a->a == 6 && a->b >= 6 && a->mul == 14 && a->add == 1 && a->alpha_a == 1 && a->alpha_b == 7 &&
           a->alpha_mul == 3 && a->alpha_add == 7 && b->a == 0 && b->b >= 6 && b->mul == 4 && b->add == 5 &&
           !b->alpha_product && b->alpha_add == 0;
}

static inline Color combine_texel_lod_shade(const SoftwareRdp *s, Color texel, Color shade) {
#ifdef SOFTWARE_RDP_SSE2
    __m128i zero = _mm_setzero_si128();
    __m128i lod = _mm_cvtsi32_si128((int32_t)(s->prim_lod * 0x010101u));
    __m128i base = _mm_adds_epu8(_mm_cvtsi32_si128((int32_t)texel.packed), lod);
    uint32_t factor = (shade.packed & 0x00ffffffu) | (s->prim.packed & 0xff000000u);
    __m128i product =
        _mm_mullo_epi16(_mm_unpacklo_epi8(base, zero), _mm_unpacklo_epi8(_mm_cvtsi32_si128((int32_t)factor), zero));
    /* Rounded division by 255 is exact in 16-bit lanes for byte products. */
    __m128i biased = _mm_add_epi16(product, _mm_set1_epi16(128));
    __m128i result = _mm_srli_epi16(_mm_add_epi16(biased, _mm_srli_epi16(biased, 8)), 8);
    __m128i env = _mm_cvtsi32_si128((int32_t)(s->env.packed & 0x00ffffffu));
    result = _mm_adds_epu8(_mm_packus_epi16(result, zero), env);
    return (Color){.packed = (uint32_t)_mm_cvtsi128_si32(result)};
#else
    Color out;
    for (unsigned k = 0; k < 3; k++) {
        unsigned base = texel.c[k] + s->prim_lod;
        if (base > 255)
            base = 255;
        out.c[k] = (uint8_t)clamp8((base * shade.c[k] + 127) / 255 + s->env.c[k]);
    }
    out.c[3] = (uint8_t)((texel.c[3] * s->prim.c[3] + 127) / 255);
    return out;
#endif
}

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

/* Cycle zero mixes fog and incoming RGB using shade alpha and its
 * complement. If both cycle-one RGB inputs select the pixel, it passes through. */
static bool uses_shade_fog_blend(unsigned mode) {
    return (mode >> 30) == 3 && ((mode >> 26) & 3) == 2 && ((mode >> 22) & 3) == 0 && ((mode >> 18) & 3) == 0 &&
           ((mode >> 28) & 3) == 0 && ((mode >> 20) & 3) == 0;
}

static inline Color blend_shade_fog(Color pixel, Color fog, unsigned alpha) {
    if (!alpha)
        return pixel;
    if (alpha == 255) {
        fog.c[3] = pixel.c[3];
        return fog;
    }
#ifdef SOFTWARE_RDP_SSE2
    __m128i sum = _mm_add_epi16(_mm_mullo_epi16(color_words(pixel), _mm_set1_epi16((short)(255 - alpha))),
                                _mm_mullo_epi16(color_words(fog), _mm_set1_epi16((short)alpha)));
    /* The blender truncates the weighted sum divided by 255. */
    __m128i quotient = _mm_srli_epi16(_mm_add_epi16(_mm_add_epi16(sum, _mm_set1_epi16(1)), _mm_srli_epi16(sum, 8)), 8);
    uint32_t rgb = (uint32_t)_mm_cvtsi128_si32(_mm_packus_epi16(quotient, quotient));
    return (Color){.packed = (pixel.packed & 0xff000000u) | (rgb & 0x00ffffffu)};
#else
    for (unsigned k = 0; k < 3; k++)
        pixel.c[k] = (uint8_t)((pixel.c[k] * (255 - alpha) + fog.c[k] * alpha) / 255u);
    return pixel;
#endif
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

/* Color and depth stores are naturally aligned and never straddle a 64-byte group. */
static void mark_write(SoftwareRdp *s, uint32_t address, unsigned bytes) {
    if (s->written)
        s->written[address / 64] |= ((UINT64_C(1) << bytes) - 1) << (address & 63);
}

/* Fill whole RDRAM words, preserving neighboring pixels at either end. */
static void fill_span(SoftwareRdp *s, uint32_t start, uint32_t end) {
    if (end > s->ram_size)
        end = (uint32_t)s->ram_size;
    if (start >= end)
        return;
    for (uint32_t address = start & ~3u; address < end; address += 4) {
        unsigned first = address < start ? start - address : 0;
        unsigned limit = end - address < 4 ? end - address : 4;
        uint32_t mask = (UINT32_MAX >> (first * 8)) & (UINT32_MAX << ((4 - limit) * 8));
        uint32_t fill = s->fill & mask;
        if (mask != UINT32_MAX)
            fill |= recomp_ram_load32(s->ram, address) & ~mask;
        mark_write(s, address + first, limit - first);
        recomp_ram_store32(s->ram, address, fill);
    }
}

static uint32_t read_pixel(const SoftwareRdp *s, uint32_t address, unsigned bytes) {
    if (bytes == 4)
        return recomp_ram_load32(s->ram, address & ~3u);
    if (bytes == 2)
        return recomp_ram_load16(s->ram, address);
    return recomp_ram_load8(s->ram, address);
}

static void write_pixel(SoftwareRdp *s, uint32_t address, unsigned bytes, uint32_t value) {
    address &= ~(bytes - 1);
    mark_write(s, address, bytes);
    if (bytes == 4)
        recomp_ram_store32(s->ram, address, value);
    else if (bytes == 2)
        recomp_ram_store16(s->ram, address, (uint16_t)value);
    else
        recomp_ram_store8(s->ram, address, (uint8_t)value);
}

static bool uses_depth(const SoftwareRdp *s, bool depth, unsigned cycle) {
    return cycle < 2 && (s->low & 0x30) && s->depth_set && (depth || (s->low & 4));
}

typedef struct {
    uint32_t address;
    uint16_t encoded;
} DepthSample;

static bool test_depth(SoftwareRdp *s, unsigned index, float z, DepthSample *result) {
    uint32_t address = s->depth_address + index * 2;
    if (address + 2 > s->ram_size)
        return false;

    uint16_t encoded = encode_depth(s->low & 4 ? s->primitive_z : z);
    if ((s->low & 0x10) && encoded > (read_pixel(s, address, 2) & 0xfffc))
        return false;
    *result = (DepthSample){address, encoded};
    return true;
}

static void fragment(SoftwareRdp *s, unsigned index, Color shade, bool textured, unsigned tile, float u, float v,
                     bool depth, float z, const DepthSample *tested_depth) {
    unsigned bytes = 1u << (s->color.size - 1);
    uint32_t address = s->color.address + index * bytes;
    if (address + bytes > s->ram_size)
        return;
    unsigned cycle = cycle_type(s);
    if (cycle == 3) {
        write_pixel(s, address, bytes, s->fill >> software_rdp_pixel_shift(address, bytes));
        return;
    }
    Color tex0 = {{0}}, tex1 = {{0}};
    if (textured) {
        unsigned reads = texture_reads(s, cycle);
        if (cycle == 1) {
            if (reads & 1)
                tex0 = software_rdp_sample(s, tile, u, v);
            if (reads & 2)
                tex1 = software_rdp_sample(s, (tile + 1) & 7, u, v);
        } else if (reads) {
            tex0 = tex1 = software_rdp_sample(s, tile, u, v);
        }
    }
    Color color;
    if (cycle == 2)
        color = tex0;
    else if (cycle == 1 && s->texel_lod_shade)
        color = combine_texel_lod_shade(s, tex0, shade);
    else
        color = combine_pixel(s, shade, tex0, tex1);
    if (((s->low & 1) && (cycle == 2 ? color.c[3] == 0 : color.c[3] < s->blend.c[3])) ||
        (cycle < 2 && (s->low & 0x1000) && !color.c[3]))
        return;
    if (tested_depth || uses_depth(s, depth, cycle)) {
        DepthSample late_depth;
        if (!tested_depth) {
            if (!test_depth(s, index, z, &late_depth))
                return;
            tested_depth = &late_depth;
        }
        if (s->low & 0x20)
            write_pixel(s, tested_depth->address, 2, tested_depth->encoded);
    }

    if (s->shade_fog_blend)
        color = blend_shade_fog(color, s->fog, shade.c[3]);
    else if (cycle < 2 && (s->low & 0x4000)) {
        Color memory = decode_color(read_pixel(s, address, bytes), bytes);
        if (cycle == 1)
            color = blend_pixel(s, color, memory, shade.c[3], 0);
        color = blend_pixel(s, color, memory, shade.c[3], cycle == 1);
    }
    if (bytes == 4) {
        uint32_t bits = ((uint32_t)color.c[0] << 24) | (color.c[1] << 16) | (color.c[2] << 8) | color.c[3];
        write_pixel(s, address, bytes, bits);
    } else if (bytes == 2) {
        unsigned bits = ((color.c[0] >> 3) << 11) | ((color.c[1] >> 3) << 6) | ((color.c[2] >> 3) << 1) | 1;
        write_pixel(s, address, bytes, bits);
    } else
        write_pixel(s, address, bytes, color.c[0]);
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

static RasterBounds raster_scissor(const SoftwareRdp *s) {
    unsigned width = s->color.width;
    RasterBounds bounds = {(s->x0 + 3) / 4, (s->y0 + 3) / 4, (s->x1 + 3) / 4, (s->y1 + 3) / 4};
    if (bounds.x1 > width)
        bounds.x1 = width;
    return bounds;
}

static RasterBounds band_scissor(const SoftwareRdp *s, unsigned first, unsigned end) {
    RasterBounds clip = raster_scissor(s);
    clip.y0 = SDL_max(clip.y0, first);
    clip.y1 = SDL_min(clip.y1, end);
    return clip;
}

/* Conservative bounds for partitioning the native raster into row bands. */
static RasterBounds raster_region(const SoftwareRdp *s, float left, float top, float right, float bottom) {
    RasterBounds clip = raster_scissor(s);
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

        /* Workers share RDRAM and the write mask, but each owns whole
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
    RasterBounds scissor = band_scissor(s, first, end);
    unsigned x0 = bound(rect->left, scissor.x0, scissor.x1);
    unsigned x1 = bound(rect->right, scissor.x0, scissor.x1);
    unsigned y0 = bound(rect->top, scissor.y0, scissor.y1);
    unsigned y1 = bound(rect->bottom, scissor.y0, scissor.y1);
    if (rect->aligned_fill) {
        unsigned bytes = 1u << (s->color.size - 1);
        for (unsigned y = y0; y < y1; y++) {
            uint32_t row = s->color.address + y * s->color.width * bytes;
            fill_span(s, row + x0 * bytes, row + x1 * bytes);
        }
        return;
    }
    for (unsigned y = y0; y < y1; y++) {
        unsigned row = y * s->color.width;
        float dy = y - rect->top;
        for (unsigned x = x0; x < x1; x++) {
            float dx = x - rect->left;
            fragment(s, row + x, (Color){{0}}, rect->textured, rect->tile, rect->u + rect->du * (rect->flip ? dy : dx),
                     rect->v + rect->dv * (rect->flip ? dx : dy), false, 0, NULL);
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
        prepare_draw_tiles(s, rect.tile);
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

/* Conservative bounds; exact edge tests resolve coverage at the endpoints. */
static unsigned span_limit(double x, unsigned lo, unsigned hi) {
    return x <= lo ? lo : x >= hi ? hi : (unsigned)x;
}

#ifndef SOFTWARE_RDP_SSE2
static float perspective_coord(float texel, float reciprocal) {
    if (reciprocal <= 0.f)
        return 1023.96875f;
    float coord = texel / reciprocal * 16384.f;
    coord = coord < 1023.96875f ? coord : 1023.96875f;
    return coord > -1024.f ? coord : -1024.f;
}
#else
/* SSE2 holds two double-precision edge values or four float attributes.
 * Evaluate each edge at the absolute sample position to retain boundary
 * ownership and the original rounding before converting to float. */
typedef struct {
    __m128d lo, hi;
} SamplePairs;

static inline bool covered_at(double x, const TriangleEdge *a, const TriangleEdge *b, const TriangleEdge *c, double ay,
                              double by, double cy, bool e0, bool e1, bool e2) {
    double wa = ay - a->dy * (x - a->x), wb = by - b->dy * (x - b->x), wc = cy - c->dy * (x - c->x);
    return (wa > 0 || (wa == 0 && e0)) && (wb > 0 || (wb == 0 && e1)) && (wc > 0 || (wc == 0 && e2));
}

typedef struct {
    __m128d x, dy, row;
    __m128 flat_weight;
    bool flat;
} SampleEdge;

static inline SampleEdge sample_edge(TriangleEdge e, double row, double area) {
    return (SampleEdge){_mm_set1_pd(e.x), _mm_set1_pd(e.dy), _mm_set1_pd(row),
                        e.dy == 0 ? _mm_set1_ps((float)(row / area)) : _mm_setzero_ps(), e.dy == 0};
}

static inline __m128 sample_weights(const SampleEdge *e, const SamplePairs *sx, __m128d area) {
    if (e->flat)
        return e->flat_weight;
    __m128d lo = _mm_sub_pd(e->row, _mm_mul_pd(e->dy, _mm_sub_pd(sx->lo, e->x)));
    __m128d hi = _mm_sub_pd(e->row, _mm_mul_pd(e->dy, _mm_sub_pd(sx->hi, e->x)));
    return _mm_movelh_ps(_mm_cvtpd_ps(_mm_div_pd(lo, area)), _mm_cvtpd_ps(_mm_div_pd(hi, area)));
}

typedef struct {
    __m128 a, b, c;
} VertexTriple;

static inline VertexTriple broadcast_vertices(float a, float b, float c) {
    return (VertexTriple){_mm_set1_ps(a), _mm_set1_ps(b), _mm_set1_ps(c)};
}

static inline __m128 interpolate_samples(const VertexTriple *w, const VertexTriple *v) {
    __m128 ab = _mm_add_ps(_mm_mul_ps(w->a, v->a), _mm_mul_ps(w->b, v->b));
    return _mm_add_ps(ab, _mm_mul_ps(w->c, v->c));
}

static inline __m128i shade_bytes(__m128 value) {
    value = _mm_min_ps(_mm_max_ps(value, _mm_setzero_ps()), _mm_set1_ps(1.f));
    return _mm_cvttps_epi32(_mm_add_ps(_mm_mul_ps(value, _mm_set1_ps(255.f)), _mm_set1_ps(0.5f)));
}

static inline __m128 perspective_samples(__m128 uv, __m128 w, __m128 invalid) {
    __m128 coord = _mm_mul_ps(_mm_div_ps(uv, w), _mm_set1_ps(16384.f));
    __m128 maximum = _mm_set1_ps(1023.96875f);
    coord = _mm_max_ps(_mm_min_ps(coord, maximum), _mm_set1_ps(-1024.f));
    return _mm_or_ps(_mm_and_ps(invalid, maximum), _mm_andnot_ps(invalid, coord));
}
#endif

static void raster_triangle(SoftwareRdp *s, const RecompRdpTriangle *mesh, const RecompRdpVertex *vertices,
                            unsigned first, unsigned end) {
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
    RasterBounds scissor = band_scissor(s, first, end);
    unsigned x0 = bound(fminf(p[0], fminf(q[0], r[0])), scissor.x0, scissor.x1);
    unsigned x1 = bound(floorf(fmaxf(p[0], fmaxf(q[0], r[0]))) + 1, scissor.x0, scissor.x1);
    unsigned y0 = bound(fminf(p[1], fminf(q[1], r[1])), scissor.y0, scissor.y1);
    unsigned y1 = bound(floorf(fmaxf(p[1], fmaxf(q[1], r[1]))) + 1, scissor.y0, scissor.y1);
    bool e0 = top_left(q, r), e1 = top_left(r, p), e2 = top_left(p, q);
    const TriangleEdge ea = triangle_edge(q, r), eb = triangle_edge(r, p), ec = triangle_edge(p, q);
    unsigned cycle = cycle_type(s);
    bool textured = mesh->texture && texture_reads(s, cycle);
    /* Alpha-tested draws must keep their original depth access order. */
    bool early_depth = (s->low & 0x10) && !(s->low & 0x1001) && uses_depth(s, mesh->depth, cycle);
    unsigned bytes = 1u << (s->color.size - 1);
    /* With this winding, negative dy bounds X on the left and positive dy
     * bounds it on the right. RDP bands have a horizontal third edge. */
    TriangleEdge left = ea.dy < 0 ? ea : eb.dy < 0 ? eb : ec;
    TriangleEdge right = ea.dy > 0 ? ea : eb.dy > 0 ? eb : ec;
    double left_slope = left.dx / left.dy, right_slope = right.dx / right.dy;
#ifdef SOFTWARE_RDP_SSE2
    const __m128d area_pair = _mm_set1_pd(area);
    VertexTriple colors[4], tex_u, tex_v, reciprocal, vertex_z;
    for (unsigned k = 0; k < 4; k++)
        colors[k] = broadcast_vertices(a->color[k], b->color[k], c->color[k]);
    if (textured) {
        tex_u = broadcast_vertices(a->uv[0], b->uv[0], c->uv[0]);
        tex_v = broadcast_vertices(a->uv[1], b->uv[1], c->uv[1]);
        reciprocal = broadcast_vertices(a->reciprocal, b->reciprocal, c->reciprocal);
    }
    bool vertex_depth = uses_depth(s, mesh->depth, cycle) && !(s->low & 4);
    if (vertex_depth)
        vertex_z = broadcast_vertices(p[2], q[2], r[2]);
    /* Pretesting a group is safe only when earlier color writes cannot change
     * a later depth sample. Leave overlapping images to fragment in lane order. */
    if (early_depth && x0 < x1 && y0 < y1) {
        unsigned begin = y0 * s->color.width + x0;
        unsigned last = (y1 - 1) * s->color.width + (x1 - 1);
        early_depth = (s->color.address + (last + 1) * bytes - 1) / 4 < (s->depth_address + begin * 2) / 4 ||
                      (s->depth_address + (last + 1) * 2 - 1) / 4 < (s->color.address + begin * bytes) / 4;
    }
    const __m128d lo_offsets = _mm_setr_pd(0.5, 1.5);
    const __m128d hi_offsets = _mm_setr_pd(2.5, 3.5);
#endif
    for (unsigned y = y0; y < y1; y++) {
        unsigned row = y * s->color.width;
        double sy = (y + 0.5);
        double cy = ec.dx * (sy - ec.y);
        double ay = ea.dx * (sy - ea.y), by = eb.dx * (sy - eb.y);
        /* One sample of slack accommodates rounding of the intersections. */
        unsigned first_x = span_limit((left.x + (sy - left.y) * left_slope) - 1, x0, x1);
        unsigned end_x = span_limit((right.x + (sy - right.y) * right_slope) + 1, x0, x1);
#ifdef SOFTWARE_RDP_SSE2
        /* The intersection of three half-planes on this row is one interval.
         * Remove the slack using exact tests at its ends. A horizontal edge
         * can exclude the whole row, even for very wide spans. */
        if ((ea.dy == 0 && (ay < 0 || (ay == 0 && !e0))) || (eb.dy == 0 && (by < 0 || (by == 0 && !e1))) ||
            (ec.dy == 0 && (cy < 0 || (cy == 0 && !e2))))
            continue;
        while (first_x < end_x && !covered_at((first_x + 0.5), &ea, &eb, &ec, ay, by, cy, e0, e1, e2))
            first_x++;
        while (first_x < end_x && !covered_at((end_x - 0.5), &ea, &eb, &ec, ay, by, cy, e0, e1, e2))
            end_x--;
        SampleEdge edge_a = sample_edge(ea, ay, area), edge_b = sample_edge(eb, by, area),
                   edge_c = sample_edge(ec, cy, area);
        for (unsigned x = first_x; x < end_x; x += 4) {
            __m128d base = _mm_set1_pd(x);
            SamplePairs sx = {_mm_add_pd(base, lo_offsets), _mm_add_pd(base, hi_offsets)};
            unsigned count = end_x - x < 4 ? end_x - x : 4;
            unsigned mask = (1u << count) - 1u;
            VertexTriple weights = {sample_weights(&edge_a, &sx, area_pair), sample_weights(&edge_b, &sx, area_pair),
                                    sample_weights(&edge_c, &sx, area_pair)};
            float z[4];
            _mm_storeu_ps(z, vertex_depth ? interpolate_samples(&weights, &vertex_z) : _mm_setzero_ps());
            DepthSample depth[4];
            if (early_depth) {
                for (unsigned lane = 0; lane < count; lane++) {
                    unsigned index = row + x + lane;

                    if (s->color.address + (index + 1) * bytes > s->ram_size ||
                        !test_depth(s, index, z[lane], &depth[lane]))
                        mask &= ~(1u << lane);
                }
                if (!mask)
                    continue;
            }

            __m128i red = shade_bytes(interpolate_samples(&weights, &colors[0]));
            __m128i green = shade_bytes(interpolate_samples(&weights, &colors[1]));
            __m128i blue = shade_bytes(interpolate_samples(&weights, &colors[2]));
            __m128i alpha = shade_bytes(interpolate_samples(&weights, &colors[3]));
            __m128i rg = _mm_or_si128(red, _mm_slli_epi32(green, 8));
            __m128i ba = _mm_or_si128(_mm_slli_epi32(blue, 16), _mm_slli_epi32(alpha, 24));
            Color shade[4];
            _mm_storeu_si128((__m128i *)shade, _mm_or_si128(rg, ba));
            float u[4], v[4];
            __m128 us = _mm_setzero_ps(), vs = _mm_setzero_ps();
            if (textured) {
                us = interpolate_samples(&weights, &tex_u);
                vs = interpolate_samples(&weights, &tex_v);
                if (s->high & 0x80000) {
                    __m128 w = interpolate_samples(&weights, &reciprocal);
                    __m128 invalid = _mm_cmple_ps(w, _mm_setzero_ps());
                    w = _mm_or_ps(_mm_and_ps(invalid, _mm_set1_ps(1.f)), _mm_andnot_ps(invalid, w));
                    us = perspective_samples(us, w, invalid);
                    vs = perspective_samples(vs, w, invalid);
                }
            }
            _mm_storeu_ps(u, us);
            _mm_storeu_ps(v, vs);
            for (unsigned lane = 0; lane < count; lane++) {
                if (mask & (1u << lane)) {
                    unsigned index = row + x + lane;

                    fragment(s, index, shade[lane], textured, mesh->tile, u[lane], v[lane], mesh->depth, z[lane],
                             early_depth ? &depth[lane] : NULL);
                }
            }
        }
#else
        for (unsigned x = first_x; x < end_x; x++) {
            double sx = (x + 0.5);
            double wc = cy - ec.dy * (sx - ec.x);
            if (wc < 0 || (!wc && !e2))
                continue;
            double wa = ay - ea.dy * (sx - ea.x), wb = by - eb.dy * (sx - eb.x);
            if (wa < 0 || wb < 0 || (!wa && !e0) || (!wb && !e1))
                continue;
            float fa = (float)(wa / area), fb = (float)(wb / area);
            float fc = (float)(wc / area);
            unsigned index = row + x;

            float z = fa * p[2] + fb * q[2] + fc * r[2];
            DepthSample depth;
            if (early_depth &&
                (s->color.address + index * bytes + bytes > s->ram_size || !test_depth(s, index, z, &depth)))
                continue;
            Color shade;
            for (unsigned k = 0; k < 4; k++) {
                float value = fa * a->color[k] + fb * b->color[k] + fc * c->color[k];
                value = value > 0.f ? value : 0.f;
                shade.c[k] = (uint8_t)((value < 1.f ? value : 1.f) * 255 + 0.5f);
            }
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
            fragment(s, index, shade, textured, mesh->tile, u, v, mesh->depth, z, early_depth ? &depth : NULL);
        }
#endif
    }
}

typedef struct {
    SoftwareRdp *rdp;
    const RecompRdpTriangle *mesh;
} TriangleDraw;

static void triangle_rows(void *opaque, unsigned first, unsigned end) {
    const TriangleDraw *draw = opaque;
    const RecompRdpTriangle *mesh = draw->mesh;
    for (unsigned n = 0; n < mesh->count; n += 3)
        raster_triangle(draw->rdp, mesh, &mesh->vertices[n], first, end);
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
    if (mesh->texture)
        prepare_draw_tiles(s, mesh->tile);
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
            if ((s->high ^ a) & (3u << 14))
                s->prepared_tiles = 0;
            s->high = a & 0xffffff;
            s->low = b;
            s->shade_fog_blend = cycle_type(s) == 1 && (b & 0x4000) && uses_shade_fog_blend(b);
            break;
        case RDP_CMD_LOAD_TLUT:
        case RDP_CMD_LOAD_BLOCK:
        case RDP_CMD_LOAD_TILE:
            s->prepared_tiles = 0;
            software_rdp_load(s, t, a, b);
            if (op != RDP_CMD_LOAD_TILE)
                break;
            /* fall through: LoadTile latches sampling bounds */
        case RDP_CMD_SET_TILE_SIZE:
            s->prepared_tiles &= ~(1u << ((b >> 24) & 7));
            t->sl = (a >> 12) & 4095;
            t->tl = a & 4095;
            t->sh = (b >> 12) & 4095;
            t->th = b & 4095;
            break;
        case RDP_CMD_SET_TILE:
            s->prepared_tiles &= ~(1u << ((b >> 24) & 7));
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
            s->texel_lod_shade = uses_texel_lod_shade(s->combine);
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
