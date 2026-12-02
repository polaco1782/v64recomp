#include "rdp.h"
#include "rdp_triangle.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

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

/* inputs: combined, texel 0, texel 1, primitive, shade, environment, one. */
static Color combine_pixel(const SoftwareRdp *s, Color shade, Color tex0, Color tex1) {
    Color inputs[7] = {{{0}}, tex0, tex1, s->prim, shade, s->env, {{255, 255, 255, 255}}};
    for (unsigned i = cycle_type(s) == 1 ? 0 : 1; i < 2; i++) {
        const CombineCycle *mux = &s->combine[i];
        Color result;
        for (unsigned k = 0; k < 3; k++) {
            int a = mux->a < 7 ? inputs[mux->a].c[k] : 0;
            int b = mux->b < 6 ? inputs[mux->b].c[k] : 0;
            int factor = color_factor(inputs, mux->mul, k, s->prim_lod);
            int d = mux->add < 7 ? inputs[mux->add].c[k] : 0;
            result.c[k] = clamp8(((a - b) * factor + d * 255 + 127) / 255);
        }
        int a = mux->alpha_a < 7 ? inputs[mux->alpha_a].c[3] : 0;
        int b = mux->alpha_b < 7 ? inputs[mux->alpha_b].c[3] : 0;
        unsigned m = mux->alpha_mul;
        int factor = m > 0 && m < 6 ? inputs[m].c[3] : m == 6 ? s->prim_lod : 0;
        int d = mux->alpha_add < 7 ? inputs[mux->alpha_add].c[3] : 0;
        result.c[3] = clamp8(((a - b) * factor + d * 255 + 127) / 255);
        inputs[0] = result;
        inputs[1] = tex1;
        inputs[2] = tex0;
    }
    return inputs[0];
}

static uint16_t encode_depth(float depth) {
    unsigned z = (unsigned)(fmaxf(0, fminf(1, depth)) * 262143.0f);
    unsigned exponent = 0;
    while (exponent < 7 && (z & (0x20000u >> exponent)))
        exponent++;
    unsigned shift = exponent < 6 ? 6 - exponent : 0;
    return (uint16_t)((exponent << 13) | (((z >> shift) & 2047) << 2));
}

static Color read_color(const SoftwareRdp *s, uint32_t address) {
    if (s->color.size == 3)
        return rgba32(recomp_ram_load32(s->ram, address));
    if (s->color.size == 2)
        return rgba16(recomp_ram_load16(s->ram, address), false);
    unsigned value = recomp_ram_load8(s->ram, address);
    return (Color){{value, value, value, 255}};
}

static Color blend_pixel(const SoftwareRdp *s, Color pixel, Color memory, unsigned shade_alpha, unsigned cycle) {
    unsigned mode = s->low << (cycle * 2);
    Color colors[] = {pixel, memory, s->blend, s->fog};
    unsigned alphas[] = {pixel.c[3], s->fog.c[3], shade_alpha, 0};
    unsigned a = alphas[(mode >> 26) & 3];
    unsigned weights[] = {255 - a, memory.c[3], 255, 0};
    unsigned b = weights[(mode >> 18) & 3];
    Color p = colors[(mode >> 30) & 3], m = colors[(mode >> 22) & 3];
    if (a + b)
        for (unsigned k = 0; k < 3; k++)
            pixel.c[k] = (uint8_t)((p.c[k] * a + m.c[k] * b) / (a + b));
    return pixel;
}

static void begin_primitive(SoftwareRdp *s, bool textured, unsigned tile, Color shade) {
    uint16_t rgb;
    if (textured) {
        if (s->texture_hq2x && cycle_type(s) < 2) {
            software_rdp_prepare_tile(s, tile);
            if (cycle_type(s) == 1)
                software_rdp_prepare_tile(s, (tile + 1) & 7);
        }
        /* Follow the image loaded into the draw tile, even if SetTextureImage
         * has since selected another DMA source. Camera and draw order are irrelevant. */
        const Tile *t = &s->tiles[tile];
        uint32_t key = s->tmem_image[t->tmem] ^ ((uint32_t)t->fmt << 26);
        if ((s->high & 0x8000) && !t->siz)
            key ^= (uint32_t)t->palette << 28;
        key ^= key >> 16;
        key *= UINT32_C(0x85ebca6b);
        key ^= key >> 13;
        rgb = (uint16_t)(key | 0x4211);
    } else {
        Color white = {{255, 255, 255, 255}};
        Color c = cycle_type(s) != 3   ? combine_pixel(s, shade, white, white)
                  : s->color.size == 2 ? rgba16(s->fill, false)
                                       : rgba32(s->fill);
        /* Lift dark materials off the black wireframe background. */
        rgb = (uint16_t)(((8 + c.c[0] * 23 / 255) << 11) | ((8 + c.c[1] * 23 / 255) << 6) |
                         ((8 + c.c[2] * 23 / 255) << 1) | 1);
    }
    if (++s->primitive == 0)
        s->primitive = 1;
    s->owner = ((uint32_t)rgb << 16) | s->primitive;
}

