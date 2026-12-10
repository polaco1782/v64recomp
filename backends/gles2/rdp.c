#include "internal.h"
#include "rdp_commands.h"
#include "rdp_triangle.h"
#include <float.h>
#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

static void rgba(uint32_t bits, float *c) {
    for (unsigned i = 0; i < 4; i++)
        c[i] = (float)((bits >> (24 - i * 8)) & 255) / 255;
}

/* The final blender cycle packs P, A, M, B in alternating bit pairs. */
static unsigned blender_cycle(uint32_t mode, unsigned cycle) {
    return (mode >> (cycle == 1 ? 16 : 18)) & 0x3333;
}

static void cover_edges(Vertex *vertices, unsigned count, float sx, float sy, float coverage);

static bool opaque_coverage(const RecompRDPGles2 *s, bool depth, bool perspective) {
    unsigned cycle = (s->other_high >> 20) & 3;
    return depth && perspective && s->color_siz >= 2 && cycle < 2 && blender_cycle(s->other_low, cycle) == 0x0011 &&
           (s->other_low & 0x7fff) == 0x2038;
}

static int32_t signed_field(uint32_t bits, unsigned width) {
    uint32_t sign = 1u << (width - 1);
    return (int32_t)(bits & (sign - 1)) - (int32_t)(bits & sign);
}

static RdpCoverage decode_coverage(const uint32_t *w) {
    return (RdpCoverage){
        .y = {signed_field(w[1], 14), signed_field(w[1] >> 16, 14), signed_field(w[0], 14), (w[0] & 0x00800000u) != 0},
        .x = {signed_field(w[4] >> 1, 27), signed_field(w[6] >> 1, 27), signed_field(w[2] >> 1, 27)},
        .step = {signed_field(w[5] >> 3, 27), signed_field(w[7] >> 3, 27), signed_field(w[3] >> 3, 27)}};
}

static void cover_background(RecompRDPGles2 *s, const Program *p, Vertex *vertices, bool native_pose) {
    /* Use expanded triangles only to invoke the shader around the edge.
     * The hardware sample mask, not the expansion, decides what is covered
     * in the native pose. A synthetic midpoint has no original RDP edges. */
    float guard = native_pose ? 1.25f / (float)s->render_scale : 0.5f;
    cover_edges(vertices, s->batch_count, s->width * 0.5f, s->height * 0.5f, guard);
    if (native_pose) {
        s->gl.Uniform1i(p->coverage_height, s->height * s->render_scale);
        s->gl.Uniform1i(p->coverage_scale, s->render_scale);
    }
    s->gl.BufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(s->batch_count * sizeof(Vertex)), vertices, GL_STREAM_DRAW);
    /* Only fill samples with clear depth. Later geometry still compares
     * against the original depth buffer. */
    s->gl.DepthRangef(1, 1);
    s->gl.DepthMask(GL_FALSE);
    if (s->view_mode != VIEW_FINAL && s->surface->views.inspect_fbo)
        recomp_gles2_inspect_batch(s, p);
    if (s->screen_effects)
        s->gl.Uniform1i(p->record_depth, false);
    s->gl.DrawArrays(GL_TRIANGLES, 0, (GLsizei)s->batch_count);
    if (s->screen_effects)
        s->gl.Uniform1i(p->record_depth, true);
    s->gl.DepthMask(GL_TRUE);
    s->gl.DepthRangef(0, 1);
    if (native_pose)
        s->gl.Uniform1i(p->coverage_height, 0);
}

