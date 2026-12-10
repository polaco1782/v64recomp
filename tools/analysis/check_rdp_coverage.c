#include "frame_interpolation.h"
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

/* Exercise raw triangle matching and the separate RSP presentation stream.
 * The second triangle in that stream is visible only at the midpoint. */
static bool midpoint_output(RecompRDPGles2 *s, Runtime *rt) {
    uint32_t native[] = {
        0xff10013f,
        0x400,
        0xed000000,
        0x005003c0,
        0xef300000,
        0,
        0xf7000000,
        0x003f003f,
        0xf64fc3bc,
        0,
        0xef000000,
        0,
        0xfc000000,
        0x000000c3,
        0xfa000000,
        0xff0000ff,
        /* Red right triangle: (80,40), (112,40), (80,72). */
        0xc8000120,
        0x00a000a0,
        112u << 16,
        0xffff0000,
        80u << 16,
        0,
        80u << 16,
        0,
        0xe9000000,
        0,
    };

    enum { words = sizeof(native) / sizeof(*native), tri = words - 10, bytes = 320 * 240 * 2 };

    uint32_t mid[words + 8];
    memcpy(mid, native, sizeof(native));
    memcpy(mid + tri + 8, native + tri, 10 * sizeof(*native));
    for (unsigned j = 2; j <= 6; j += 2) {
        mid[tri + j] -= 16u << 16;
        mid[tri + 8 + j] += 100u << 16;
    }
    if (!s->interpolation)
        recomp_gles2_init_interpolation(s);
    s->matrix_task = true;
    recomp_rdp_gles2_draw_rdp(s, rt->rdram, rt->rdram_size, native, words);
    uint8_t *reference = malloc(bytes);
    if (!reference)
        return false;
    memcpy(reference, rt->rdram + 0x400, bytes);
    Surface *f = s->surface;
    recomp_gles2_interpolated_display(s, f);
    recomp_gles2_interpolated_display(s, f);
    if (!recomp_midpoint_draw_state(native, words, mid, words + 8))
        return false;
    if (!recomp_midpoint_same_state(native, words - 2, mid, words + 6))
        return false;
    /* Quake sends geometry before the last task closes the frame. */
    s->matrix_words = mid;
    s->matrix_count = words + 6;
    s->matrix_task = true;
    recomp_rdp_gles2_draw_rdp(s, rt->rdram, rt->rdram_size, native, words - 2);
    s->matrix_words = native + words - 2;
    s->matrix_count = 2;
    s->matrix_task = true;
    recomp_rdp_gles2_draw_rdp(s, rt->rdram, rt->rdram_size, native + words - 2, 2);
    unsigned k = s->render_scale;
    bool ok = !memcmp(reference, rt->rdram + 0x400, bytes) && pixel(s, 186 * k, 44 * k, 0x0000ff);
    Surface *shown = recomp_gles2_interpolated_display(s, f);
    ok &= shown != f;
    s->gl.BindFramebuffer(GL_FRAMEBUFFER, shown->framebuffer);
    ok &= pixel(s, 68 * k, 44 * k, 0xff0000) && pixel(s, 186 * k, 44 * k, 0xff0000);
    ok &= recomp_gles2_interpolated_display(s, f) == f;
    s->gl.BindFramebuffer(GL_FRAMEBUFFER, f->framebuffer);
    mid[tri - 1] = 0x00ff00ff; /* Different material state disqualifies the pair. */
    s->matrix_task = true;
    ok &= !recomp_midpoint_draw_state(native, words, mid, words + 8);
    s->matrix_words = NULL;
    s->matrix_count = words + 8;
    recomp_rdp_gles2_draw_rdp(s, rt->rdram, rt->rdram_size, native, words);
    ok &= !f->has_midpoint && !memcmp(reference, rt->rdram + 0x400, bytes);
    free(reference);

    /* With only the native RDP stream available, move the triangle eight
     * pixels. The midpoint's left edge should be at 84 and the native at 88. */
    recomp_rdp_gles2_draw_rdp(s, rt->rdram, rt->rdram_size, native, words);
    recomp_gles2_interpolated_display(s, f);
    recomp_gles2_interpolated_display(s, f);
    for (unsigned j = 2; j <= 6; j += 2)
        native[tri + j] += 8u << 16;
    recomp_rdp_gles2_draw_rdp(s, rt->rdram, rt->rdram_size, native, words);
    ok &= pixel(s, 86 * k, 44 * k, 0x0000ff);
    shown = recomp_gles2_interpolated_display(s, f);
    ok &= shown != f;
    s->gl.BindFramebuffer(GL_FRAMEBUFFER, shown->framebuffer);
    ok &= pixel(s, 82 * k, 44 * k, 0x0000ff) && pixel(s, 86 * k, 44 * k, 0xff0000);
    s->gl.BindFramebuffer(GL_FRAMEBUFFER, f->framebuffer);
    return ok;
}

