#include "gles2/internal.h"
#include <stdio.h>

// RGB8 owner word: [23:22] used tiles, [21:10] material serial,
// [9:8] alpha-only tiles, [7:0] diagnostic combiner program.
enum { OWNER_TILE_SHIFT = 22, OWNER_SERIAL_MASK = 4095, INSPECTION_COLORS = 1 << 4 };

/* A second set of four ES3 attachments stores the two sampled tiles, unlit result
 * and owner of each visible fragment. Using screen-space samples also preserves
 * the game's UV mapping, animated tiles and replacement texture filtering. */
void recomp_gles2_destroy_inspection(RecompRDPGles2 *s, DiagnosticViews *v) {
    if (!v->inspect_fbo)
        return;
    s->gl.DeleteFramebuffers(1, &v->inspect_fbo);
    s->gl.DeleteFramebuffers(1, &v->equation_fbo);
    s->gl.DeleteTextures(4, v->samples);
    s->gl.DeleteTextures(EQUATION_TEXTURES, v->equation_samples);
    s->gl.DeleteRenderbuffers(1, &v->inspect_z);
    s->gl.DeleteRenderbuffers(1, &v->equation_z);
    v->inspect_fbo = v->inspect_z = v->source_z = 0;
    v->equation_fbo = v->equation_z = 0;
}

unsigned recomp_gles2_inspection_inputs(const RecompRDPGles2 *s, const Program *p) {
    unsigned inputs = p->blend_inputs;
    if ((s->other_low & 3) && (s->blend_color & 255))
        inputs |= p->compare_inputs;
    if (s->view_mode == VIEW_COLOR_COMBINER && p->cycle < 2 && !inputs)
        return INSPECTION_COLORS;
    return s->texture_enabled ? inputs : 0;
}

static void attach_inspection_depth(RecompRDPGles2 *s, const Surface *f, GLuint *depth) {
    s->gl.GenRenderbuffers(1, depth);
    s->gl.BindRenderbuffer(GL_RENDERBUFFER, *depth);
    s->gl.RenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24_OES, f->width, f->height);
    s->gl.FramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, *depth);
    if (s->gl.CheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        recomp_fail("GLES blend inspection framebuffer incomplete", f->address);
}

void recomp_gles2_prepare_inspection(RecompRDPGles2 *s, unsigned inputs) {
    Surface *f = s->surface;
    DiagnosticViews *v = &f->views;
    if (!v->inspect_fbo) {
        if (!inputs)
            return;
        s->gl.GenFramebuffers(1, &v->inspect_fbo);
        s->gl.BindFramebuffer(GL_FRAMEBUFFER, v->inspect_fbo);
        GLenum targets[4];
        for (unsigned i = 0; i < 4; i++) {
            targets[i] = GL_COLOR_ATTACHMENT0 + i;
            v->samples[i] = recomp_gles2_color_texture(s, f->width, f->height);
            s->gl.FramebufferTexture2D(GL_FRAMEBUFFER, targets[i], GL_TEXTURE_2D, v->samples[i], 0);
        }
        // The fourth attachment is categorical. Interpolating it creates phantom IDs.
        s->gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        s->gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        s->gl.DrawBuffers(4, targets);
        attach_inspection_depth(s, f, &v->inspect_z);
        const GLfloat empty[4] = {0};
        s->gl.Disable(GL_SCISSOR_TEST);
        s->gl.ClearBufferfv(GL_COLOR, 3, empty);

        // GLES3/WebGL2 only guarantee four draw buffers. Replay to a separate
        // target with matching depth history instead of requiring a fifth MRT.
        s->gl.GenFramebuffers(1, &v->equation_fbo);
        s->gl.BindFramebuffer(GL_FRAMEBUFFER, v->equation_fbo);
        for (unsigned i = 0; i < EQUATION_TEXTURES; i++) {
            v->equation_samples[i] = recomp_gles2_color_texture(s, f->width, f->height);
            s->gl.FramebufferTexture2D(GL_FRAMEBUFFER, targets[i], GL_TEXTURE_2D, v->equation_samples[i], 0);
        }
        s->gl.DrawBuffers(EQUATION_TEXTURES, targets);
        attach_inspection_depth(s, f, &v->equation_z);
        for (unsigned i = 0; i < EQUATION_TEXTURES; i++)
            s->gl.ClearBufferfv(GL_COLOR, i, empty);
        s->textures_dirty = true;
    }
    // Re-seed Z after a guest clear or a write through another color image.
    // Consecutive batches run identical depth tests and updates on the diagnostic targets.
    if (v->source_z != f->depth || v->depth_epoch != s->depth_epoch) {
        s->gl.Disable(GL_SCISSOR_TEST);
        s->gl.BindFramebuffer(GL_READ_FRAMEBUFFER_ANGLE, f->framebuffer);
        const GLuint targets[] = {v->inspect_fbo, v->equation_fbo};
        for (unsigned i = 0; i < SDL_arraysize(targets); i++) {
            s->gl.BindFramebuffer(GL_DRAW_FRAMEBUFFER_ANGLE, targets[i]);
            s->gl.BlitFramebuffer(0, 0, f->width, f->height, 0, 0, f->width, f->height, GL_DEPTH_BUFFER_BIT,
                                  GL_NEAREST);
        }
        s->gl.BindFramebuffer(GL_FRAMEBUFFER, f->framebuffer);
        v->source_z = f->depth;
        v->depth_epoch = s->depth_epoch;
    }
}