static void flush(RecompRDPGles2 *s, const float uv_bounds[4]) {
    if (!s->batch_count)
        return;
    bool views = s->view_mode != VIEW_FINAL && s->color_siz >= 2;
    if (views)
        recomp_gles2_prepare_views(s);
    Surface *mid = s->interpolation ? recomp_gles2_midpoint_target(s) : NULL;
    Surface *output = s->surface;
    if (s->drawing_midpoint) {
        if (!mid) {
            s->batch_count = 0;
            return;
        }
        output = mid;
    }
    if (s->matrix_task && !s->drawing_rectangle)
        mid = NULL; /* The two RSP runs may clip to different triangle counts. */
    Program *p = recomp_gles2_combiner(s);
    unsigned inputs = views ? recomp_gles2_inspection_inputs(s, p) : 0;
    if (views)
        recomp_gles2_prepare_inspection(s, inputs);
    s->gl.UseProgram(p->id);
    if (views)
        s->gl.Uniform1i(p->has_texture, s->texture_enabled && (p->texture[0] || p->texture[1]));
    s->gl.Uniform4fv(p->uv_bounds, 1, uv_bounds);
    s->gl.Uniform4fv(p->prim, 1, s->prim);
    s->gl.Uniform4fv(p->env, 1, s->env);
    s->gl.Uniform4fv(p->fog, 1, s->fog_color);
    s->gl.Uniform1f(p->lod, s->prim_lod);
    s->gl.Uniform1f(p->perspective, s->rdp_perspective ? 1.0f : 0.0f);
    s->gl.Uniform1f(p->alpha, (s->other_low & 3) ? (float)(s->blend_color & 255) / 255 : -1);
    /* Full-pixel coverage starts at eight samples. CVG_X_ALPHA only drops
     * fragments when multiplying those samples by final alpha yields < 1. */
    s->gl.Uniform1f(p->coverage_alpha, (s->other_low & 0x1000) ? 0.125f : -1);
    s->gl.Uniform1f(p->fogen, s->fog ? 1.0f : 0.0f);
    for (unsigned i = 0; i < 2; i++) {
        Tile *t = &s->tiles[(s->texture_tile + (p->cycle == 0 ? 0 : i)) & 7];
        s->gl.ActiveTexture(GL_TEXTURE0 + i);
        if (!s->texture_enabled || !p->texture[i]) {
            s->active_texture[i] = s->white;
            s->active_texture_opaque[i] = false;
            s->tex_width[i] = s->tex_height[i] = 1;
        } else if (s->textures_dirty)
            s->active_texture[i] = recomp_gles2_texture(s, t, i);
        s->gl.BindTexture(GL_TEXTURE_2D, s->active_texture[i]);
        GLint filter = p->cycle == 2 ? GL_NEAREST : GL_LINEAR;
        GLint min_filter = filter;
        if (p->cycle != 2 && s->mipmaps && s->texture_enabled && p->texture[i])
            min_filter = GL_LINEAR_MIPMAP_LINEAR;
        s->gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, min_filter);
        s->gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
        float dim[4] = {(float)s->tex_width[i], (float)s->tex_height[i],
                        t->ss > 10 ? (float)(1u << (16 - t->ss)) : 1.0f / (float)(1u << t->ss),
                        t->st > 10 ? (float)(1u << (16 - t->st)) : 1.0f / (float)(1u << t->st)};
        float origin[4] = {(float)t->sl / 4, (float)t->tl / 4, 0, 0};
        float wrap[4] = {t->ms && !(t->cs & 2) ? (float)(1u << t->ms) : 0,
                         t->mt && !(t->ct & 2) ? (float)(1u << t->mt) : 0, (float)(t->cs & 1), (float)(t->ct & 1)};
        /* Let the sampler interpolate across complete repeating tiles. Manual
         * wrapping is still needed for masks covering only part of a texture. */
        for (unsigned axis = 0; axis < 2; axis++) {
            bool repeat = wrap[axis] > 0 && wrap[axis] == dim[axis];
            origin[2 + axis] = repeat ? 1.0f : 0.0f;
            s->gl.TexParameteri(GL_TEXTURE_2D, axis ? GL_TEXTURE_WRAP_T : GL_TEXTURE_WRAP_S,
                                repeat ? (wrap[2 + axis] > 0 ? GL_MIRRORED_REPEAT : GL_REPEAT) : GL_CLAMP_TO_EDGE);
        }
        s->gl.Uniform4fv(p->tile[i][0], 1, dim);
        s->gl.Uniform4fv(p->tile[i][1], 1, origin);
        s->gl.Uniform4fv(p->tile[i][2], 1, wrap);
    }
    s->textures_dirty = false;

    unsigned blender = blender_cycle(s->other_low, p->cycle);
    /* The liquid floor draws two passes with source-alpha blending. The
     * alpha mux multiplies TEXEL0 by PRIMITIVE, then carries it through the
     * second cycle. Extend coverage only when the base pass is fully opaque. */
    if (!s->drawing_rectangle && !s->depth_test && s->texture_enabled && p->texture[0] && s->active_texture_opaque[0] &&
        s->prim[3] == 1 && p->cycle == 1 && blender == 0x0010 && (s->other_low & 0x7ff8) == 0x4240 &&
        (s->mux0 & 0x7e00) == 0x1600 && (s->mux1 & 0x00fc7e3f) == 0x00fc7e38) {
        float sx = s->width * 0.5f, sy = s->height * 0.5f;
        cover_edges(s->batch, s->batch_count, sx, sy, 1);
        if (mid)
            cover_edges(recomp_gles2_midpoint_batch(s), s->batch_count, sx, sy, 1);
    }
#ifndef __EMSCRIPTEN__
    if (s->surface->pick_texture && s->view_mode == VIEW_FINAL)
        recomp_gles2_pick_batch(s, p);
