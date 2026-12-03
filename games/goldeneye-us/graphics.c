#include "graphics.h"
#include "rdp_triangle.h"
#include <math.h>
#include <string.h>

/* Signed 10.2 Y. Keep the game's packet validation before decoding the two
 * scanline bands, which can each cover a trapezoid. */
static int edge_y(uint32_t word) {
    return (int)(word & 0x3fff) - ((word & 0x2000) ? 0x4000 : 0);
}

static bool make_mesh(const uint32_t *words, size_t count, bool perspective, RecompRdpTriangleMesh *mesh) {
    int top = edge_y(words[1]), middle = edge_y(words[1] >> 16), bottom = edge_y(words[0]);
    RecompRdpTriangle triangle;
    if (top > middle || middle > bottom || !recomp_rdp_triangle_decode(words, count, &triangle))
        return false;

    RecompRdpTriangleMesh result = {
        .triangles = triangle.count / 3, .tile = triangle.tile, .levels = (words[0] >> 19) & 7};
    bool shaded = (words[0] & 0x04000000) != 0;
    for (unsigned i = 0; i < triangle.count; i++) {
        const RecompRdpVertex *v = &triangle.vertices[i];
        memcpy(&result.position[i * 4], v->position, sizeof(v->position));
        if (shaded)
            memcpy(&result.color[i * 4], v->color, sizeof(v->color));
        if (triangle.texture && perspective) {
            /* The shared decoder stores affine S/T divided by 16. RT64's raw
             * vertices carry perspective-divided coordinates and clip W. */
            float q = v->reciprocal;
            if (!isfinite(q) || q == 0)
                return false;
            float w = 65536000.0f / q;
            float s = (v->uv[0] * 16) / q * 1024;
            float t = (v->uv[1] * 16) / q * 1024;
            if (!isfinite(w) || !isfinite(s) || !isfinite(t))
                return false;
            result.position[i * 4 + 3] = w;
            result.texcoord[i * 2] = s;
            result.texcoord[i * 2 + 1] = t;
        } else {
            memcpy(&result.texcoord[i * 2], v->uv, sizeof(v->uv));
        }
    }
    *mesh = result;
    return true;
}

size_t goldeneye_rdp_half(const uint8_t *ram, size_t ram_size, uint32_t physical, bool perspective,
                          RecompRdpTriangleMesh *mesh) {
    if (physical > ram_size || ram_size - physical < 8)
        recomp_fail("GoldenEye RDP half command outside RAM", physical);
    size_t count = recomp_rdp_triangle_words(recomp_ram_load32(ram, physical + 4));
    if (!count)
        return 0;
    if (count > (ram_size - physical) / 8)
        recomp_fail("GoldenEye RDP triangle packet outside RAM", physical);

    /* GoldenEye interleaves half commands and continuations. Their payloads
     * are coefficient data even when the high byte resembles another opcode. */
    uint32_t words[RECOMP_RDP_TRIANGLE_WORDS];
    for (size_t i = 0; i < count; i++) {
        uint32_t address = physical + (uint32_t)i * 8;
        unsigned op = recomp_ram_load32(ram, address) >> 24;
        unsigned expected = (i & 1) ? 0xb2 : 0xb4;
        if (op != expected && !(i == count - 1 && op == 0xb3)) {
            recomp_warn("GoldenEye malformed RDP triangle half commands", physical);
            return count;
        }
        words[i] = recomp_ram_load32(ram, address + 4);
    }
    if (!make_mesh(words, count, perspective, mesh))
        recomp_warn("GoldenEye invalid RDP triangle edges or coefficients", physical);
    return count;
}