static void record_owner(SoftwareRdp *s, uint32_t address, unsigned bytes) {
    s->owners[address / 2] = s->owner;
    if (bytes == 4)
        s->owners[address / 2 + 1] = s->owner;
}

/* Color and depth stores are naturally aligned and never straddle a 64-byte group. */
static void mark_write(SoftwareRdp *s, uint32_t address, unsigned bytes) {
    if (s->written)
        s->written[address / 64] |= ((UINT64_C(1) << bytes) - 1) << (address & 63);
}

static void fragment(SoftwareRdp *s, unsigned x, unsigned y, Color shade, bool textured, unsigned tile, float u,
                     float v, bool depth, float z) {
    unsigned index = y * s->color.width + x;
    unsigned bytes = 1u << (s->color.size - 1);
    uint32_t address = s->color.address + index * bytes;
    if (address + bytes > s->ram_size)
        return;
    unsigned cycle = cycle_type(s);
    if (cycle == 3) {
        mark_write(s, address, bytes);
        record_owner(s, address, bytes);
        if (bytes == 4)
            recomp_ram_store32(s->ram, address, s->fill);
        else if (bytes == 2)
            recomp_ram_store16(s->ram, address, (uint16_t)(s->fill >> ((address & 2) ? 0 : 16)));
        else
            recomp_ram_store8(s->ram, address, (uint8_t)(s->fill >> ((3 - (address & 3)) * 8)));
        return;
    }
    Color tex0 = {{0}}, tex1 = {{0}};
    if (textured) {
        tex0 = software_rdp_sample(s, &s->tiles[tile], u, v);
        if (cycle == 1)
            tex1 = software_rdp_sample(s, &s->tiles[(tile + 1) & 7], u, v);
        else
            tex1 = tex0;
    }
    Color color = cycle == 2 ? tex0 : combine_pixel(s, shade, tex0, tex1);
    if (((s->low & 1) && (cycle == 2 ? color.c[3] == 0 : color.c[3] < s->blend.c[3])) ||
        (cycle < 2 && (s->low & 0x1000) && !color.c[3]))
        return;
    if (cycle < 2 && (s->low & 0x30) && s->depth_set && (depth || (s->low & 4))) {
        unsigned za = s->depth_address + index * 2;
        if (za + 2 > s->ram_size)
            return;
        uint16_t encoded = encode_depth(s->low & 4 ? s->primitive_z : z);
        if ((s->low & 0x10) && encoded > (recomp_ram_load16(s->ram, za) & 0xfffc))
            return;
        if (s->low & 0x20) {
            mark_write(s, za, 2);
            recomp_ram_store16(s->ram, za, encoded);
        }
    }
    mark_write(s, address, bytes);
    if (color.c[3] || !(s->low & 0x4000) || cycle >= 2)
        record_owner(s, address, bytes);
    if (cycle < 2 && (s->low & 0x4000)) {
        Color memory = read_color(s, address);
        if (cycle == 1)
            color = blend_pixel(s, color, memory, shade.c[3], 0);
        color = blend_pixel(s, color, memory, shade.c[3], cycle == 1);
    }
    if (bytes == 4) {
        uint32_t bits = ((uint32_t)color.c[0] << 24) | (color.c[1] << 16) | (color.c[2] << 8) | color.c[3];
        recomp_ram_store32(s->ram, address, bits);
    } else if (bytes == 2) {
        unsigned bits = ((color.c[0] >> 3) << 11) | ((color.c[1] >> 3) << 6) | ((color.c[2] >> 3) << 1) | 1;
        recomp_ram_store16(s->ram, address, (uint16_t)bits);
    } else
        recomp_ram_store8(s->ram, address, color.c[0]);
}

/* Clip floating-point edges before conversion, including triangles well outside the target. */
static int bound(float edge, unsigned lo, unsigned hi) {
    return (int)fminf((float)hi, fmaxf((float)lo, ceilf(edge - 0.5f)));
}