#endif
    bool compare_depth = s->depth_test && (s->other_low & 0x10);
    bool write_depth = s->depth_test && (s->other_low & 0x20);
    /* RDP comparison and update are independent. Disabling the GL test also
     * disables writes, so update-only passes must use an enabled ALWAYS test. */
    if (compare_depth || write_depth)
        s->gl.Enable(GL_DEPTH_TEST);
    else
        s->gl.Disable(GL_DEPTH_TEST);
    s->gl.DepthFunc(compare_depth ? GL_LEQUAL : GL_ALWAYS);
    s->gl.DepthMask(write_depth ? GL_TRUE : GL_FALSE);
    bool force_blend = s->other_low & 0x4000;
    /* G_RM_PASS weights the incoming color by zero and one. Its RGB write
     * is independent of combiner alpha, even when FORCE_BL is set. */
    bool alpha_blend = force_blend && !(p->cycle < 2 && blender == 0x0302);
    if (s->screen_effects) {
        bool geometry = s->depth_test && !s->drawing_rectangle && s->color_siz >= 2;
        if (geometry && s->level_reflections) {
            recomp_gles2_store_reflection(s, output);
            if (mid)
                recomp_gles2_store_reflection(s, mid);
        }
        if (geometry && s->torch_mode && output->light_serial != s->light_serial) {
            output->lights = s->task_lights;
            output->light_serial = s->light_serial;
        }
        s->gl.Uniform1i(p->record_depth, geometry);
        s->gl.Uniform1i(p->blended, alpha_blend);
    }
    /* Without forced blending, the final blender cycle outputs P. When P
     * selects framebuffer memory, keep the old color but still update Z. */
    bool keep_color = p->cycle < 2 && !force_blend && (blender >> 12) == 1;
    if (keep_color) {
        s->gl.Enable(GL_BLEND);
        s->gl.BlendFunc(GL_ZERO, GL_ONE);
    } else if (alpha_blend) {
        s->gl.Enable(GL_BLEND);
        s->gl.BlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    } else
        s->gl.Disable(GL_BLEND);
    s->gl.Disable(GL_CULL_FACE); /* RSP has already culled/clipped geometry. */
    float scale = (float)s->render_scale;
    s->gl.Viewport((GLint)(s->viewport[0] * scale),
                   (GLint)(((float)s->height - s->viewport[1] - s->viewport[3]) * scale),
                   (GLsizei)(s->viewport[2] * scale), (GLsizei)(s->viewport[3] * scale));
    s->gl.Enable(GL_SCISSOR_TEST);
    s->gl.Scissor((GLint)(s->scissor[0] * s->render_scale),
                  (GLint)(((int)s->height - (int)s->scissor[3]) * (int)s->render_scale),
                  (GLsizei)((s->scissor[2] - s->scissor[0]) * s->render_scale),
                  (GLsizei)((s->scissor[3] - s->scissor[1]) * s->render_scale));
    s->gl.BindBuffer(GL_ARRAY_BUFFER, s->buffer);
    s->gl.BufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(s->batch_count * sizeof(Vertex)), s->batch, GL_STREAM_DRAW);
    for (unsigned i = 0; i < 5; i++)
        s->gl.EnableVertexAttribArray(i);
    s->gl.VertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, sizeof(Vertex), (void *)offsetof(Vertex, position));
    s->gl.VertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, sizeof(Vertex), (void *)offsetof(Vertex, color));
    s->gl.VertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, sizeof(Vertex), (void *)offsetof(Vertex, uv));
    s->gl.VertexAttribPointer(3, 1, GL_FLOAT, GL_FALSE, sizeof(Vertex), (void *)offsetof(Vertex, fog));
    s->gl.VertexAttribPointer(4, 1, GL_FLOAT, GL_FALSE, sizeof(Vertex), (void *)offsetof(Vertex, reciprocal));
    for (unsigned i = 6; i <= 8; i++)
        s->gl.EnableVertexAttribArray(i);
    s->gl.VertexAttribIPointer(6, 4, GL_INT, sizeof(Vertex), (void *)offsetof(Vertex, coverage.y));
    s->gl.VertexAttribIPointer(7, 3, GL_INT, sizeof(Vertex), (void *)offsetof(Vertex, coverage.x));
    s->gl.VertexAttribIPointer(8, 3, GL_INT, sizeof(Vertex), (void *)offsetof(Vertex, coverage.step));
#ifndef __EMSCRIPTEN__
    if (s->editor) {
        s->gl.EnableVertexAttribArray(5);
        s->gl.VertexAttribPointer(5, 1, GL_FLOAT, GL_FALSE, sizeof(Vertex), (void *)offsetof(Vertex, pick_offset));
    }
#endif
    if (views)
        recomp_gles2_draw_diagnostics(s, p, inputs, keep_color, alpha_blend);
    if (s->drawing_midpoint)
        s->gl.BindFramebuffer(GL_FRAMEBUFFER, output->framebuffer);
    s->gl.DrawArrays(GL_TRIANGLES, 0, (GLsizei)s->batch_count);

    /* G_RM_RA_ZB_OPA_SURF can cover a native pixel whose center misses both
     * sides of a quantized seam. Keep the extra coverage behind every face
     * that already wrote depth. */
    bool opaque_edges = !s->drawing_rectangle && opaque_coverage(s, s->depth_test, s->rdp_perspective);
    if (opaque_edges)
        cover_background(s, p, s->batch, true);

    if (views)
        s->gl.BindFramebuffer(GL_FRAMEBUFFER, s->surface->framebuffer);
    if (mid) {
        s->gl.BindFramebuffer(GL_FRAMEBUFFER, mid->framebuffer);
        if (!s->drawing_rectangle)
            s->gl.BufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(s->batch_count * sizeof(Vertex)),
                             recomp_gles2_midpoint_batch(s), GL_STREAM_DRAW);
        s->gl.DrawArrays(GL_TRIANGLES, 0, (GLsizei)s->batch_count);
        if (opaque_edges)
            cover_background(s, p, recomp_gles2_midpoint_batch(s), false);
        s->gl.BindFramebuffer(GL_FRAMEBUFFER, s->surface->framebuffer);
    }
    if (s->drawing_midpoint) {
        s->gl.BindFramebuffer(GL_FRAMEBUFFER, s->surface->framebuffer);
        s->batch_count = 0;
        return;
    }
    if (write_depth)
        s->depth_epoch++;
    if (views && s->surface->views.inspect_fbo)
        s->surface->views.depth_epoch = s->depth_epoch;
    s->color_dirty = true;
    s->batch_count = 0;
}

void recomp_gles2_flush(RecompRDPGles2 *s) {
    static const float unbounded[4] = {-FLT_MAX, -FLT_MAX, FLT_MAX, FLT_MAX};
    flush(s, unbounded);
}

