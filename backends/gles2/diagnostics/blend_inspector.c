#include "gles2/internal.h"
#include <stdio.h>

/* A second set of four ES3 attachments stores the two sampled tiles, unlit result
 * and owner of each visible fragment. Using screen-space samples also preserves
 * the game's UV mapping, animated tiles and replacement texture filtering. */
void recomp_gles2_destroy_inspection(RecompRDPGles2 *s, DiagnosticViews *v) {
    if (!v->inspect_fbo)
        return;
    s->gl.DeleteFramebuffers(1, &v->inspect_fbo);
    s->gl.DeleteTextures(4, v->samples);
    s->gl.DeleteRenderbuffers(1, &v->inspect_z);
    v->inspect_fbo = v->inspect_z = v->source_z = 0;
}

unsigned recomp_gles2_inspection_inputs(const RecompRDPGles2 *s, const Program *p) {
    unsigned inputs = p->blend_inputs;
    if ((s->other_low & 3) && (s->blend_color & 255))
        inputs |= p->compare_inputs;
    return s->texture_enabled && ((inputs | (inputs >> 2)) & 3) == 3 ? inputs : 0;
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
        s->gl.GenRenderbuffers(1, &v->inspect_z);
        s->gl.BindRenderbuffer(GL_RENDERBUFFER, v->inspect_z);
        s->gl.RenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24_OES, f->width, f->height);
        s->gl.FramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, v->inspect_z);
        s->gl.DrawBuffers(4, targets);
        if (s->gl.CheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
            recomp_fail("GLES blend inspection framebuffer incomplete", f->address);
        const GLfloat empty[4] = {0};
        s->gl.Disable(GL_SCISSOR_TEST);
        s->gl.ClearBufferfv(GL_COLOR, 3, empty);
        s->textures_dirty = true;
    }
    // Re-seed Z after a guest clear or a write through another color image.
    // Consecutive batches run identical depth tests and updates on both targets.
    if (v->source_z != f->depth || v->depth_epoch != s->depth_epoch) {
        s->gl.Disable(GL_SCISSOR_TEST);
        s->gl.BindFramebuffer(GL_FRAMEBUFFER, v->inspect_fbo);
        s->gl.BindFramebuffer(GL_READ_FRAMEBUFFER_ANGLE, f->framebuffer);
        s->gl.BlitFramebuffer(0, 0, f->width, f->height, 0, 0, f->width, f->height, GL_DEPTH_BUFFER_BIT, GL_NEAREST);
        s->gl.BindFramebuffer(GL_FRAMEBUFFER, f->framebuffer);
        v->source_z = f->depth;
        v->depth_epoch = s->depth_epoch;
    }
}

void recomp_gles2_inspection_material(RecompRDPGles2 *s, const Program *p, unsigned inputs, bool blended) {
    unsigned id = 0, alpha = (inputs >> 2) & ~inputs & 3;
    if (inputs) {
        if (s->last_blend_program != p->id || memcmp(s->last_tiles, s->active_texture, sizeof(s->last_tiles))) {
            s->last_blend_program = p->id;
            memcpy(s->last_tiles, s->active_texture, sizeof(s->last_tiles));
            s->blend_serial = 1 + s->blend_serial % 16383;
        }
        id = (s->blend_serial << 10) | (alpha << 8) | (unsigned)(p - s->combiner_cache[1].programs);
    }
    s->gl.Uniform1i(p->inspection_id, (GLint)id);
    s->gl.Uniform1i(p->alpha_tiles, (GLint)alpha);
    s->gl.Uniform1i(p->inspection_blend, blended);
}

void recomp_gles2_inspect_batch(RecompRDPGles2 *s, const Program *p) {
    s->gl.BindFramebuffer(GL_FRAMEBUFFER, s->surface->views.inspect_fbo);
    s->gl.Uniform1i(p->inspection, 1);
    s->gl.DrawArrays(GL_TRIANGLES, 0, (GLsizei)s->batch_count);
    s->gl.Uniform1i(p->inspection, 0);
    s->gl.BindFramebuffer(GL_FRAMEBUFFER, s->surface->views.framebuffer);
}