typedef struct PoseCheck {
    Runtime *rt;
    unsigned calls;
    bool valid;
} PoseCheck;

static const uint32_t *check_pose(void *context, uint8_t *ram, size_t *count) {
    PoseCheck *check = context;
    check->calls++;
    /* Model X goes from -6.5 to 2.0. Vertex X moves from 100 to 112. */
    check->valid = ram != check->rt->rdram && recomp_ram_load16(ram, 0x10118) == 0xfffd &&
                   recomp_ram_load16(ram, 0x10138) == 0xc000 && recomp_ram_load16(ram, 0x10200) == 106;
    *count = 0;
    return NULL;
}

static bool matrix_inputs(Runtime *rt, const char *name, uint32_t load_vertices) {
    const uint32_t task[16] = {[12] = 0x10000};
    /* The camera operand and the display list have independent buffers. A
     * pushed object in the first list disappears from the second one. */
    const uint32_t dl[] = {0x01020040, 0x10300, load_vertices, 0x10200, 0x01040040, 0x10400,
                           0xbd000000, 0,       0xb8000000,    0};
    const RecompGraphicsMicrocode code = {.name = name};
    Fast3DHistory *history = NULL;
    bool compatible, complete = false;
    for (unsigned j = 0; j < sizeof(dl) / sizeof(*dl); j++)
        recomp_ram_store32(rt->rdram, task[12] + 4 * j, dl[j]);
    memset(rt->rdram + 0x10100, 0, 64);
    for (unsigned j = 0; j < 4; j++)
        recomp_ram_store16(rt->rdram, 0x10100 + 10 * j, 1);
    recomp_ram_store16(rt->rdram, 0x10118, 0xfff9);
    recomp_ram_store16(rt->rdram, 0x10138, 0x8000);
    memcpy(rt->rdram + 0x10300, rt->rdram + 0x10100, 64);
    for (unsigned j = 0; j < 3; j++)
        recomp_ram_store16(rt->rdram, 0x10200 + 16 * j, 100 + j);
    PoseCheck check = {.rt = rt};
    recomp_prepare_midpoint(&history, rt, complete, &code, task, check_pose, &check, 0, &compatible);
    const RecompGraphicsMicrocode lines = {.name = "L3DEX 1.00"};
    recomp_prepare_midpoint(&history, rt, complete, &lines, task, check_pose, &check, 1, &compatible);
    recomp_ram_store32(rt->rdram, task[12] + 4, 0x10100);
    recomp_ram_store32(rt->rdram, task[12] + 16, 0xb8000000);
    recomp_ram_store32(rt->rdram, task[12] + 20, 0);
    recomp_ram_store16(rt->rdram, 0x10118, 2);
    recomp_ram_store16(rt->rdram, 0x10138, 0);
    for (unsigned j = 0; j < 3; j++)
        recomp_ram_store16(rt->rdram, 0x10200 + 16 * j, 112 + j);
    complete = true;
    recomp_prepare_midpoint(&history, rt, complete, &code, task, check_pose, &check, 0, &compatible);
    bool native = recomp_ram_load16(rt->rdram, 0x10118) == 2 && recomp_ram_load16(rt->rdram, 0x10200) == 112;
    recomp_prepare_midpoint(&history, rt, complete, &lines, task, check_pose, &check, 0, &compatible);
    recomp_ram_store16(rt->rdram, 0x10118, 4);
    recomp_prepare_midpoint(&history, rt, complete, &code, task, check_pose, &check, 0, &compatible);
    recomp_ram_store16(rt->rdram, 0x10118, 12000); /* Camera cut. */
    recomp_prepare_midpoint(&history, rt, complete, &code, task, check_pose, &check, 0, &compatible);
    recomp_ram_store32(rt->rdram, task[12], 0xbe000000); /* Conditional list return. */
    RecompRdpMidpoint frame =
        recomp_prepare_midpoint(&history, rt, complete, &code, task, check_pose, &check, 0, &compatible);
    recomp_destroy_midpoint_history(history);
    return native && check.valid && check.calls == 1 && !frame.matrix_task;
}

static bool rejection_vertex_limits(Runtime *rt) {
    const RecompGraphicsMicrocode code = {.name = "F3DLP.Rej 1.21"};
    const uint32_t task[16] = {[12] = 0x10000};
    Fast3DHistory *history = NULL;
    const uint32_t dl[] = {0x01020040, 0x10100, 0, 0x11000, 0xb8000000, 0};
    for (unsigned j = 0; j < sizeof(dl) / sizeof(*dl); j++)
        recomp_ram_store32(rt->rdram, task[12] + 4 * j, dl[j]);
    recomp_ram_store32(rt->rdram, task[12] + 8, 0x046081ff); /* 32 vertices at slot 48. */
    bool compatible;
    bool ok = recomp_prepare_midpoint(&history, rt, false, &code, task, NULL, NULL, 0, &compatible).matrix_task;
    recomp_ram_store32(rt->rdram, task[12] + 8, 0x046281ff); /* Would write slot 80. */
    ok &= !recomp_prepare_midpoint(&history, rt, false, &code, task, NULL, NULL, 0, &compatible).matrix_task;
    recomp_ram_store32(rt->rdram, task[12] + 8, 0x0400860f); /* 33 vertices in one load. */
    ok &= !recomp_prepare_midpoint(&history, rt, false, &code, task, NULL, NULL, 0, &compatible).matrix_task;
    recomp_destroy_midpoint_history(history);
    return ok;
}