static void rectangle(RecompRDPGles2 *s, float x0, float y0, float x1, float y1, float u, float v, float du, float dv,
                      bool flip) {
    recomp_gles2_flush(s);
    bool perspective = s->rdp_perspective;
    s->rdp_perspective = false;
    float oldviewport[4];
    memcpy(oldviewport, s->viewport, sizeof(oldviewport));
    s->viewport[0] = s->viewport[1] = 0;
    s->viewport[2] = (float)s->width;
    s->viewport[3] = (float)s->height;
    bool depth = s->depth_test, fog = s->fog;
    /* Rectangles lack interpolated Z, but one- and two-cycle draws can use
     * primitive Z. Keep compare/update independently gated by OtherMode. */
    bool primitive_z = ((s->other_high >> 20) & 3) < 2 && (s->other_low & 4);
    s->depth_test = primitive_z;
    s->fog = false;
    /* S/T name the first native pixel's sample. GLES interpolates from
     * rectangle edges, half a pixel before that sample on each axis. */
    float last_u = u + fmaxf((flip ? y1 - y0 : x1 - x0) - 1, 0) * du;
    float last_v = v + fmaxf((flip ? x1 - x0 : y1 - y0) - 1, 0) * dv;
    float uv_bounds[4] = {fminf(u, last_u), fminf(v, last_v), fmaxf(u, last_u), fmaxf(v, last_v)};
    u -= 0.5f * du;
    v -= 0.5f * dv;
    Vertex q[4] = {0};
    float x[4] = {x0, x1, x1, x0}, y[4] = {y0, y0, y1, y1};
    for (unsigned i = 0; i < 4; i++) {
        q[i].position[0] = x[i] * 2 / (float)s->width - 1;
        q[i].position[1] = 1 - y[i] * 2 / (float)s->height;
        q[i].position[3] = 1;
        q[i].position[2] = primitive_z ? s->primitive_depth * 2 - 1 : 0;
        /* RDP rectangles supply zero shade coefficients. */
        q[i].uv[0] = u + (flip ? y[i] - y0 : x[i] - x0) * du;
        q[i].uv[1] = v + (flip ? x[i] - x0 : y[i] - y0) * dv;
    }
    /* The first four vertices also trace the rectangle's wireframe perimeter. */
    const unsigned order[] = {0, 1, 2, 3, 0, 2};
    for (unsigned i = 0; i < 6; i++)
        s->batch[s->batch_count++] = q[order[i]];

#ifndef __EMSCRIPTEN__
    for (unsigned i = 3; i < 6; i++)
        s->batch[i].pick_offset = 1;
#endif
    s->drawing_rectangle = true;
    flush(s, uv_bounds);
    s->drawing_rectangle = false;
    s->depth_test = depth;
    s->fog = fog;
    memcpy(s->viewport, oldviewport, sizeof(oldviewport));
    s->rdp_perspective = perspective;
}

static void texture_rectangle(RecompRDPGles2 *s, uint32_t w0, uint32_t w1, uint32_t coordinates, uint32_t derivatives,
                              bool flip) {
    unsigned cycle = (s->other_high >> 20) & 3;
    float x0 = (float)((w1 >> 12) & 4095) / 4, y0 = (float)(w1 & 4095) / 4, x1 = (float)((w0 >> 12) & 4095) / 4,
          y1 = (float)(w0 & 4095) / 4;
    float du = (float)(int16_t)(derivatives >> 16) / 1024, dv = (float)(int16_t)derivatives / 1024;
    if (cycle == 2) {
        du /= 4;
        x1 = floorf(x1) + 1;
        y1 = floorf(y1) + 1;
    }
    unsigned tile = s->texture_tile;
    s->texture_tile = (w1 >> 24) & 7;
    bool enabled = s->texture_enabled;
    s->texture_enabled = true;
    s->textures_dirty = true;
    float u = (float)(int16_t)(coordinates >> 16) / 32, v = (float)(int16_t)coordinates / 32;
    rectangle(s, x0, y0, x1, y1, u, v, du, dv, flip);
    s->texture_enabled = enabled;
    s->texture_tile = tile;
    s->textures_dirty = true;
}

static void clear_color(RecompRDPGles2 *s, const Surface *f) {
    s->gl.Clear(GL_COLOR_BUFFER_BIT);
#ifndef __EMSCRIPTEN__
    recomp_gles2_pick_clear(s, f);
#endif
    if (f->scene_depth) {
        const GLfloat empty[4] = {0, 0, 0, 1};
        s->gl.ClearBufferfv(GL_COLOR, 1, empty);
    }
}