static bool drawable(const SoftwareRdp *s) {
    return s->color.width && s->color.size && s->x1 > s->x0 && s->y1 > s->y0;
}

static void rectangle(SoftwareRdp *s, const uint32_t *w, bool textured, bool flip) {
    if (!drawable(s))
        return;
    float left = ((w[1] >> 12) & 4095) * 0.25f, top = (w[1] & 4095) * 0.25f;
    float right = ((w[0] >> 12) & 4095) * 0.25f, bottom = (w[0] & 4095) * 0.25f;
    if (cycle_type(s) >= 2) {
        right = floorf(right) + 1;
        bottom = floorf(bottom) + 1;
    }
    unsigned width = s->x1 < s->color.width ? s->x1 : s->color.width;
    int x0 = bound(left, s->x0, width), x1 = bound(right, s->x0, width);
    int y0 = bound(top, s->y0, s->y1), y1 = bound(bottom, s->y0, s->y1);
    if (!textured && cycle_type(s) == 3 && x0 == (int)s->x0 && x1 == (int)width && y0 == (int)s->y0 && y1 == (int)s->y1)
        s->owner = 0;
    else
        begin_primitive(s, textured, (w[1] >> 24) & 7, (Color){{0}});
    float u = 0, v = 0, du = 0, dv = 0;
    if (textured) {
        u = (int16_t)(w[2] >> 16) / 32.f;
        v = (int16_t)w[2] / 32.f;
        du = (int16_t)(w[3] >> 16) / (cycle_type(s) == 2 ? 4096.f : 1024.f);
        dv = (int16_t)w[3] / 1024.f;
    }
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++) {
            float dx = x - left, dy = y - top;
            fragment(s, x, y, (Color){{0}}, textured, (w[1] >> 24) & 7, u + du * (flip ? dy : dx),
                     v + dv * (flip ? dx : dy), false, 0);
        }
}

static double edge(const float a[4], const float b[4], double x, double y) {
    return ((double)b[0] - a[0]) * (y - a[1]) - ((double)b[1] - a[1]) * (x - a[0]);
}

/* Edges shared by the two halves of a band belong to exactly one half. */
static bool top_left(const float a[4], const float b[4]) {
    return a[1] > b[1] || (a[1] == b[1] && a[0] < b[0]);
}

static void raster_triangle(SoftwareRdp *s, const RecompRdpTriangle *mesh, const RecompRdpVertex *vertices) {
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
    unsigned width = s->color.width < s->x1 ? s->color.width : s->x1;
    int x0 = bound(fminf(p[0], fminf(q[0], r[0])), s->x0, width);
    int x1 = bound(floorf(fmaxf(p[0], fmaxf(q[0], r[0]))) + 1, s->x0, width);
    int y0 = bound(fminf(p[1], fminf(q[1], r[1])), s->y0, s->y1);
    int y1 = bound(floorf(fmaxf(p[1], fmaxf(q[1], r[1]))) + 1, s->y0, s->y1);
    bool e0 = top_left(q, r), e1 = top_left(r, p), e2 = top_left(p, q);
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++) {
            double wa = edge(q, r, x + 0.5, y + 0.5), wb = edge(r, p, x + 0.5, y + 0.5),
                   wc = edge(p, q, x + 0.5, y + 0.5);
            if (wa < 0 || wb < 0 || wc < 0 || (!wa && !e0) || (!wb && !e1) || (!wc && !e2))
                continue;
            float fa = (float)(wa / area), fb = (float)(wb / area), fc = (float)(wc / area);
            Color shade;
            for (unsigned k = 0; k < 4; k++) {
                float value = fa * a->color[k] + fb * b->color[k] + fc * c->color[k];
                shade.c[k] = (uint8_t)(fminf(1, fmaxf(0, value)) * 255 + 0.5f);
            }
            float u = fa * a->uv[0] + fb * b->uv[0] + fc * c->uv[0];
            float v = fa * a->uv[1] + fb * b->uv[1] + fc * c->uv[1];
            if (mesh->texture && (s->high & 0x80000)) {
                float w = fa * a->reciprocal + fb * b->reciprocal + fc * c->reciprocal;
                u = w > 0 ? fmaxf(-1024, fminf(1023.96875f, u / w * 16384)) : 1023.96875f;
                v = w > 0 ? fmaxf(-1024, fminf(1023.96875f, v / w * 16384)) : 1023.96875f;
            }
            fragment(s, x, y, shade, mesh->texture, mesh->tile, u, v, mesh->depth, fa * p[2] + fb * q[2] + fc * r[2]);
        }
}

