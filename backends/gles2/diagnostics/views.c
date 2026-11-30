#include "gles2/internal.h"

static char view_names[VIEW_COUNT][24] = {
    "Final frame", "Four-panel overview", "Dual-texture inspector", "Color map", "Texture blend", "Wireframe", "TEXEL0",
    "TEXEL1",      "Dual-texture result", "Blend equation", "Color Combiner"};

void recomp_gles2_destroy_views(RecompRDPGles2 *s, Surface *f) {
    DiagnosticViews *views = &f->views;
    recomp_gles2_destroy_inspection(s, views);
    if (views->framebuffer) {
        s->gl.DeleteFramebuffers(1, &views->framebuffer);
        s->gl.DeleteFramebuffers(1, &views->wire_framebuffer);
        s->gl.DeleteTextures(DIAGNOSTIC_TEXTURES, views->texture);
    }
    *views = (DiagnosticViews){0};
}

void recomp_gles2_destroy_diagnostics(RecompRDPGles2 *s) {
    recomp_gles2_destroy_wireframe(s);
    for (unsigned i = 0; i < 5; i++)
        s->gl.DeleteTextures(1, &s->preview_labels[i].texture);
    s->gl.DeleteTextures(1, &s->equation_label.texture);
    s->gl.DeleteTextures(1, &s->equation_pixel_label.texture);
    s->gl.DeleteTextures(1, &s->color_combiner_legend.texture);
    if (s->inspect_display)
        s->gl.DeleteProgram(s->inspect_display);
    for (unsigned i = 0; i < SDL_arraysize(s->panel_labels); i++)
        s->gl.DeleteTextures(1, &s->panel_labels[i].texture);
}

const char *recomp_gles2_cycle_view(RecompRDPGles2 *s) {
    recomp_gles2_flush(s);
    RenderView previous = s->view_mode;
    s->view_mode = (RenderView)((previous + 1) % VIEW_COUNT);
    if (previous != VIEW_FINAL && s->view_mode != VIEW_FINAL)
        return view_names[s->view_mode];
    for (unsigned i = 0; i < 8; i++) {
        Surface *f = &s->surfaces[i];
        f->has_midpoint = false;
        if (s->view_mode == VIEW_FINAL)
            recomp_gles2_destroy_views(s, f);
#ifndef __EMSCRIPTEN__
        if (s->view_mode == VIEW_FINAL && f->pick_texture) {
            s->gl.BindFramebuffer(GL_FRAMEBUFFER, f->framebuffer);
            s->gl.Disable(GL_SCISSOR_TEST);
            recomp_gles2_pick_clear(s, f);
        }
#endif
    }
    for (unsigned i = 0; i < 16; i++) {
        if (s->depths[i].wire_buffer) {
            s->gl.DeleteRenderbuffers(1, &s->depths[i].wire_buffer);
            s->depths[i].wire_buffer = 0;
        }
    }
    s->gl.BindFramebuffer(GL_FRAMEBUFFER, s->surface->framebuffer);
    s->textures_dirty = true;
    return view_names[s->view_mode];
}

/* Draw final color, scene depth and both material views in the same fragment
 * invocation. A separate FBO keeps these attachments out of guest readback and
 * leaves the editor's triangle ID texture attached to the normal FBO. */
static void create_views(RecompRDPGles2 *s, Surface *f) {
    DiagnosticViews *v = &f->views;
    for (unsigned i = 0; i < DIAGNOSTIC_TEXTURES; i++)
        v->texture[i] = recomp_gles2_color_texture(s, f->width, f->height);
    s->gl.GenFramebuffers(1, &v->framebuffer);
    s->gl.BindFramebuffer(GL_FRAMEBUFFER, v->framebuffer);
    const GLenum targets[] = {GL_COLOR_ATTACHMENT0, f->scene_depth ? GL_COLOR_ATTACHMENT1_EXT : GL_NONE,
                              GL_COLOR_ATTACHMENT2_EXT, GL_COLOR_ATTACHMENT3_EXT};
    s->gl.FramebufferTexture2D(GL_FRAMEBUFFER, targets[0], GL_TEXTURE_2D, f->texture, 0);
    if (f->scene_depth)
        s->gl.FramebufferTexture2D(GL_FRAMEBUFFER, targets[1], GL_TEXTURE_2D, f->scene_depth, 0);
    s->gl.FramebufferTexture2D(GL_FRAMEBUFFER, targets[2], GL_TEXTURE_2D, v->texture[COLOR_MAP], 0);
    s->gl.FramebufferTexture2D(GL_FRAMEBUFFER, targets[3], GL_TEXTURE_2D, v->texture[TEXTURE_BLEND], 0);
    s->gl.DrawBuffers(4, targets);
    s->gl.Disable(GL_SCISSOR_TEST);
    const GLfloat black[4] = {0, 0, 0, 1};
    s->gl.ClearBufferfv(GL_COLOR, 2, black);
    s->gl.ClearBufferfv(GL_COLOR, 3, black);
    s->gl.GenFramebuffers(1, &v->wire_framebuffer);
    s->gl.BindFramebuffer(GL_FRAMEBUFFER, v->wire_framebuffer);
    s->gl.FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, v->texture[WIREFRAME], 0);
    v->clear_wire = true;
    s->textures_dirty = true;
}