static bool consume_rdp(RecompRDPGles2 *s, uint32_t w0, uint32_t w1) {
    unsigned op = w0 >> 24;
    if (op != RDP_CMD_NO_OP)
        recomp_gles2_flush(s);
    switch (op) {
        case RDP_CMD_NO_OP:
        case RDP_CMD_LOAD_SYNC:
        case RDP_CMD_PIPE_SYNC:
        case RDP_CMD_TILE_SYNC:
            return true;
        case RDP_CMD_FULL_SYNC:
            s->full_sync = true;
            return true;
        case RDP_CMD_SET_PRIM_DEPTH:
            s->primitive_depth = (float)((w1 >> 16) & 0x7fff) / 32768;
            return true;
        case RDP_CMD_SET_OTHER_MODES:
            s->other_high = w0 & 0xffffff;
            s->other_low = w1;
            s->textures_dirty = true;
            return true;
        case RDP_CMD_SET_SCISSOR:
            s->scissor[2] = ((w1 >> 12) & 4095) / 4;
            s->scissor[3] = (w1 & 4095) / 4;
            /* Crossed edges clip every pixel. Give GL a zero extent on that axis. */
            s->scissor[0] = SDL_min(((w0 >> 12) & 4095) / 4, s->scissor[2]);
            s->scissor[1] = SDL_min((w0 & 4095) / 4, s->scissor[3]);
            return true;
        case RDP_CMD_SET_TILE: {
            Tile *t = &s->tiles[(w1 >> 24) & 7];
            t->fmt = (w0 >> 21) & 7;
            t->siz = (w0 >> 19) & 3;
            t->line = (w0 >> 9) & 511;
            t->tmem = w0 & 511;
            t->palette = (w1 >> 20) & 15;
            t->ct = (w1 >> 18) & 3;
            t->mt = (w1 >> 14) & 15;
            t->st = (w1 >> 10) & 15;
            t->cs = (w1 >> 8) & 3;
            t->ms = (w1 >> 4) & 15;
            t->ss = w1 & 15;
            s->textures_dirty = true;
            return true;
        }
        case RDP_CMD_SET_TILE_SIZE: {
            Tile *t = &s->tiles[(w1 >> 24) & 7];
            t->sl = (w0 >> 12) & 4095;
            t->tl = w0 & 4095;
            t->sh = (w1 >> 12) & 4095;
            t->th = w1 & 4095;
            s->textures_dirty = true;
            return true;
        }
        case RDP_CMD_LOAD_BLOCK:
        case RDP_CMD_LOAD_TILE:
        case RDP_CMD_LOAD_TLUT:
            recomp_gles2_load_tile(s, &s->tiles[(w1 >> 24) & 7], w0, w1, op == RDP_CMD_LOAD_BLOCK,
                                   op == RDP_CMD_LOAD_TLUT);
            return true;
        case RDP_CMD_SET_TEXTURE_IMAGE:
            if (((w0 >> 21) & 7) == 1)
                return false;
            s->image_fmt = (w0 >> 21) & 7;
            s->image_siz = (w0 >> 19) & 3;
            s->image_width = (w0 & 4095) + 1;
            s->image_address = w1;
            return true;
        case RDP_CMD_SET_COMBINE:
            s->mux0 = w0 & 0xffffff;
            s->mux1 = w1;
            s->textures_dirty = true;
            return true;
        case RDP_CMD_SET_PRIM_COLOR:
            rgba(w1, s->prim);
            s->prim_lod = (float)(w0 & 255) / 255;
            return true;
        case RDP_CMD_SET_ENV_COLOR:
            rgba(w1, s->env);
            return true;
        case RDP_CMD_SET_FOG_COLOR:
            rgba(w1, s->fog_color);
            return true;
        case RDP_CMD_SET_BLEND_COLOR:
            s->blend_color = w1;
            return true;
        case RDP_CMD_SET_FILL_COLOR:
            s->fill_color = w1;
            return true;
        case RDP_CMD_SET_DEPTH_IMAGE:
            s->depth_address = span(s, w1, 1);
            if (!s->clearing_depth)
                recomp_gles2_bind_surface(s);
            return true;
        case RDP_CMD_SET_COLOR_IMAGE: {
            unsigned siz = (w0 >> 19) & 3;
            unsigned fmt = (w0 >> 21) & 7;
            if (!(fmt == 0 && siz >= 2) && !((fmt == 2 || fmt == 4) && siz == 1))
                return false;
            unsigned width = (w0 & 4095) + 1, height = 0;
            for (size_t i = 0; i < s->framebuffer_size_count; i++)
                if (s->framebuffer_sizes[i].width == width)
                    height = s->framebuffer_sizes[i].height;
            if (!height)
                return false;
            uint32_t address = span(s, w1, 1);
            bool depth = siz == 2 && address == s->depth_address;
            bool changed = !s->color_image_set || address != s->color_address || siz != s->color_siz ||
                           s->surface->width != width * s->render_scale ||
                           s->surface->height != height * s->render_scale;
            /* Coverage passes read the previous RGBA image through TMEM, then
             * leave their I8 output in RAM before restoring the display target. */
            if (s->color_image_set && changed && s->color_dirty && (s->color_siz == 1 || (!depth && siz == 1)))
                recomp_gles2_readback_color(s);
            if (!depth && changed)
                s->color_dirty = false;
            s->width = width;
            s->height = height;
            s->clearing_depth = depth;
            if (!s->clearing_depth) {
                s->color_image_set = true;
                s->color_address = address;
                s->color_siz = siz;
                recomp_gles2_bind_surface(s);
                if (changed && siz == 1)
                    recomp_gles2_upload_i8(s, 0, 0, width, height, false);
            }
            return true;
        }
        case RDP_CMD_FILL_RECT: {
            unsigned x0 = ((w1 >> 12) & 4095) / 4, y0 = (w1 & 4095) / 4, x1 = ((w0 >> 12) & 4095) / 4,
                     y1 = (w0 & 4095) / 4, cycle = (s->other_high >> 20) & 3;
            if (cycle >= 2) {
                x1++;
                y1++;
            }
            if (s->clearing_depth || cycle == 3) {
                /* These clears bypass the scissored geometry path. */
                x0 = SDL_max(x0, s->scissor[0]);
                y0 = SDL_max(y0, s->scissor[1]);
                x1 = SDL_min(x1, s->scissor[2]);
                y1 = SDL_min(y1, s->scissor[3]);
                if (x0 >= x1 || y0 >= y1)
                    return true;
            }
            if (s->clearing_depth) {
                recomp_gles2_depth_surface(s, s->width * s->render_scale, s->height * s->render_scale)->clear = true;
                return true;
            }
            if (cycle == 3) {
                bool views = s->view_mode != VIEW_FINAL && s->color_siz >= 2;
                if (views)
                    recomp_gles2_prepare_views(s);
                Surface *mid = s->interpolation ? recomp_gles2_midpoint_target(s) : NULL;
                uint8_t p[4];
                if (s->color_siz == 1) {
                    recomp_gles2_upload_i8(s, x0, y0, x1, y1, true);
                    s->color_dirty = true;
                    return true;
                }
                if (s->color_siz == 3)
                    for (unsigned i = 0; i < 4; i++)
                        p[i] = (uint8_t)(s->fill_color >> (24 - i * 8));
                else
                    pixel16(s->fill_color & 65535, p, false);
                s->gl.Enable(GL_SCISSOR_TEST);
                s->gl.Scissor((GLint)(x0 * s->render_scale), (GLint)(((int)s->height - (int)y1) * (int)s->render_scale),
                              (GLsizei)((x1 - x0) * s->render_scale), (GLsizei)((y1 - y0) * s->render_scale));
                const GLfloat fill[] = {(float)p[0] / 255, (float)p[1] / 255, (float)p[2] / 255, (float)p[3] / 255};
                s->gl.ClearColor(fill[0], fill[1], fill[2], fill[3]);
                if (views)
                    recomp_gles2_clear_views(s, fill);
                clear_color(s, s->surface);
                if (mid) {
                    s->gl.BindFramebuffer(GL_FRAMEBUFFER, mid->framebuffer);
                    clear_color(s, mid);
                    s->gl.BindFramebuffer(GL_FRAMEBUFFER, s->surface->framebuffer);
                }
                s->color_dirty = true;
            } else {
                bool enabled = s->texture_enabled;
                s->texture_enabled = false;
                rectangle(s, (float)x0, (float)y0, (float)x1, (float)y1, 0, 0, 0, 0, false);
                s->texture_enabled = enabled;
                s->textures_dirty = true;
            }
            return true;
        }
        case RDP_CMD_SET_KEY_GB:
        case RDP_CMD_SET_KEY_R:
        case RDP_CMD_SET_CONVERT:
            return true; /* Key/convert constants are unused by SM64 RGBA/IA materials. */
        default:
            return false;
    }
}