void recomp_gles2_inspection_material(RecompRDPGles2 *s, const Program *p, unsigned inputs, bool blended) {
    unsigned id = 0, alpha = (inputs >> 2) & ~inputs & 3;
    if (inputs) {
        unsigned tiles = (inputs | (inputs >> 2)) & 3;
        if (s->last_blend_program != p->id || memcmp(s->last_tiles, s->active_texture, sizeof(s->last_tiles))) {
            s->last_blend_program = p->id;
            memcpy(s->last_tiles, s->active_texture, sizeof(s->last_tiles));
            s->blend_serial = 1 + s->blend_serial % OWNER_SERIAL_MASK;
        }
        id = (tiles << OWNER_TILE_SHIFT) | (s->blend_serial << 10) | (alpha << 8) |
             (unsigned)(p - s->combiner_cache[1].programs);
    }
    s->gl.Uniform1i(p->inspection_id, (GLint)id);
    s->gl.Uniform1i(p->alpha_tiles, (GLint)alpha);
    s->gl.Uniform1i(p->inspection_blend, blended);
    s->gl.Uniform1i(p->inspection_colors, (inputs & INSPECTION_COLORS) != 0);
}

void recomp_gles2_inspect_batch(RecompRDPGles2 *s, const Program *p) {
    const DiagnosticViews *v = &s->surface->views;
    s->gl.BindFramebuffer(GL_FRAMEBUFFER, v->inspect_fbo);
    s->gl.Uniform1i(p->inspection, 1);
    s->gl.DrawArrays(GL_TRIANGLES, 0, (GLsizei)s->batch_count);
    s->gl.BindFramebuffer(GL_FRAMEBUFFER, v->equation_fbo);
    s->gl.Uniform1i(p->inspection, 2);
    s->gl.DrawArrays(GL_TRIANGLES, 0, (GLsizei)s->batch_count);
    s->gl.Uniform1i(p->inspection, 0);
    s->gl.BindFramebuffer(GL_FRAMEBUFFER, v->framebuffer);
}

