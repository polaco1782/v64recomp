/* Draw a real RDP edge packet over contrasting color without a ROM. */
#include "internal.h"
#include <stdio.h>
#include <stdlib.h>

static bool pixel(RecompRDPGles2 *s, unsigned x, unsigned y, uint32_t expected) {
    uint8_t p[4] = {0};
    s->gl.ReadPixels((GLint)x, (GLint)(s->surface->height - y - 1), 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, p);
    uint32_t rgb = ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | p[2];
    if (s->gl.GetError() == GL_NO_ERROR && rgb == expected)
        return true;
    fprintf(stderr, "Scale %u pixel (%u,%u): expected #%06x, got #%06x\n", s->render_scale, x, y, expected, rgb);
    return false;
}

static void draw(RecompRDPGles2 *s, Runtime *rt, bool occluder) {
    const uint32_t clear[] = {
        0xff10013f, 0x000400,   /* 320 px RGBA5551 color image. */
        0xfe000000, 0x040000,   /* Z image. */
        0xef300000, 0,          /* Fill cycle. */
        0xf7000000, 0x003f003f, /* Opaque blue. */
        0xf64fc3bc, 0,          0xff10013f, 0x040000,   0xf64fc3bc,
        0,          0xff10013f, 0x000400,   0xed058040, 0x004a8380, /* Scissor (22,16)-(298,224). */
        0xfc000000, 0x000000c3,                                     /* Solid primitive color. */
    };
    recomp_rdp_gles2_draw_rdp(s, rt->rdram, rt->rdram_size, clear, sizeof(clear) / sizeof(*clear));
    if (occluder) {
        const uint32_t cover[] = {
            0xef000000, 0x00552034, /* Primitive Z, compare, update. */
            0xee000000, 0x20000000, /* Z = 0.25, in front of the triangle. */
            0xfa000000, 0x00ff00ff, /* Green. */
            0xf6238084, 0x0022c078  /* Fill (139,30)-(142,33). */
        };
        recomp_rdp_gles2_draw_rdp(s, rt->rdram, rt->rdram_size, cover, sizeof(cover) / sizeof(*cover));
    }
    const uint32_t triangle[4 + 44 + 2] = {
        0xef080000,
        0x00552038, /* Perspective opaque AA with Z compare/update. */
        0xfa000000,
        0xff0000ff, /* Red. */
        /* Duke 64 rooftop edge coefficients, with synthetic varyings and Z. */
        0xcf00010b,
        0x00d8007a,
        0x001cc000,
        0xfffdb9bc,
        0x0093c380,
        0xfffbf904,
        0x00943d48,
        0xfffb0574,
        [4 + 40] = 0x40000000, /* Z = 0.5. */
        [4 + 44] = 0xe9000000,
    };
    recomp_rdp_gles2_draw_rdp(s, rt->rdram, rt->rdram_size, triangle, sizeof(triangle) / sizeof(*triangle));
}

int main(void) {
    Runtime rt = {.rdram_size = 8u << 20};
    rt.rdram = calloc(1, rt.rdram_size);
    RecompRdpCreateInfo info = {.size = sizeof(info), .runtime = &rt, .title = "RDP edge coverage"};
    RecompRDPGles2 *s = rt.rdram ? recomp_rdp_gles2_create(&info) : NULL;
    if (!s) {
        free(rt.rdram);
        return 1;
    }
    unsigned k = s->render_scale;
    draw(s, &rt, false);
    bool ok = recomp_rdp_gles2_full_sync(s);
    if (k == 1) {
        /* A subpixel sample hits the edge at (140,31); the GL center and
         * the previous dilation both missed it. (26,54) has no samples. */
        ok &= pixel(s, 140, 31, 0xff0000);
        ok &= pixel(s, 26, 54, 0x0000ff);
    }
    ok &= pixel(s, 49 * k, 50 * k, 0xff0000);
    ok &= pixel(s, 150 * k, 32 * k, 0x0000ff);
    draw(s, &rt, true);
    ok &= pixel(s, 140 * k, 31 * k, 0x00ff00);

    /* The color-map path changes framebuffers/programs around the same batch. */
    s->view_mode = VIEW_COLOR_MAP;
    draw(s, &rt, false);
    ok &= pixel(s, 49 * k, 50 * k, 0xff0000);
    if (k == 1)
        ok &= pixel(s, 140, 31, 0xff0000);

    recomp_rdp_gles2_destroy(s);
    free(rt.rdram);
    return ok ? 0 : 1;
}