static float plane_offset(float u, float v, float a, float b, float c) {
    return u * (b - a) + v * (c - a);
}

/* GLES samples the output pixel center. Approximate RDP subpixel coverage in
 * native pixel units and extrapolate varyings on the original triangle plane. */
static void cover_edges(Vertex *vertices, unsigned count, float sx, float sy, float coverage) {
    for (unsigned i = 0; i < count; i += 3) {
        Vertex *v = vertices + i;
        float ex[3], ey[3], length[3];
        for (unsigned j = 0; j < 3; j++) {
            unsigned next = (j + 1) % 3;
            ex[j] = (v[next].position[0] - v[j].position[0]) * sx;
            ey[j] = (v[next].position[1] - v[j].position[1]) * sy;
            length[j] = sqrtf(ex[j] * ex[j] + ey[j] * ey[j]);
        }
        float area = ex[0] * ey[1] - ey[0] * ex[1];
        /* Narrow slivers from the intersection of quantized RDP edges have
         * no stable interpolation plane. Their adjoining band owns the edge. */
        if (fabsf(area) < 0.125f || length[0] < 0.125f || length[1] < 0.125f || length[2] < 0.125f)
            continue;
        Vertex original[3] = {v[0], v[1], v[2]};
        for (unsigned j = 0; j < 3; j++) {
            unsigned prev = (j + 2) % 3;
            float nx = ey[prev] / length[prev] + ey[j] / length[j];
            float ny = -ex[prev] / length[prev] - ex[j] / length[j];
            float norm2 = nx * nx + ny * ny;
            if (norm2 <= 0)
                continue;
            /* Limit the miter at sharp corners to twice the edge offset. */
            float scale = copysignf(2 * coverage / fmaxf(norm2, sqrtf(norm2)), area);
            float dx = nx * scale, dy = ny * scale;
            float u = (-dx * ey[2] + dy * ex[2]) / area;
            float w = (ex[0] * dy - ey[0] * dx) / area;
            v[j].position[0] += dx / sx;
            v[j].position[1] += dy / sy;
            v[j].position[2] +=
                plane_offset(u, w, original[0].position[2], original[1].position[2], original[2].position[2]);
            for (unsigned k = 0; k < 4; k++)
                v[j].color[k] += plane_offset(u, w, original[0].color[k], original[1].color[k], original[2].color[k]);
            for (unsigned k = 0; k < 2; k++)
                v[j].uv[k] += plane_offset(u, w, original[0].uv[k], original[1].uv[k], original[2].uv[k]);
            v[j].fog += plane_offset(u, w, original[0].fog, original[1].fog, original[2].fog);
            v[j].reciprocal +=
                plane_offset(u, w, original[0].reciprocal, original[1].reciprocal, original[2].reciprocal);
        }
    }
}