static void init_overlay(RecompRDPGles2 *s) {
    const char *vs = "#version 300 es\nin vec4 position;in vec2 uv;out vec2 tc;"
                     "void main(){gl_Position=position;tc=uv;}";
    const char *fs =
        "#version 300 es\nprecision highp float;precision highp int;"
        "uniform highp sampler2D owners,image,scene;uniform int selected,requiredTiles;"
        "uniform bool aim,edges;uniform vec4 region;"
        "in vec2 tc;out vec4 ink;"
        "int at(vec2 p){if(any(lessThan(p,vec2(0)))||any(greaterThanEqual(p,vec2(1))))return 0;"
        "ivec3 b=ivec3(texture(owners,p).rgb*255.0+0.5);return b.r|(b.g<<8)|(b.b<<16);}"
        "void main(){if(selected==-3){ink=texture(image,tc);return;}if(selected<=0){vec2 offset=abs(tc-0.5)/fwidth(tc);"
        "if(aim && min(offset.x,offset.y)<1.0 && max(offset.x,offset.y)>2.0 && max(offset.x,offset.y)<6.0)"
        "{ink=vec4(1);return;}vec2 d=max(fwidth(tc),1.0/vec2(textureSize(owners,0)));int id=at(tc);"
        "int tiles=id&0xC00000;"
        "bool visible=requiredTiles<0?tiles==0:tiles!=0&&(tiles&requiredTiles)==requiredTiles;"
        "if(id==0||!visible){if(selected==0)discard;"
        "ink=vec4(requiredTiles<0?texture(scene,tc).rgb*0.32:vec3(0),1);return;}"
        "if(!edges||(at(tc+vec2(d.x,0))==id&&"
        "at(tc-vec2(d.x,0))==id&&at(tc+vec2(0,d.y))==id&&at(tc-vec2(0,d.y))==id)){"
        "if(selected==0)discard;ink=vec4(texture(image,tc).rgb,1);}"
        "else ink=selected==-2?vec4(1,0,1,1):vec4(0,1,1,1);}"
        "else{vec2 p=region.xy+(tc-0.5)*region.zw;"
        "ink=vec4(at(p)==selected?texture(image,p).rgb:vec3(0.06,0.085,0.12),1);}}";
    GLuint v = recomp_gles2_shader(s, GL_VERTEX_SHADER, vs), f = recomp_gles2_shader(s, GL_FRAGMENT_SHADER, fs);
    GLuint program = s->gl.CreateProgram();
    s->gl.AttachShader(program, v);
    s->gl.AttachShader(program, f);
    s->gl.BindAttribLocation(program, 0, "position");
    s->gl.BindAttribLocation(program, 2, "uv");
    s->gl.LinkProgram(program);
    s->gl.DeleteShader(v);
    s->gl.DeleteShader(f);
    GLint ok;
    s->gl.GetProgramiv(program, GL_LINK_STATUS, &ok);
    if (!ok)
        recomp_fail("GLES blend inspector display shader link failed", 0);
    s->inspect_display = program;
    s->gl.UseProgram(program);
    s->gl.Uniform1i(s->gl.GetUniformLocation(program, "owners"), 1);
    s->gl.Uniform1i(s->gl.GetUniformLocation(program, "image"), 0);
    s->gl.Uniform1i(s->gl.GetUniformLocation(program, "scene"), 2);
    s->inspect_selected = s->gl.GetUniformLocation(program, "selected");
    s->inspect_aim = s->gl.GetUniformLocation(program, "aim");
    s->inspect_edges = s->gl.GetUniformLocation(program, "edges");
    s->inspect_tiles = s->gl.GetUniformLocation(program, "requiredTiles");
    s->inspect_region = s->gl.GetUniformLocation(program, "region");
}

static void draw_equation_pixel(RecompRDPGles2 *s, const DiagnosticViews *v, const Program *p, GLuint target,
                                SDL_Rect panel, const float hover[2], int x, int y, bool colors_only) {
    const int margin = 4, gap = 10;
    const int available_width = panel.w - 2 * margin;
    const int title_space = 22 * SDL_clamp((panel.h + 150) / 300, 1, 3);
    const int available_height = panel.h - title_space - 2 * margin;
    if (available_width < 36 || available_height < 45)
        return;
    uint8_t values[EQUATION_TEXTURES][4] = {0};
    s->gl.BindFramebuffer(GL_READ_FRAMEBUFFER_ANGLE, v->equation_fbo);
    for (unsigned i = 0; i < EQUATION_TEXTURES; i++) {
        s->gl.ReadBuffer(GL_COLOR_ATTACHMENT0 + i);
        s->gl.ReadPixels(x, y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, values[i]);
    }
    const uint8_t *c0 = values[EQUATION_CYCLE0_RGB], *c1 = values[EQUATION_FINAL_RGB], *a = values[EQUATION_ALPHA];
    char text[sizeof(s->equation_pixel_text)];
    int used = snprintf(text, sizeof(text), "%s\n\n", p->equation);
    if (p->cycle == 1 && !colors_only)
        used += snprintf(text + used, sizeof(text) - (size_t)used, "C0 RGBA: %u %u %u %u\n", (unsigned)c0[0],
                         (unsigned)c0[1], (unsigned)c0[2], (unsigned)a[0]);
    if (colors_only) {
        static const char *const names[] = {"prim", "shade", "env"};
        static const char *const labels[] = {"PRIM", "SHADE", "ENV"};
        // Color-only draws reuse the texture sample targets for operand RGB.
        // The equation's cycle-0 RGB target carries their three alpha bytes.
        s->gl.BindFramebuffer(GL_READ_FRAMEBUFFER_ANGLE, v->inspect_fbo);
        for (unsigned i = 0; i < SDL_arraysize(names); i++) {
            if (!strstr(p->equation, names[i]))
                continue;
            uint8_t rgb[4] = {0};
            s->gl.ReadBuffer(GL_COLOR_ATTACHMENT0 + i);
            s->gl.ReadPixels(x, y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, rgb);
            used += snprintf(text + used, sizeof(text) - (size_t)used, "%s RGBA: %u %u %u %u\n", labels[i],
                             (unsigned)rgb[0], (unsigned)rgb[1], (unsigned)rgb[2], (unsigned)c0[i]);
        }
    }
    s->gl.BindFramebuffer(GL_FRAMEBUFFER, target);
    const char *final = p->cycle == 1 ? "C1 RGBA" : p->cycle == 0 ? "C0 RGBA" : "RGBA";
    snprintf(text + used, sizeof(text) - (size_t)used, "%s: %u %u %u %u (final)", final, (unsigned)c1[0],
             (unsigned)c1[1], (unsigned)c1[2], (unsigned)a[1]);
    Surface *label = &s->equation_pixel_label;
    if (strcmp(s->equation_pixel_text, text)) {
        if (!recomp_gles2_upload_label_alpha(s, label, text, (SDL_Color){231, 243, 246, 255}, 210))
            return;
        SDL_strlcpy(s->equation_pixel_text, text, sizeof(s->equation_pixel_text));
    }

    float scale = SDL_min(panel.h >= 480 ? 2.0f : 1.0f,
                          SDL_min((float)available_width / label->width, (float)available_height / label->height));
    int aim_x = (int)(hover[0] * panel.w), aim_y = (int)(hover[1] * panel.h);
    int w = (int)(label->width * scale), h = (int)(label->height * scale);
    int left = aim_x + gap, bottom = aim_y - h / 2;
    if (left + w > panel.w - margin)
        left = aim_x - gap - w;
    if (left < margin) {
        int below = aim_y - gap - margin, above = panel.h - title_space - margin - aim_y - gap;
        int space = SDL_max(below, above);
        if (space < 28)
            return;
        scale = SDL_min(scale, (float)space / label->height);
        w = (int)(label->width * scale);
        h = (int)(label->height * scale);
        left = SDL_clamp(aim_x - w / 2, margin, panel.w - margin - w);
        bottom = below >= h ? aim_y - gap - h : aim_y + gap;
    }
    bottom = SDL_clamp(bottom, margin, panel.h - title_space - margin - h);

    recomp_gles2_prepare_blit(s, target, (SDL_Rect){panel.x + left, panel.y + bottom, w, h});
    s->gl.UseProgram(s->inspect_display);
    s->gl.Uniform1i(s->inspect_selected, -3);
    s->gl.ActiveTexture(GL_TEXTURE0);
    s->gl.BindTexture(GL_TEXTURE_2D, label->texture);
    s->gl.Enable(GL_BLEND);
    s->gl.BlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    s->gl.DrawArrays(GL_TRIANGLES, 0, 6);
    s->gl.Disable(GL_BLEND);
}