void recomp_gles2_prepare_views(RecompRDPGles2 *s) {
    Surface *f = s->surface;
    DiagnosticViews *v = &f->views;
    if (!v->framebuffer)
        create_views(s, f);
    DepthSurface *z = recomp_gles2_depth_surface(s, f->width, f->height);
    bool seed = !z->wire_buffer;
    if (v->depth == f->depth && !v->clear_wire && !z->wire_clear && !seed)
        return;
    if (seed) {
        s->gl.GenRenderbuffers(1, &z->wire_buffer);
        s->gl.BindRenderbuffer(GL_RENDERBUFFER, z->wire_buffer);
        s->gl.RenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24_OES, f->width, f->height);
    }
    if (v->depth != f->depth || seed) {
        s->gl.BindFramebuffer(GL_FRAMEBUFFER, v->framebuffer);
        s->gl.FramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, f->depth);
        if (s->gl.CheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
            recomp_fail("GLES material view target incomplete", f->address);
        s->gl.BindFramebuffer(GL_FRAMEBUFFER, v->wire_framebuffer);
        s->gl.FramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, z->wire_buffer);
        if (s->gl.CheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
            recomp_fail("GLES wireframe target incomplete", f->address);
        v->depth = f->depth;
    } else
        s->gl.BindFramebuffer(GL_FRAMEBUFFER, v->wire_framebuffer);
    s->gl.Disable(GL_SCISSOR_TEST);
    if (v->clear_wire) {
        const GLfloat black[4] = {0, 0, 0, 1};
        s->gl.ClearBufferfv(GL_COLOR, 0, black);
        v->clear_wire = false;
    }
    // Lines write their own Z image. Seed it when F6 is enabled mid-frame.
    if (seed) {
        s->gl.BindFramebuffer(GL_READ_FRAMEBUFFER_ANGLE, f->framebuffer);
        s->gl.BlitFramebuffer(0, 0, f->width, f->height, 0, 0, f->width, f->height, GL_DEPTH_BUFFER_BIT, GL_NEAREST);
    } else if (z->wire_clear) {
        s->gl.DepthMask(GL_TRUE);
        s->gl.Clear(GL_DEPTH_BUFFER_BIT);
    }
    z->wire_clear = false;
    s->gl.BindFramebuffer(GL_FRAMEBUFFER, f->framebuffer);
}

void recomp_gles2_draw_diagnostics(RecompRDPGles2 *s, const Program *p, unsigned inputs, bool keep_color,
                                   bool alpha_blend) {

    s->gl.BindFramebuffer(GL_FRAMEBUFFER, s->surface->views.wire_framebuffer);
    if (!s->drawing_rectangle || s->texture_enabled) {
        recomp_gles2_draw_wireframe(s, p);
        s->gl.UseProgram(p->id);
        if (keep_color || alpha_blend)
            s->gl.Enable(GL_BLEND);
    } else
        s->gl.DrawArrays(GL_TRIANGLES, 0, (GLsizei)s->batch_count);
    if (s->surface->views.inspect_fbo) {
        recomp_gles2_inspection_material(s, p, inputs, alpha_blend);
        recomp_gles2_inspect_batch(s, p);
    }
    s->gl.BindFramebuffer(GL_FRAMEBUFFER, s->surface->views.framebuffer);
}

void recomp_gles2_clear_views(RecompRDPGles2 *s, const GLfloat fill[4]) {

    s->gl.BindFramebuffer(GL_FRAMEBUFFER, s->surface->views.wire_framebuffer);
    s->gl.Clear(GL_COLOR_BUFFER_BIT);
    s->gl.BindFramebuffer(GL_FRAMEBUFFER, s->surface->views.framebuffer);
    s->gl.ClearBufferfv(GL_COLOR, 2, fill);
    const GLfloat no_texture[4] = {0};
    s->gl.ClearBufferfv(GL_COLOR, 3, no_texture);
    if (s->surface->views.inspect_fbo) {
        s->gl.BindFramebuffer(GL_FRAMEBUFFER, s->surface->views.inspect_fbo);
        s->gl.ClearBufferfv(GL_COLOR, 3, no_texture);
    }
    s->gl.BindFramebuffer(GL_FRAMEBUFFER, s->surface->framebuffer);
}

static SDL_Rect panel_rect(RecompRDPGles2 *s, const Surface *image, int w, int h, bool fit, bool split,
                           unsigned panel) {
    bool right = split && (panel & 1), top = split && panel < 2;
    int x = right ? w / 2 : 0, y = top ? h / 2 : 0;
    int width = right || !split ? w - x : w / 2, height = top || !split ? h - y : h / 2;
    SDL_Rect r = fit ? recomp_gles2_display_rect(s, image, width, height) : (SDL_Rect){0, 0, width, height};
    r.x += x;
    r.y += y;
    return r;
}