static void command(SoftwareRdp *s, unsigned op, const uint32_t *words) {
    uint32_t a = words[0], b = words[1];
    Tile *t = &s->tiles[(b >> 24) & 7];
    switch (op) {
        case 0x24:
        case 0x25:
        case 0x36:
            rectangle(s, words, op != 0x36, op == 0x25);
            break;
        case 0x29:
            s->sync = true;
            break;
        case 0x2d:
            s->x0 = (((a >> 12) & 4095) + 3) / 4;
            s->y0 = ((a & 4095) + 3) / 4;
            s->x1 = (((b >> 12) & 4095) + 3) / 4;
            s->y1 = ((b & 4095) + 3) / 4;
            break;
        case 0x2e:
            s->primitive_z = ((b >> 16) & 32767) / 32768.f;
            break;
        case 0x2f:
            if ((s->high ^ a) & 0xc000) /* TLUT enable and palette format affect decoded colors. */
                s->prepared_tiles = 0;
            s->high = a & 0xffffff;
            s->low = b;
            break;
        case 0x30:
        case 0x33:
        case 0x34:
            software_rdp_load(s, t, a, b);
            if (op != 0x34)
                break;
            /* fall through: LoadTile latches sampling bounds */
        case 0x32:
            s->prepared_tiles &= ~(1u << ((b >> 24) & 7));
            t->sl = (a >> 12) & 4095;
            t->tl = a & 4095;
            t->sh = (b >> 12) & 4095;
            t->th = b & 4095;
            break;
        case 0x35:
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
        case 0x37:
            s->fill = b;
            break;
        case 0x38:
            s->fog = rgba32(b);
            break;
        case 0x39:
            s->blend = rgba32(b);
            break;
        case 0x3a:
            s->prim = rgba32(b);
            s->prim_lod = a & 255;
            break;
        case 0x3b:
            s->env = rgba32(b);
            break;
        case 0x3c:
            s->combine[0] = (CombineCycle){(a >> 20) & 15, b >> 28,       (a >> 15) & 31, (b >> 15) & 7,
                                           (a >> 12) & 7,  (b >> 12) & 7, (a >> 9) & 7,   (b >> 9) & 7};
            s->combine[1] = (CombineCycle){(a >> 5) & 15, (b >> 24) & 15, a & 31,        (b >> 6) & 7,
                                           (b >> 21) & 7, (b >> 3) & 7,   (b >> 18) & 7, b & 7};
            break;
        case 0x3d:
        case 0x3f: {
            RdpImage image = {b & 0x03ffffff, (a & 4095) + 1, (a >> 19) & 3, (a >> 21) & 7};
            if (op == 0x3d)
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
        case 0x3e:
            s->depth_address = b & 0x03fffffe;
            s->depth_set = true;
            break;
    }
}

void software_rdp_draw(SoftwareRdp *s, const uint32_t *words, size_t count) {
    s->sync = false;
    for (size_t i = 0; i < count;) {
        uint32_t first = words[i] | 0xc0000000u;
        unsigned op = (first >> 24) & 63;
        size_t triangle_words = recomp_rdp_triangle_words(first);
        size_t length = triangle_words ? triangle_words : op == 0x24 || op == 0x25 ? 4 : 2;
        if (length > count - i) {
            fprintf(stderr, "Software RDP: truncated opcode %02x at word %zu\n", op, i);
            break;
        }
        if (triangle_words) {
            if (drawable(s)) {
                uint32_t packet[RECOMP_RDP_TRIANGLE_WORDS];
                memcpy(packet, words + i, length * sizeof(*words));
                packet[0] = first;
                RecompRdpTriangle mesh;
                if (recomp_rdp_triangle_decode(packet, length, &mesh) && mesh.count) {
                    Color shade;
                    for (unsigned k = 0; k < 4; k++)
                        shade.c[k] = (uint8_t)(fmaxf(0, fminf(1, mesh.vertices[0].color[k])) * 255);
                    begin_primitive(s, mesh.texture, mesh.tile, shade);
                    for (unsigned n = 0; n < mesh.count; n += 3)
                        raster_triangle(s, &mesh, &mesh.vertices[n]);
                }
            }
        } else
            command(s, op, words + i);
        i += length;
    }
}