void recomp_gles2_blend_overlay(RecompRDPGles2 *s, const Surface *f, GLuint target, SDL_Rect panel, RenderView view,
                                const float *hover, GLuint scene) {
    const DiagnosticViews *v = &f->views;
    bool colors_only = view == VIEW_COLOR_COMBINER;
    if (!v->inspect_fbo && !colors_only)
        return;
    if (!s->inspect_display)
        init_overlay(s);
    bool equation = view == VIEW_EQUATION || colors_only;
    // The caller has prepared the presentation quad and panel viewport.
    s->gl.UseProgram(s->inspect_display);
    unsigned needed = view == VIEW_TEXEL0 ? 1 : view == VIEW_TEXEL1 ? 2
                         : (view == VIEW_DUAL_RESULT || view == VIEW_TEXTURE_BLEND) ? 3
                                                                                  : 0;
    unsigned tile_mask = needed << OWNER_TILE_SHIFT;
    s->gl.Uniform1i(s->inspect_tiles, colors_only ? -1 : (GLint)tile_mask);
    s->gl.Uniform1i(s->inspect_selected, view == VIEW_TEXTURE_BLEND ? 0 : equation ? -2 : -1);
    s->gl.Uniform1i(s->inspect_aim, hover && recomp_sdl_input_mouse_captured(s->input));
    s->gl.Uniform1i(s->inspect_edges, view != VIEW_TEXEL0 && view != VIEW_TEXEL1);
    if (view >= VIEW_TEXEL0) {
        s->gl.ActiveTexture(GL_TEXTURE0);
        GLuint texture = equation ? v->equation_samples[EQUATION_FINAL_RGB] : v->samples[view - VIEW_TEXEL0];
        s->gl.BindTexture(GL_TEXTURE_2D, v->inspect_fbo ? texture : s->white);
    }
    s->gl.ActiveTexture(GL_TEXTURE2);
    s->gl.BindTexture(GL_TEXTURE_2D, colors_only && scene ? scene : s->white);
    s->gl.ActiveTexture(GL_TEXTURE1);
    // White decodes as a textured owner, so a frame without capture data
    // falls back to the dim scene everywhere in Color Combiner.
    s->gl.BindTexture(GL_TEXTURE_2D, v->inspect_fbo ? v->samples[3] : s->white);
    s->gl.DrawArrays(GL_TRIANGLES, 0, 6);
    if (!v->inspect_fbo || !hover || (!equation && view != VIEW_TEXTURE_BLEND))
        return;

    uint8_t rgba[4] = {0};
    int x_sample = SDL_clamp((int)(hover[0] * f->width), 0, (int)f->width - 1);
    int y_sample = SDL_clamp((int)(hover[1] * f->height), 0, (int)f->height - 1);
    s->gl.BindFramebuffer(GL_READ_FRAMEBUFFER_ANGLE, v->inspect_fbo);
    s->gl.ReadBuffer(GL_COLOR_ATTACHMENT3_EXT);
    s->gl.ReadPixels(x_sample, y_sample, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    s->gl.BindFramebuffer(GL_FRAMEBUFFER, target);
    unsigned id = rgba[0] | ((unsigned)rgba[1] << 8) | ((unsigned)rgba[2] << 16);
    bool has_tiles = (id >> OWNER_TILE_SHIFT) != 0;
    if (!id || has_tiles == colors_only || (id & tile_mask) != tile_mask || rgba[0] >= s->combiner_cache[1].count)
        return;
    Program *p = &s->combiner_cache[1].programs[rgba[0]];
    if (equation) {
        draw_equation_pixel(s, v, p, target, panel, hover, x_sample, y_sample, colors_only);
        return;
    }
    if (strcmp(s->hover_equation, p->equation)) {
        if (!recomp_gles2_upload_label(s, &s->equation_label, p->equation, (SDL_Color){231, 243, 246, 255}))
            return;
        SDL_strlcpy(s->hover_equation, p->equation, sizeof(s->hover_equation));
    }
    // Prefer the side opposite the pointer. All three crops use the same
    // source rectangle and owner so adjacent or occluding draws stay out.
    int scale = SDL_clamp(panel.h / 400, 1, 2);
    int margin = 4 * scale, gap = 2 * scale;
    int available = panel.w - 2 * margin;
    if (available < 36 || panel.h < 75)
        return;
    int eqw = SDL_min((int)s->equation_label.width * scale, available);
    int eqh = (int)s->equation_label.height * eqw / (int)s->equation_label.width;
    static char names[][16] = {"TEXEL0", "TEXEL1", "Result", "TEXEL0.a", "TEXEL1.a"};
    unsigned alpha = (id >> 8) & 3;
    Surface *labels[3];
    for (unsigned i = 0; i < 3; i++) {
        unsigned n = i + ((alpha & (1u << i)) ? 3 : 0);
        labels[i] = &s->preview_labels[n];
        if (!labels[i]->texture && !recomp_gles2_upload_label(s, labels[i], names[n], (SDL_Color){175, 245, 246, 255}))
            return;
    }

    int caption = (int)labels[0]->height * scale;
    int side = SDL_min(84 * scale, SDL_min((available - 2 * gap) / 3, panel.h / 2 - eqh / 2 - caption / 2));
    if (side < 8)
        return;
    int width = SDL_max(eqw, 3 * side + 2 * gap), height = side + caption + eqh;
    int x = panel.x + (hover[0] < 0.5f ? panel.w - width - margin : margin);
    int title_space = 22 * SDL_clamp((panel.h + 150) / 300, 1, 3);
    int y = panel.y + (hover[1] < 0.5f ? SDL_max(margin, panel.h - height - title_space - margin) : margin);
    const float crop[] = {hover[0], hover[1], 48.0f * s->render_scale / f->width, 48.0f * s->render_scale / f->height};
    s->gl.Uniform1i(s->inspect_selected, (GLint)id);
    s->gl.Uniform4fv(s->inspect_region, 1, crop);
    s->gl.ActiveTexture(GL_TEXTURE0);
    for (unsigned i = 0; i < 3; i++) {
        s->gl.BindTexture(GL_TEXTURE_2D, v->samples[i]);
        s->gl.Viewport(x + (int)i * (side + gap), y + eqh, side, side);
        s->gl.DrawArrays(GL_TRIANGLES, 0, 6);
    }
    for (unsigned i = 0; i < 3; i++)
        recomp_gles2_blit_texture(s, labels[i], labels[i]->texture, target, x + (int)i * (side + gap), y + eqh + side,
                                  SDL_min((int)labels[i]->width * scale, side), caption, false);
    recomp_gles2_blit_texture(s, &s->equation_label, s->equation_label.texture, target, x, y, eqw, eqh, false);
}