static bool blend_hover(RecompRDPGles2 *s, const Surface *image, bool split, float uv[2]) {
    if (recomp_sdl_input_mouse_captured(s->input)) {
        uv[0] = uv[1] = 0.5f;
        return true;
    }
    if (SDL_GetMouseFocus() != s->window)
        return false;
    int w, h, lw, lh, mx, my;
    recomp_gles2_drawable_size(s, &w, &h);
    SDL_GetWindowSize(s->window, &lw, &lh);
    SDL_GetMouseState(&mx, &my);
    if (lw <= 0 || lh <= 0)
        return false;
    SDL_Point pixel = {(int)((mx + 0.5) * w / lw), h - 1 - (int)((my + 0.5) * h / lh)};
    unsigned panel = (pixel.x >= w / 2) + (pixel.y < h / 2 ? 2 : 0);
    if (s->view_mode == VIEW_OVERVIEW && panel != 2)
        return false;
    SDL_Rect r = panel_rect(s, image, w, h, true, split, panel);
    if (!SDL_PointInRect(&pixel, &r))
        return false;
    uv[0] = (pixel.x - r.x + 0.5f) / r.w;
    uv[1] = (pixel.y - r.y + 0.5f) / r.h;
    return true;
}

void recomp_gles2_draw_diagnostic_view(RecompRDPGles2 *s, Surface *image, GLuint target, int width, int height,
                                       bool fit) {
    // CPU scanout may include guest software overlays on top of an RDP color image.
    Surface *rdp = image;
    if (image == &s->cpu_image && !recomp_vi_state(s->rt).black) {
        for (unsigned i = 0; i < 8; i++)
            if (s->surfaces[i].valid && s->surfaces[i].address == s->present_address &&
                s->surfaces[i].width == image->width * s->render_scale &&
                s->surfaces[i].height == image->height * s->render_scale) {
                rdp = &s->surfaces[i];
                break;
            }
    }
    static const RenderView overview[] = {VIEW_FINAL, VIEW_COLOR_MAP, VIEW_TEXTURE_BLEND, VIEW_WIREFRAME};
    static const RenderView dual[] = {VIEW_TEXEL0, VIEW_TEXEL1, VIEW_DUAL_RESULT, VIEW_EQUATION};
    const RenderView *layout = s->view_mode == VIEW_OVERVIEW ? overview
                               : s->view_mode == VIEW_DUAL   ? dual
                                                             : &s->view_mode;
    bool split = layout == overview || layout == dual;
    float uv[2];
    bool can_hover = rdp->views.inspect_fbo || s->view_mode == VIEW_COLOR_COMBINER;
    const float *hover = can_hover && blend_hover(s, image, split, uv) ? uv : NULL;
    for (unsigned i = 0; i < (split ? 4u : 1u); i++) {
        RenderView view = layout[i];
        SDL_Rect r = panel_rect(s, image, width, height, fit, split, i);
        if (!r.w || !r.h)
            continue;
        Surface *source = view == VIEW_FINAL ? image : rdp;
        if (view >= VIEW_TEXEL0) {
            if (rdp->views.inspect_fbo || view == VIEW_COLOR_COMBINER) {
                recomp_gles2_prepare_blit(s, target, r);
                recomp_gles2_blend_overlay(s, rdp, target, r, view, hover, image->texture);
            }
        } else {
            GLuint texture = view == VIEW_FINAL ? image->texture : rdp->views.texture[view - VIEW_COLOR_MAP];
            if (texture) {
                recomp_gles2_blit_texture(s, source, texture, target, r.x, r.y, r.w, r.h, view == VIEW_FINAL);
                if (view == VIEW_TEXTURE_BLEND)
                    recomp_gles2_blend_overlay(s, rdp, target, r, view, hover, 0);
            }
        }
        Surface *label = &s->panel_labels[view];
        if (!label->texture && !recomp_gles2_upload_label(s, label, view_names[view], (SDL_Color){244, 247, 250, 255}))
            continue;
        int scale = SDL_clamp((r.h + 150) / 300, 1, 3);
        int margin = 4 * scale, lw = (int)label->width * scale, lh = (int)label->height * scale;
        if (r.w >= lw + margin && r.h >= lh + margin)
            recomp_gles2_blit_texture(s, label, label->texture, target, r.x + margin, r.y + r.h - lh - margin, lw, lh,
                                      false);
        if (view == VIEW_COLOR_COMBINER) {
            Surface *legend = &s->color_combiner_legend;
            char caption[] = "Dim: scene | Magenta outline: no texels";
            if (!legend->texture &&
                !recomp_gles2_upload_label(s, legend, caption, (SDL_Color){231, 243, 246, 255}))
                continue;
            int legend_scale = r.w > 2 * (lw + (int)legend->width + margin) ? 2 : 1;
            int legend_w = legend_scale * (int)legend->width, legend_h = legend_scale * (int)legend->height;
            if (r.w >= lw + legend_w + 3 * margin && r.h >= legend_h + margin)
                recomp_gles2_blit_texture(s, legend, legend->texture, target, r.x + lw + 2 * margin,
                                          r.y + r.h - legend_h - margin, legend_w, legend_h, false);
        }
    }
}