static const uint32_t *check_attached_model(void *context, uint8_t *ram, size_t *count) {
    bool *aligned = context;
    *aligned = (int16_t)recomp_ram_load16(ram, 0x15018) == -4 && recomp_ram_load16(ram, 0x15058) == 4;
    static const uint32_t sync[] = {0xe9000000, 0};
    *count = 2;
    return sync;
}

/* The camera and weapon move eight units together. The object pass changes
 * ordinal, and the list and matrix arenas rotate by different strides. */
static bool split_model_motion(Runtime *rt) {
    const RecompGraphicsMicrocode code = {.name = "F3DEX.NoN 1.21"};
    Fast3DHistory *history = NULL;
    bool compatible, aligned = false;
    for (unsigned frame = 0; frame < 2; frame++) {
        uint32_t list = 0x11000 + frame * 0x2000, matrix = 0x14000 + frame * 0x1000;
        uint32_t task[16] = {[12] = list};
        unsigned previous = frame ? 2 : 0;
        uint32_t dl[] = {0x01020040, matrix,  0x01040040, matrix + 64, 0x01000040, matrix + 128,
                         0xfd500000, 0x18000, 0x04000c2f, 0x19000,     0xb8000000, 0};
        memset(rt->rdram + matrix, 0, 192);
        recomp_ram_store16(rt->rdram, matrix + 24, (uint16_t)(-8 * (int)frame));
        recomp_ram_store16(rt->rdram, matrix + 88, (uint16_t)(8 * frame));
        for (unsigned i = 0; i < sizeof(dl) / sizeof(*dl); i++)
            recomp_ram_store32(rt->rdram, list + 4 * i, dl[i]);
        recomp_ram_store32(rt->rdram, list + 8, 0xb8000000);
        for (unsigned pass = 0; pass <= frame; pass++)
            recomp_prepare_midpoint(&history, rt, previous, &code, task, check_attached_model, &aligned, pass,
                                    &compatible);
        recomp_ram_store32(rt->rdram, list + 8, dl[2]);
        recomp_prepare_midpoint(&history, rt, previous, &code, task, check_attached_model, &aligned, frame + 1,
                                &compatible);
    }
    recomp_destroy_midpoint_history(history);
    return compatible && aligned && recomp_ram_load16(rt->rdram, 0x15058) == 8;
}

int main(void) {
    Runtime rt = {.rdram_size = 8u << 20};
    rt.rdram = calloc(1, rt.rdram_size);
    const char *fps = getenv("RECOMP_GLES2_FPS");
    bool native_only = fps && (!strcmp(fps, "native") || !strcmp(fps, "30"));
    RecompRdpCreateInfo info = {
        .size = sizeof(info), .runtime = &rt, .title = "RDP edge coverage", .native_frame_rate = native_only};
    RecompRDPGles2 *s = rt.rdram ? recomp_rdp_gles2_create(&info) : NULL;
    if (!s) {
        free(rt.rdram);
        return 1;
    }
    unsigned k = s->render_scale;
    draw(s, &rt, false);
    bool ok = recomp_rdp_gles2_full_sync(s);
    ok &= (s->interpolation == NULL) == native_only;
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

    s->view_mode = VIEW_FINAL;
    bool midpoint_ok = midpoint_output(s, &rt);
    bool fast3d_ok = matrix_inputs(&rt, "Fast3D 2.0H", 0x04200030);
    bool f3dex_ok = matrix_inputs(&rt, "F3DEX.NoN 1.00", 0x043a0c2f);
    bool rejection_ok = matrix_inputs(&rt, "F3DLP.Rej 1.21", 0x049a0c2f);
    bool limits_ok = rejection_vertex_limits(&rt);
    bool model_ok = split_model_motion(&rt);
    if (!midpoint_ok || !fast3d_ok || !f3dex_ok || !rejection_ok || !limits_ok || !model_ok)
        fprintf(stderr, "Midpoint checks: split=%d Fast3D=%d F3DEX.NoN=%d F3DLP.Rej=%d vertex limits=%d model=%d\n",
                midpoint_ok, fast3d_ok, f3dex_ok, rejection_ok, limits_ok, model_ok);
    ok &= midpoint_ok && fast3d_ok && f3dex_ok && rejection_ok && limits_ok && model_ok;
    recomp_rdp_gles2_destroy(s);
    free(rt.rdram);
    return ok ? 0 : 1;
}