static bool rdp_triangle_mesh(RecompRDPGles2 *s, const uint32_t *words, size_t count) {
    RecompRdpTriangle mesh;
    if (!recomp_rdp_triangle_decode(words, count, &mesh))
        return false;
    uint32_t mode = s->other_low;
    bool fog = ((mode >> 30) & 3) == 3 && ((mode >> 22) & 3) == 0 && ((mode >> 18) & 3) == 0;
    unsigned fog_source = (mode >> 26) & 3;
    fog = fog && ((s->other_high >> 20) & 3) == 1 && (fog_source == 1 || fog_source == 2);
    bool perspective = mesh.texture && (s->other_high & 0x80000);
    bool changed = s->rdp_perspective != perspective || s->depth_test != mesh.depth || s->fog != fog ||
                   s->texture_tile != mesh.tile || s->texture_enabled != mesh.texture || s->viewport[0] ||
                   s->viewport[1] || s->viewport[2] != (float)s->width || s->viewport[3] != (float)s->height;
    if (changed || s->batch_count + mesh.count > RECOMP_GLES2_BATCH_VERTICES)
        recomp_gles2_flush(s);
    s->viewport[0] = s->viewport[1] = 0;
    s->viewport[2] = (float)s->width;
    s->viewport[3] = (float)s->height;
    s->rdp_perspective = perspective;
    s->depth_test = mesh.depth;
    s->fog = fog;
    s->texture_tile = mesh.tile;
    s->texture_enabled = mesh.texture;
    s->textures_dirty |= changed;
    /* GLES2 has no portable access to the stored RDP depth/dz pair. Bias
     * read-only decals by their native tolerance so separately quantized
     * coplanar planes stay visible, independent of render scale/GL depth bits.
     * Updating triangles retain their original depth values. */
    float bias = mesh.depth && (mode & 0xc00) == 0xc00 && !(mode & 0x20) ? mesh.depth_delta : 0;
    RdpCoverage coverage = opaque_coverage(s, mesh.depth, perspective) ? decode_coverage(words) : (RdpCoverage){0};
    unsigned first = s->batch_count;
    for (unsigned i = 0; i < mesh.count; i++) {
        const RecompRdpVertex *source = &mesh.vertices[i];
        Vertex *v = &s->batch[s->batch_count++];
        *v = (Vertex){0};
        float w = source->position[3];
        v->position[0] = (source->position[0] * 2 / (float)s->width - 1) * w;
        v->position[1] = (1 - source->position[1] * 2 / (float)s->height) * w;
        float z = source->position[2];
        if (bias)
            z = fmaxf(0, z - bias);
        v->position[2] = (z * 2 - 1) * w;
        v->position[3] = w;
        memcpy(v->color, source->color, sizeof(v->color));
        v->fog = fog_source == 1 ? s->fog_color[3] : source->color[3];
        memcpy(v->uv, source->uv, sizeof(v->uv));
        v->reciprocal = source->reciprocal;
        v->coverage = coverage;
#ifndef __EMSCRIPTEN__
        /* Both scanline bands of an RDP triangle belong to the same pick. */
        v->pick_offset = (float)(first / 3);
#endif
    }
    /* TEX_EDGE can replace the color of a native pixel on partial coverage.
     * In painter-ordered geometry, such as Doom 64's BSP walls, the color
     * underneath may be sky or clear. Keep the texture alpha mask active.
     * Depth-tested faces retain their projected edges so they cannot overlap
     * neighboring faces and win the depth test outside their original area. */
    unsigned cycle = (s->other_high >> 20) & 3;
    unsigned blender = blender_cycle(mode, cycle);
    bool texture_edge = !mesh.depth && mesh.texture && (mode & 0x7ff8) == 0x7008 && cycle < 2 && blender == 0x0302;

    Vertex *midpoint = NULL;
    if (s->interpolation && !s->matrix_task) {
        bool alpha_blended = cycle == 1 && (mode & 0x7ff8) == 0x4240 && blender == 0x0010;
        bool painter_ordered = !mesh.depth && perspective && (texture_edge || alpha_blended);
        midpoint = recomp_gles2_midpoint_triangle(s, words[0] & 0xffff0000u, first, bias, painter_ordered);
    }

    if (texture_edge) {
        /* At 1x, a native pixel can take the edge color on partial coverage.
         * At higher resolutions allow half an output pixel around the edge.
         * A native-pixel expansion lets neighboring walls overpaint thin wires. */
        float coverage = s->render_scale == 1 ? 1.0f : 0.5f / (float)s->render_scale;
        cover_edges(s->batch + first, mesh.count, s->width * 0.5f, s->height * 0.5f, coverage);
        if (midpoint)
            cover_edges(midpoint, mesh.count, s->width * 0.5f, s->height * 0.5f, coverage);
    }
    return true;
}

static void draw_begin(RecompRDPGles2 *s) {
    s->full_sync = false;
    s->started = true;
    recomp_gles2_bind_surface(s);
}

size_t recomp_gles2_command_words(uint32_t w0) {
    return rdp_packet_words(w0);
}

static bool triangle_word(uint32_t w0) {
    unsigned op = (w0 >> 24) & 63;
    return op >= (RDP_CMD_TRI_FILL & 63) && op <= (RDP_CMD_TRI_SHADE_TEX_Z & 63);
}