static void init_overlay(RecompRDPGles2 *s) {
    const char *vs = "#version 300 es\nin vec4 position;in vec2 uv;out vec2 tc;"
                     "void main(){gl_Position=position;tc=uv;}";
    const char *fs =
        "#version 300 es\nprecision highp float;precision highp int;"
        "uniform highp sampler2D owners,image;uniform int selected;uniform bool aim,edges;uniform vec4 region;"
        "in vec2 tc;out vec4 ink;"
        "int at(vec2 p){if(any(lessThan(p,vec2(0)))||any(greaterThanEqual(p,vec2(1))))return 0;"
        "ivec3 b=ivec3(texture(owners,p).rgb*255.0+0.5);return b.r|(b.g<<8)|(b.b<<16);}"
        "void main(){if(selected<=0){vec2 offset=abs(tc-0.5)/fwidth(tc);"
        "if(aim && min(offset.x,offset.y)<1.0 && max(offset.x,offset.y)>2.0 && max(offset.x,offset.y)<6.0)"
        "{ink=vec4(1);return;}vec2 d=max(fwidth(tc),1.0/vec2(textureSize(owners,0)));int id=at(tc);"
        "if(id==0){if(selected==0)discard;ink=vec4(0,0,0,1);return;}if(!edges||(at(tc+vec2(d.x,0))==id&&"
        "at(tc-vec2(d.x,0))==id&&at(tc+vec2(0,d.y))==id&&at(tc-vec2(0,d.y))==id)){"
        "if(selected==0)discard;ink=vec4(selected==-2?vec3(0.13,0.24,0."
        "27):texture(image,tc).rgb,1);}"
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
    s->inspect_selected = s->gl.GetUniformLocation(program, "selected");
    s->inspect_aim = s->gl.GetUniformLocation(program, "aim");
    s->inspect_edges = s->gl.GetUniformLocation(program, "edges");
    s->inspect_region = s->gl.GetUniformLocation(program, "region");
}

void recomp_gles2_blend_overlay(RecompRDPGles2 *s, const Surface *f, GLuint target, SDL_Rect panel, RenderView view,
                                const float *hover) {
    const DiagnosticViews *v = &f->views;
    if (!v->inspect_fbo)
        return;
    if (!s->inspect_display)
        init_overlay(s);
    // The caller has prepared the presentation quad and panel viewport.
    s->gl.UseProgram(s->inspect_display);
    s->gl.Uniform1i(s->inspect_selected, view == VIEW_TEXTURE_BLEND ? 0 : view == VIEW_EQUATION ? -2 : -1);
    s->gl.Uniform1i(s->inspect_aim, hover && recomp_sdl_input_mouse_captured(s->input));
    s->gl.Uniform1i(s->inspect_edges, view != VIEW_TEXEL0 && view != VIEW_TEXEL1);
    if (view >= VIEW_TEXEL0) {
        s->gl.ActiveTexture(GL_TEXTURE0);
        s->gl.BindTexture(GL_TEXTURE_2D, v->samples[SDL_min(view - VIEW_TEXEL0, 2)]);
    }
    s->gl.ActiveTexture(GL_TEXTURE1);
    s->gl.BindTexture(GL_TEXTURE_2D, v->samples[3]);
    s->gl.DrawArrays(GL_TRIANGLES, 0, 6);
    if (!hover || (view != VIEW_EQUATION && view != VIEW_TEXTURE_BLEND))
        return;

    uint8_t rgba[4] = {0};
    s->gl.BindFramebuffer(GL_READ_FRAMEBUFFER_ANGLE, v->inspect_fbo);
    s->gl.ReadBuffer(GL_COLOR_ATTACHMENT3_EXT);
    s->gl.ReadPixels((int)(hover[0] * f->width), (int)(hover[1] * f->height), 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    s->gl.BindFramebuffer(GL_FRAMEBUFFER, target);
    unsigned id = rgba[0] | ((unsigned)rgba[1] << 8) | ((unsigned)rgba[2] << 16);
    if (!id || rgba[0] >= s->combiner_cache[1].count)
        return;
    Program *p = &s->combiner_cache[1].programs[rgba[0]];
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
    if (view == VIEW_EQUATION) {
        recomp_gles2_blit_texture(s, &s->equation_label, s->equation_label.texture, target, panel.x + margin,
                                  panel.y + margin, eqw, eqh, false);
        return;
    }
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