static bool draw_packet(RecompRDPGles2 *s, const uint32_t *words, size_t length) {
    uint32_t packet[RECOMP_RDP_TRIANGLE_WORDS];
    memcpy(packet, words, length * sizeof(*packet));
    packet[0] |= 0xc0000000u;
    return rdp_triangle_mesh(s, packet, length);
}

/* A midpoint-only triangle may select a different tile, depth or projection.
 * Preserve pending native vertices and their draw state across this run. */
static size_t draw_matrix_triangles(RecompRDPGles2 *s, size_t offset) {
    unsigned count = s->batch_count, tile = s->texture_tile;
    bool textured = s->texture_enabled, perspective = s->rdp_perspective, depth = s->depth_test, fog = s->fog;
    float viewport[4];
    memcpy(viewport, s->viewport, sizeof(viewport));
    s->batch = recomp_gles2_midpoint_batch(s);
    s->batch_count = 0;
    s->drawing_midpoint = true;
    do {
        size_t length = recomp_gles2_command_words(s->matrix_words[offset]);
        if (!draw_packet(s, s->matrix_words + offset, length))
            s->matrix_frame = false;
        offset += length;
    } while (offset < s->matrix_count && triangle_word(s->matrix_words[offset]));
    recomp_gles2_flush(s);
    s->drawing_midpoint = false;
    s->batch = s->native_batch;
    s->batch_count = count;
    /* Both passes share TMEM. A matching tile can reuse the texture we just
     * resolved, including its palette and replacement texture lookup. */
    s->textures_dirty |= s->texture_tile != tile || s->texture_enabled != textured;
    s->texture_tile = tile;
    s->texture_enabled = textured;
    s->rdp_perspective = perspective;
    s->depth_test = depth;
    s->fog = fog;
    memcpy(s->viewport, viewport, sizeof(viewport));
    return offset;
}

void recomp_rdp_gles2_draw_rdp(RecompRDPGles2 *s, uint8_t *ram, size_t ram_size, const uint32_t *words, size_t count) {
    recomp_gles2_require_owner(s);
    if (!ram || ram_size != s->rt->rdram_size || (!words && count) || count > 4 * 1024 * 1024)
        recomp_fail("invalid native RSP RDP output", 0);
    s->draw_ram = ram;
    s->rdp_perspective = false;
    bool first = s->interpolation && recomp_gles2_begin_interpolation(s);
    s->matrix_frame = (first || s->matrix_pass_valid) && s->matrix_words && s->view_mode == VIEW_FINAL;
    draw_begin(s);
    size_t mid_offset = 0;
    for (size_t offset = 0; offset < count;) {
        if (s->matrix_frame && mid_offset < s->matrix_count && triangle_word(s->matrix_words[mid_offset]))
            mid_offset = draw_matrix_triangles(s, mid_offset);
        uint32_t w0 = words[offset] | 0xc0000000u;
        size_t length = recomp_gles2_command_words(w0);
        if (length > count - offset) {
            fprintf(stderr, "GLES: skipping truncated RDP command %08x at word %zu\n", w0, offset);
            break;
        }
        uint32_t w1 = words[offset + 1];
        unsigned op = w0 >> 24;
        bool accepted = true;
        if (op >= RDP_CMD_TRI_FILL && op <= RDP_CMD_TRI_SHADE_TEX_Z) {
            accepted = draw_packet(s, words + offset, length);
        } else {
            if (s->matrix_frame)
                mid_offset += length;
            /* RSP kernels often re-emit the current mode before geometry. A
             * redundant write must not split a batch with identical state. */
            bool redundant =
                (op == RDP_CMD_SET_OTHER_MODES && s->other_high == (w0 & 0xffffff) && s->other_low == w1) ||
                (op == RDP_CMD_SET_COMBINE && s->mux0 == (w0 & 0xffffff) && s->mux1 == w1);
            if (op == RDP_CMD_TEX_RECT || op == RDP_CMD_TEX_RECT_FLIP) {
                texture_rectangle(s, w0, w1, words[offset + 2], words[offset + 3], op == RDP_CMD_TEX_RECT_FLIP);
            } else if (!redundant)
                accepted = consume_rdp(s, w0, w1);
        }
        if (!accepted) {
            s->matrix_frame = false;
            fprintf(stderr, "GLES: skipping unsupported RDP command %08x %08x at word %zu\n", w0, w1, offset);
        }
        offset += length;
    }
    recomp_gles2_flush(s);
    if (s->full_sync) {
        if (s->color_image_set && (!s->ram_scanout || s->color_dirty))
            recomp_gles2_readback_color(s);
        else
            s->gl.Finish();
    }
    if (s->interpolation)
        recomp_gles2_end_interpolation(s);
    s->matrix_pass_valid = s->matrix_frame && !s->full_sync;
    if (s->full_sync)
        s->matrix_history_valid = s->matrix_task && s->view_mode == VIEW_FINAL;
    s->matrix_words = NULL;
    s->matrix_frame = s->matrix_task = false;
    s->draw_ram = s->rt->rdram;
}

bool recomp_rdp_gles2_full_sync(RecompRDPGles2 *s) {
    return s->full_sync;
}

void recomp_rdp_gles2_set_midpoint(RecompRDPGles2 *s, const RecompRdpMidpoint *frame) {
    s->matrix_task = frame->matrix_task;
    s->matrix_words = s->matrix_history_valid ? frame->words : NULL;
    s->matrix_count = frame->count;
}
