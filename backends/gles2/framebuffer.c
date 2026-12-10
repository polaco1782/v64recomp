#include "internal.h"
#include <stb_easy_font.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

GLuint recomp_gles2_color_texture(RecompRDPGles2 *s, unsigned width, unsigned height) {
    GLuint texture;
    s->gl.GenTextures(1, &texture);
    s->gl.BindTexture(GL_TEXTURE_2D, texture);
    s->gl.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, (GLsizei)width, (GLsizei)height, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    s->gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    s->gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    s->gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    s->gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    return texture;
}

void recomp_gles2_create_surface(RecompRDPGles2 *s, Surface *f, unsigned width, unsigned height) {
    f->valid = true;
    f->width = width;
    f->height = height;
    f->texture = recomp_gles2_color_texture(s, width, height);
    s->gl.GenFramebuffers(1, &f->framebuffer);
    s->gl.BindFramebuffer(GL_FRAMEBUFFER, f->framebuffer);
    s->gl.FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, f->texture, 0);
    if (s->gl.CheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        recomp_fail("GLES2 framebuffer incomplete", f->address);
    s->gl.Disable(GL_SCISSOR_TEST);
    s->gl.DepthMask(GL_TRUE);
    s->gl.ClearColor(0, 0, 0, 1);
    s->gl.Clear(GL_COLOR_BUFFER_BIT);
    s->textures_dirty = true;
}

void recomp_gles2_destroy_surface(RecompRDPGles2 *s, Surface *f) {
    if (!f->valid)
        return;
#ifndef __EMSCRIPTEN__
    if (f->pick_texture)
        s->gl.DeleteTextures(1, &f->pick_texture);
#endif
    recomp_gles2_destroy_views(s, f);
    if (s->last_display == f)
        s->last_display = NULL;
    if (f->reflection_texture)
        s->gl.DeleteTextures(1, &f->reflection_texture);
    if (f->scene_depth)
        s->gl.DeleteTextures(1, &f->scene_depth);
    s->gl.DeleteTextures(1, &f->texture);
    s->gl.DeleteFramebuffers(1, &f->framebuffer);
    *f = (Surface){0};
}

static Surface *surface(RecompRDPGles2 *s, uint32_t address) {
    Surface *f = NULL;
    for (unsigned i = 0; i < 8; i++)
        if (s->surfaces[i].valid && s->surfaces[i].address == address) {
            f = &s->surfaces[i];
            if (f->width == s->width * s->render_scale && f->height == s->height * s->render_scale)
                return f;
            recomp_gles2_destroy_surface(s, f);
            break;
        }
    for (unsigned i = 0; i < 8; i++)
        if (!s->surfaces[i].valid) {
            f = &s->surfaces[i];
            break;
        }
    if (!f)
        recomp_fail("GLES2 framebuffer cache exhausted", address);
    f->address = address;
    recomp_gles2_create_surface(s, f, s->width * s->render_scale, s->height * s->render_scale);
    return f;
}

/* N64 color images can rotate while retaining the same physical Z image.
 * Keep depth storage independent of color FBO ownership and task boundaries. */
DepthSurface *recomp_gles2_depth_surface(RecompRDPGles2 *s, unsigned width, unsigned height) {
    DepthSurface *available = NULL;
    for (unsigned i = 0; i < 16; i++) {
        DepthSurface *depth = &s->depths[i];
        if (depth->buffer && depth->address == s->depth_address && depth->width == width && depth->height == height)
            return depth;
        if (!depth->buffer) {
            if (!available)
                available = depth;
            continue;
        }
        bool attached = false;
        for (unsigned j = 0; j < 8; j++)
            attached |= s->surfaces[j].valid && s->surfaces[j].depth == depth->buffer;
        if (!available && !attached && !depth->clear)
            available = depth;
    }
    if (!available)
        recomp_fail("GLES2 depth-image cache exhausted", s->depth_address);
    if (available->buffer)
        s->gl.DeleteRenderbuffers(1, &available->buffer);
    if (available->wire_buffer)
        s->gl.DeleteRenderbuffers(1, &available->wire_buffer);
    *available = (DepthSurface){.address = s->depth_address, .width = width, .height = height, .clear = true};
    s->gl.GenRenderbuffers(1, &available->buffer);
    s->gl.BindRenderbuffer(GL_RENDERBUFFER, available->buffer);
    s->gl.RenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24_OES, (GLsizei)width, (GLsizei)height);
    return available;
}

void recomp_gles2_bind_scene_depth(RecompRDPGles2 *s, Surface *f) {
    if (!f->scene_depth) {
        // Pair visible depth with its color image. Games rotate color buffers
        // while sharing one hardware Z image, and draw HUDs without writing Z.
        GLuint *texture = &f->scene_depth;
        s->gl.GenTextures(1, texture);
        s->gl.BindTexture(GL_TEXTURE_2D, *texture);
        s->gl.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, f->width, f->height, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        s->gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        s->gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        s->gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        s->gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        const GLenum attachments[] = {GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1_EXT};
        s->gl.FramebufferTexture2D(GL_FRAMEBUFFER, attachments[1], GL_TEXTURE_2D, *texture, 0);
        s->gl.DrawBuffers(2, attachments);
        if (s->gl.CheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
            recomp_fail("GLES scene depth target incomplete", s->color_address);
        s->gl.Disable(GL_SCISSOR_TEST);
        const GLfloat empty[4] = {0, 0, 0, 1};
        s->gl.ClearBufferfv(GL_COLOR, 1, empty);
        s->textures_dirty = true;
    }
}

void recomp_gles2_bind_surface(RecompRDPGles2 *s) {
    s->surface = surface(s, s->color_address);
    s->gl.BindFramebuffer(GL_FRAMEBUFFER, s->surface->framebuffer);
    if (s->screen_effects && s->color_siz >= 2)
        recomp_gles2_bind_scene_depth(s, s->surface);
#ifndef __EMSCRIPTEN__
    if (s->editor && s->color_siz >= 2)
        recomp_gles2_pick_attach(s, s->surface);
#endif
    DepthSurface *depth = recomp_gles2_depth_surface(s, s->surface->width, s->surface->height);
    if (s->surface->depth != depth->buffer) {
        s->surface->depth = depth->buffer;
        s->gl.FramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, depth->buffer);
        if (s->gl.CheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
            recomp_fail("GLES2 depth attachment incomplete", s->depth_address);
    }
    if (depth->clear) {
        s->gl.Disable(GL_SCISSOR_TEST);
        s->gl.DepthMask(GL_TRUE);
        s->gl.Clear(GL_DEPTH_BUFFER_BIT);
        if (s->interpolation) {
            Surface *mid = &s->midpoints[s->surface - s->surfaces];
            if (mid->valid) {
                s->gl.BindFramebuffer(GL_FRAMEBUFFER, mid->framebuffer);
                s->gl.Clear(GL_DEPTH_BUFFER_BIT);
                s->gl.BindFramebuffer(GL_FRAMEBUFFER, s->surface->framebuffer);
            }
        }
        s->depth_epoch++;
        depth->clear = false;
        depth->wire_clear = true;
    }
}

void recomp_rdp_gles2_set_torch_source(RecompRDPGles2 *s, RecompTorchSource source) {
    s->torch_source = source;
}

void recomp_rdp_gles2_set_level_reflections(RecompRDPGles2 *s, RecompReflectionSource source) {
    s->reflection_source = source;
}

void recomp_gles2_store_reflection(RecompRDPGles2 *s, Surface *f) {
    const RecompLevelReflection *image = s->task_reflection;
    if (!image) {
        f->reflection_serial = 0;
        return;
    }
    if (f->reflection_serial == image->serial)
        return;
    s->gl.ActiveTexture(GL_TEXTURE2);
    if (!f->reflection_texture) {
        s->gl.GenTextures(1, &f->reflection_texture);
        s->gl.BindTexture(GL_TEXTURE_2D, f->reflection_texture);
        s->gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        s->gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        s->gl.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F_EXT, RECOMP_REFLECTION_WIDTH, RECOMP_REFLECTION_HEIGHT, 0,
                         GL_RGBA, GL_FLOAT, image->rgba);
    } else {
        s->gl.BindTexture(GL_TEXTURE_2D, f->reflection_texture);
        s->gl.TexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, RECOMP_REFLECTION_WIDTH, RECOMP_REFLECTION_HEIGHT, GL_RGBA,
                            GL_FLOAT, image->rgba);
    }
    f->reflection_serial = image->serial;
    s->gl.ActiveTexture(GL_TEXTURE1);
}

void recomp_gles2_prepare_blit(RecompRDPGles2 *s, GLuint framebuffer, SDL_Rect viewport) {
    s->gl.BindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    s->gl.Disable(GL_SCISSOR_TEST);
    s->gl.Disable(GL_DEPTH_TEST);
    s->gl.Disable(GL_BLEND);
    s->gl.Disable(GL_CULL_FACE);
    s->gl.Viewport(viewport.x, viewport.y, viewport.w, viewport.h);
    Vertex q[6] = {0};
    const float xy[6][2] = {{-1, -1}, {1, -1}, {1, 1}, {-1, -1}, {1, 1}, {-1, 1}};
    for (unsigned i = 0; i < 6; i++) {
        q[i].position[0] = xy[i][0];
        q[i].position[1] = xy[i][1];
        q[i].position[3] = 1;
        q[i].uv[0] = (xy[i][0] + 1) / 2;
        q[i].uv[1] = (xy[i][1] + 1) / 2;
    }
    s->gl.BindBuffer(GL_ARRAY_BUFFER, s->buffer);
    s->gl.BufferData(GL_ARRAY_BUFFER, sizeof(q), q, GL_STREAM_DRAW);
    s->gl.EnableVertexAttribArray(0);
    s->gl.EnableVertexAttribArray(2);
    s->gl.VertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, sizeof(Vertex), (void *)offsetof(Vertex, position));
    s->gl.VertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, sizeof(Vertex), (void *)offsetof(Vertex, uv));
    s->textures_dirty = true;
}

/* VI_CTRL AA_MODE 3 bypasses both antialiasing and pixel resampling. A
 * software framebuffer in this mode already contains the final pixel art. */
static bool point_scanout(const RecompRDPGles2 *s, const Surface *source) {
    return source == &s->cpu_image && (s->present_vi.status & 0x300u) == 0x300u;
}

void recomp_gles2_blit_texture(RecompRDPGles2 *s, const Surface *source, GLuint texture, GLuint framebuffer, int x,
                               int y, int width, int height, bool color_correct) {
    recomp_gles2_prepare_blit(s, framebuffer, (SDL_Rect){x, y, width, height});
    s->gl.UseProgram(s->blit);
    if (s->screen_effects) {
        bool show = color_correct && source->scene_depth;
        s->gl.ActiveTexture(GL_TEXTURE1);
        s->gl.BindTexture(GL_TEXTURE_2D, show ? source->scene_depth : s->white);
        bool level = show && source->reflection_serial;
        s->gl.ActiveTexture(GL_TEXTURE2);
        s->gl.BindTexture(GL_TEXTURE_2D, level ? source->reflection_texture : s->white);
        s->gl.Uniform1i(s->blit_level_reflections, level);
        s->gl.Uniform1i(s->blit_reflections, show && s->show_reflections);
        unsigned count = show && s->show_torches ? source->lights.count : 0;
        s->gl.Uniform1i(s->blit_count, count);
        if (count) {
            s->gl.Uniform1i(s->blit_torch_shadows, s->show_torch_shadows);
            unsigned capsules = s->show_torch_shadows ? source->lights.capsule_count : 0;
            s->gl.Uniform1i(s->blit_capsule_count, capsules);
            if (capsules) {
                s->gl.Uniform1f(s->blit_player_min_depth, source->lights.player_min_depth);
                s->gl.Uniform4fv(s->blit_capsule_start, capsules, &source->lights.capsule_start[0][0]);
                s->gl.Uniform4fv(s->blit_capsule_end, capsules, &source->lights.capsule_end[0][0]);
            }
            s->gl.Uniform4fv(s->blit_camera, 1, source->lights.camera);
            s->gl.Uniform4fv(s->blit_centers, count, &source->lights.centers[0][0]);
            s->gl.Uniform4fv(s->blit_colors, count, &source->lights.colors[0][0]);
        }
        s->gl.Uniform1i(s->blit_occlusion, show && s->show_occlusion);
    }
    s->gl.Uniform1f(s->blit_gamma, color_correct ? s->color_gamma : 1.0f);
    s->gl.Uniform1f(s->blit_aa, color_correct && s->antialias && !point_scanout(s, source) ? 1.0f : 0.0f);
    s->gl.Uniform2f(s->blit_pixel, 1.0f / (float)source->width, 1.0f / (float)source->height);
    s->gl.ActiveTexture(GL_TEXTURE0);
    s->gl.BindTexture(GL_TEXTURE_2D, texture);
    s->gl.Uniform1i(s->gl.GetUniformLocation(s->blit, "image"), 0);
    s->gl.DrawArrays(GL_TRIANGLES, 0, 6);
}

/* Seed partial I8 draws from RAM. Fill mode repeats the four guest-order
 * bytes in the fill register at their absolute framebuffer byte positions. */
void recomp_gles2_upload_i8(RecompRDPGles2 *s, unsigned x0, unsigned y0, unsigned x1, unsigned y1, bool fill) {
    if (x1 > s->width)
        x1 = s->width;
    if (y1 > s->height)
        y1 = s->height;
    if (x0 >= x1 || y0 >= y1)
        return;
    uint32_t base = span(s, s->color_address, (size_t)s->width * s->height);
    unsigned scale = s->render_scale, width = (x1 - x0) * scale, height = (y1 - y0) * scale;
    size_t stride = (size_t)width * 4;
    uint8_t *pixels = malloc(stride * height);
    if (!pixels)
        recomp_fail("GLES2 intensity upload allocation failed", base);
    for (unsigned y = y0; y < y1; ++y) {
        uint8_t *row = pixels + (y1 - 1 - y) * scale * stride;
        for (unsigned x = x0; x < x1; ++x) {
            uint32_t offset = base + y * s->width + x;
            uint8_t value = fill ? (uint8_t)(s->fill_color >> (24 - (offset & 3) * 8)) : (uint8_t)load(s, offset, 1);
            memset(row + (x - x0) * scale * 4, value, scale * 4);
        }
        for (unsigned i = 1; i < scale; ++i)
            memcpy(row + i * stride, row, stride);
    }
    if (s->surface->scene_depth
#ifndef __EMSCRIPTEN__
        || s->surface->pick_texture
#endif
    ) {
        /* A color address can also be reused for a CPU-backed intensity image. */
        s->gl.Enable(GL_SCISSOR_TEST);
        s->gl.Scissor((GLint)(x0 * scale), (GLint)((s->height - y1) * scale), (GLsizei)width, (GLsizei)height);
        const GLfloat empty[4] = {0, 0, 0, 1};
        if (s->surface->scene_depth)
            s->gl.ClearBufferfv(GL_COLOR, 1, empty);
#ifndef __EMSCRIPTEN__
        recomp_gles2_pick_clear(s, s->surface);
#endif
    }
    s->gl.BindTexture(GL_TEXTURE_2D, s->surface->texture);
    s->gl.TexSubImage2D(GL_TEXTURE_2D, 0, (GLint)(x0 * scale), (GLint)((s->height - y1) * scale), (GLsizei)width,
                        (GLsizei)height, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    s->textures_dirty = true;
    free(pixels);
}

void recomp_gles2_readback_color(RecompRDPGles2 *s) {
    unsigned width = s->surface->width / s->render_scale, height = s->surface->height / s->render_scale;
    size_t pixels_count = (size_t)width * height;
    uint8_t *pixels = malloc(pixels_count * 4);
    if (!pixels)
        recomp_fail("GLES2 color readback allocation failed", s->color_address);
    unsigned bpp = 1u << (s->color_siz - 1);
    uint32_t target = recomp_physical_address(s->rt, s->color_address, pixels_count * bpp);
    if (target & (bpp - 1))
        recomp_fail("unaligned GLES2 color image", s->color_address);
    if (s->render_scale > 1) {
        if (s->readback.valid && (s->readback.width != width || s->readback.height != height))
            recomp_gles2_destroy_surface(s, &s->readback);
        if (!s->readback.valid)
            recomp_gles2_create_surface(s, &s->readback, width, height);
        /* Resolve at native resolution before packing pixels into guest RAM. */
        recomp_gles2_blit_texture(s, s->surface, s->surface->texture, s->readback.framebuffer, 0, 0, (int)width,
                                  (int)height, false);
    }
    s->gl.PixelStorei(GL_PACK_ALIGNMENT, 1);
    s->gl.ReadPixels(0, 0, (GLsizei)width, (GLsizei)height, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    for (unsigned y = 0; y < height; y++)
        for (unsigned x = 0; x < width; x++) {
            const uint8_t *p = pixels + ((size_t)(height - y - 1) * width + x) * 4;
            uint32_t offset = target + (y * width + x) * bpp;
            /* On 8-bit color targets the RDP stores red at even byte addresses and
             * green at odd addresses. Preserve the guest byte lanes when packing
             * the image, including partial words. */
            if (bpp == 1) {
                recomp_ram_store8(s->draw_ram, offset, p[offset & 1]);
            } else if (bpp == 2) {
                uint16_t value = (uint16_t)((p[0] >> 3) << 11 | (p[1] >> 3) << 6 | (p[2] >> 3) << 1 | (p[3] >= 128));
                recomp_ram_store16(s->draw_ram, offset, value);
            } else {
                uint32_t value = (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
                recomp_ram_store32(s->draw_ram, offset, value);
            }
        }
    recomp_gles2_record_color(s, target, pixels_count * bpp);
#ifndef __EMSCRIPTEN__
    if (s->color_dirty)
        s->surface->frame_revision = ++s->frame_revision;
#endif
    s->color_dirty = false;
    free(pixels);
    s->gl.BindFramebuffer(GL_FRAMEBUFFER, s->surface->framebuffer);
}

void recomp_rdp_gles2_set_framebuffer(RecompRDPGles2 *s, uint32_t address, const RecompViRegisters *vi) {
    recomp_gles2_require_owner(s);
    s->present_vi = vi ? *vi : (RecompViRegisters){0};
    if (!vi || (vi->status & 3) < 2)
        return;
    s->present_address = address;
    if (!s->gamma_overridden) {
        /* Apply gamma correction when requested by VI. */
        s->color_gamma = (vi->status & 0x08u) ? 1.0f / 2.2f : 1.0f;
    }
}

void recomp_rdp_gles2_set_ram_scanout(RecompRDPGles2 *s) {
    recomp_gles2_destroy_interpolation(s);
    s->last_display = NULL;
    s->ram_scanout = true;
}

void recomp_rdp_gles2_set_framebuffer_sizes(RecompRDPGles2 *s, const RecompFramebufferSize *sizes, size_t count) {
    recomp_gles2_require_owner(s);
    if (s->started || !sizes || !count || count > 16)
        recomp_fail("configure GLES2 framebuffer extents before drawing", 0);
    for (size_t i = 0; i < count; i++) {
        if (!sizes[i].width || sizes[i].width > 1024 || !sizes[i].height || sizes[i].height > 1024)
            recomp_fail("invalid GLES2 framebuffer extent", (uint32_t)i);
        for (size_t j = 0; j < i; j++)
            if (sizes[j].width == sizes[i].width)
                recomp_fail("ambiguous GLES2 framebuffer width", sizes[i].width);
    }
    s->framebuffer_sizes = sizes;
    s->framebuffer_size_count = count;
}

static Surface *display_image(RecompRDPGles2 *s) {
    RecompViState state = recomp_vi_state(s->rt);
    for (unsigned i = 0; i < 8; i++)
        if (!s->ram_scanout && !state.black && s->present_address && s->surfaces[i].valid &&
            s->surfaces[i].address == s->present_address)
            return &s->surfaces[i];
    /* Loading screens and software video may be drawn directly into RDRAM.
     * Prefer the game's known extent when its width matches the VI mode. */
    RecompViRegisters vi = s->present_vi;
    bool visible = !state.black && s->present_address && (vi.status & 3) >= 2;
    unsigned width = s->width, height = s->height;
    if (visible) {
        height = 0;
        width = vi.width;
        for (size_t i = 0; i < s->framebuffer_size_count; i++)
            if (s->framebuffer_sizes[i].width == width)
                height = s->framebuffer_sizes[i].height;
        /* Before the first RDP color image, the SDK may already be displaying
         * a CPU framebuffer. VI vertical start and end are in half-lines. */
        if (!height) {
            unsigned start = (vi.v_start >> 16) & 1023, end = vi.v_start & 1023;
            if (end > start)
                height = ((end - start) * (vi.y_scale & 4095) + 2047) / 2048;
        }
        if (!width || width > 1024 || !height || height > 1024)
            recomp_fail("invalid GLES2 VI framebuffer extent", width);
    }
    Surface *image = &s->cpu_image;
    if (image->valid && (image->width != width || image->height != height))
        recomp_gles2_destroy_surface(s, image);
    if (!image->valid)
        recomp_gles2_create_surface(s, image, width, height);
    if (!visible) {
#ifndef __EMSCRIPTEN__
        image->frame_revision = 0;
#endif
        s->gl.BindFramebuffer(GL_FRAMEBUFFER, image->framebuffer);
        s->gl.Disable(GL_SCISSOR_TEST);
        s->gl.ClearColor(0, 0, 0, 1);
        s->gl.Clear(GL_COLOR_BUFFER_BIT);
        return image;
    }
    unsigned bpp = (vi.status & 3) == 3 ? 4 : 2;
    size_t count = (size_t)width * height;
    uint32_t address = recomp_physical_address(s->rt, s->present_address, count * bpp);
    uint8_t *pixels = malloc(count * 4);
    if (!pixels)
        recomp_fail("GLES2 CPU framebuffer allocation failed", address);
    for (unsigned y = 0; y < height; y++)
        for (unsigned x = 0; x < width; x++) {
            uint32_t src = address + (y * width + x) * bpp;
            uint8_t *dst = pixels + ((size_t)(height - y - 1) * width + x) * 4;
            if (bpp == 2)
                pixel16(load(s, src, 2), dst, false);
            else
                for (unsigned i = 0; i < 4; i++)
                    dst[i] = (uint8_t)load(s, src + i, 1);
        }
    s->gl.ActiveTexture(GL_TEXTURE0);
    s->gl.BindTexture(GL_TEXTURE_2D, image->texture);
    GLint filter = point_scanout(s, image) ? GL_NEAREST : GL_LINEAR;
    s->gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
    s->gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
    s->gl.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, (GLsizei)width, (GLsizei)height, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    s->textures_dirty = true;
#ifndef __EMSCRIPTEN__
    if (!image->frame_revision || memcmp(s->cpu_frame_pixels, pixels, count * 4)) {
        image->frame_revision = ++s->frame_revision;
        free(s->cpu_frame_pixels);
        s->cpu_frame_pixels = pixels;
        return image;
    }
#endif
    free(pixels);
    return image;
}

void recomp_gles2_drawable_size(RecompRDPGles2 *s, int *width, int *height) {
#ifdef __EMSCRIPTEN__
    SDL_GetWindowSize(s->window, width, height);
#else
    SDL_GL_GetDrawableSize(s->window, width, height);
#endif
}

static void fit_aspect(int width, int height, double aspect, int *w, int *h) {
    *w = width;
    *h = height;
    if (width < height * aspect)
        *h = (int)(width / aspect + 0.5);
    else
        *w = (int)(height * aspect + 0.5);
}

/* GL viewport and mouse picking use the same letterbox and drawable size. */
SDL_Rect recomp_gles2_display_rect(RecompRDPGles2 *s, const Surface *image, int width, int height) {
    const double aspect =
        image != &s->cpu_image && s->presentation_aspect > 4.0f / 3 ? s->presentation_aspect : 4.0 / 3;
    int w, h;
    fit_aspect(width, height, aspect, &w, &h);
    return (SDL_Rect){(width - w) / 2, (height - h) / 2, w, h};
}

bool recomp_gles2_upload_label_alpha(RecompRDPGles2 *s, Surface *label, char *text, SDL_Color color,
                                      uint8_t background_alpha) {
    enum { status_padding = 5 };

    int status_height = stb_easy_font_height(text) + 6;

    int width = stb_easy_font_width(text) + 2 * status_padding;
    SDL_Surface *bitmap = SDL_CreateRGBSurfaceWithFormat(0, width, status_height, 32, SDL_PIXELFORMAT_RGBA32);
    if (!bitmap)
        return false;

    SDL_FillRect(bitmap, NULL, SDL_MapRGBA(bitmap->format, 16, 22, 32, background_alpha));
    Uint32 ink = SDL_MapRGBA(bitmap->format, color.r, color.g, color.b, 255);
    // stb emits at most 16 quads per character. Allocate only when the label changes.
    size_t bytes = (strlen(text) + 1) * 16 * 64;
    void *vertices = malloc(bytes);
    if (!vertices) {
        SDL_FreeSurface(bitmap);
        return false;
    }
    int quads = stb_easy_font_print(status_padding, 4, text, NULL, vertices, (int)bytes);
    for (int i = 0; i < quads; ++i) {
        float top_left[2], bottom_right[2];
        memcpy(top_left, (char *)vertices + i * 64, sizeof(top_left));
        memcpy(bottom_right, (char *)vertices + i * 64 + 32, sizeof(bottom_right));
        SDL_Rect rect = {(int)top_left[0], status_height - (int)bottom_right[1], (int)(bottom_right[0] - top_left[0]),
                         (int)(bottom_right[1] - top_left[1])};
        SDL_FillRect(bitmap, &rect, ink);
    }
    free(vertices);

    s->gl.ActiveTexture(GL_TEXTURE0);
    if (!label->texture) {
        s->gl.GenTextures(1, &label->texture);
        s->gl.BindTexture(GL_TEXTURE_2D, label->texture);
        s->gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        s->gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        s->gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        s->gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    } else {
        s->gl.BindTexture(GL_TEXTURE_2D, label->texture);
    }
    s->gl.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, bitmap->w, bitmap->h, 0, GL_RGBA, GL_UNSIGNED_BYTE, bitmap->pixels);
    label->width = (unsigned)bitmap->w;
    label->height = (unsigned)bitmap->h;
    SDL_FreeSurface(bitmap);
    return true;
}

bool recomp_gles2_upload_label(RecompRDPGles2 *s, Surface *label, char *text, SDL_Color color) {
    return recomp_gles2_upload_label_alpha(s, label, text, color, 255);
}

static void draw_display(RecompRDPGles2 *s, Surface *image) {
    s->gl.BindFramebuffer(GL_FRAMEBUFFER, 0);
    s->gl.Disable(GL_SCISSOR_TEST);
    s->gl.ClearColor(0, 0, 0, 1);
    s->gl.Clear(GL_COLOR_BUFFER_BIT);
    int width, height;
    recomp_gles2_drawable_size(s, &width, &height);
    if (s->view_mode != VIEW_FINAL && image) {
        recomp_gles2_draw_diagnostic_view(s, image, 0, width, height, true);
        return;
    }
    SDL_Rect r = recomp_gles2_display_rect(s, image, width, height);
    if (image && r.w > 0 && r.h > 0)
        recomp_gles2_blit_texture(s, image, image->texture, 0, r.x, r.y, r.w, r.h, true);
}

#ifndef __EMSCRIPTEN__
static void draw_ai_status(RecompRDPGles2 *s) {
    enum { status_margin = 8 };

    char text[sizeof(s->ai_status_text)];
    if (!gles2_editor_status_text(s->editor, text, sizeof(text)))
        return;
    int width, height;
    recomp_gles2_drawable_size(s, &width, &height);
    if (strcmp(s->ai_status_text, text)) {
        if (!recomp_gles2_upload_label(s, &s->editor_status, text, (SDL_Color){73, 219, 179, 255}))
            return;
        SDL_strlcpy(s->ai_status_text, text, sizeof(s->ai_status_text));
    }
    int badge_height = (int)s->editor_status.height;
    if (width <= 2 * status_margin || height < badge_height + 2 * status_margin)
        return;
    int span = SDL_min((int)s->editor_status.width, width - 2 * status_margin);
    recomp_gles2_blit_texture(s, &s->editor_status, s->editor_status.texture, 0, width - span - status_margin,
                              height - badge_height - status_margin, span, badge_height, false);
}

static void editor_context(RecompRDPGles2 *s) {
    if ((SDL_GL_GetCurrentContext() != s->context || SDL_GL_GetCurrentWindow() != s->window) &&
        SDL_GL_MakeCurrent(s->window, s->context))
        recomp_fail("cannot activate GLES texture picking context", 0);
}

void recomp_gles2_editor_display(void *context, bool outlines, unsigned hovered) {
    RecompRDPGles2 *s = context;
    editor_context(s);
    draw_display(s, s->last_display);
    if (outlines && s->last_display)
        recomp_gles2_pick_outline(s, s->last_display, hovered);
    SDL_GL_SwapWindow(s->window);
    recomp_gles2_bind_surface(s);
    s->textures_dirty = true;
}

unsigned recomp_gles2_editor_hit(void *context, int x, int y) {
    RecompRDPGles2 *s = context;
    Surface *f = s->last_display;
    if (!f || !f->pick_texture || s->view_mode != VIEW_FINAL)
        return 0;
    editor_context(s);
    int width, height, logical_w, logical_h;
    recomp_gles2_drawable_size(s, &width, &height);
    SDL_GetWindowSize(s->window, &logical_w, &logical_h);
    if (logical_w <= 0 || logical_h <= 0 || x < 0 || y < 0 || x >= logical_w || y >= logical_h)
        return 0;
    SDL_Rect r = recomp_gles2_display_rect(s, f, width, height);
    SDL_Point pos = {(int)((x + 0.5) * width / logical_w), height - 1 - (int)((y + 0.5) * height / logical_h)};
    if (!SDL_PointInRect(&pos, &r))
        return 0;
    int sx = (int)((pos.x - r.x + 0.5) * f->width / r.w), sy = (int)((pos.y - r.y + 0.5) * f->height / r.h);
    uint8_t rgba[4] = {0};
    s->gl.BindFramebuffer(GL_READ_FRAMEBUFFER_ANGLE, f->framebuffer);
    s->gl.ReadBuffer(GL_COLOR_ATTACHMENT2_EXT);
    s->gl.ReadPixels(sx, sy, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    s->gl.ReadBuffer(GL_COLOR_ATTACHMENT0);
    s->gl.BindFramebuffer(GL_READ_FRAMEBUFFER_ANGLE, s->surface->framebuffer);
    return rgba[0] | ((unsigned)rgba[1] << 8) | ((unsigned)rgba[2] << 16);
}
#endif

bool recomp_rdp_gles2_present(RecompRDPGles2 *s) {
    recomp_gles2_require_owner(s);
    recomp_gles2_flush(s);
#ifndef __EMSCRIPTEN__
    gles2_editor_presented(s->editor);
#endif
    Surface *image = display_image(s);
    Surface *native = image;
    if (s->view_mode != VIEW_FINAL) {
        /* Defer clearing the scanned-out target until its next color write.
         * Repeated VI ticks keep the image and split RDP passes accumulate. */
        for (unsigned i = 0; i < 8; i++)
            if (s->surfaces[i].valid && s->surfaces[i].address == s->present_address)
                s->surfaces[i].views.clear_wire = true;
    } else if (s->interpolation)
        image = recomp_gles2_interpolated_display(s, native);
    s->last_display = image;
    draw_display(s, image);
#ifdef RECOMP_GLES2_CHEATS
    if (s->cheats)
        gles2_cheats_draw(s->cheats);
#endif
#ifdef __EMSCRIPTEN__
    if (emscripten_webgl_commit_frame() != EMSCRIPTEN_RESULT_SUCCESS)
        recomp_fail("WebGL frame presentation failed", 0);
#else
    draw_ai_status(s);
    SDL_GL_SwapWindow(s->window);
    bool new_frame = image != native;
    if (image == native) {
        new_frame = native->frame_revision && s->presented_revision != native->frame_revision;
        s->presented_revision = native->frame_revision;
    }
    recomp_window_fps(&s->fps, s->window, s->window_title, new_frame);
#endif
    recomp_gles2_bind_surface(s);
    s->textures_dirty = true;
    return image != native;
}

bool recomp_rdp_gles2_capture(RecompRDPGles2 *s, const char *path) {
    recomp_gles2_require_owner(s);
    recomp_gles2_flush(s);
    Surface *f = s->interpolation && s->last_display ? s->last_display : display_image(s);
    unsigned width = f->width, height = f->height;
    if (s->view_mode != VIEW_FINAL || s->color_gamma != 1.0f || (s->antialias && !point_scanout(s, f)) ||
        ((f->reflection_serial || s->show_reflections || s->show_occlusion || s->show_torches) && f->scene_depth)) {
        if (s->capture.valid && (s->capture.width != width || s->capture.height != height))
            recomp_gles2_destroy_surface(s, &s->capture);
        if (!s->capture.valid)
            recomp_gles2_create_surface(s, &s->capture, width, height);
        if (s->view_mode != VIEW_FINAL) {
            s->gl.BindFramebuffer(GL_FRAMEBUFFER, s->capture.framebuffer);
            s->gl.Disable(GL_SCISSOR_TEST);
            s->gl.ClearColor(0, 0, 0, 1);
            s->gl.Clear(GL_COLOR_BUFFER_BIT);
            recomp_gles2_draw_diagnostic_view(s, f, s->capture.framebuffer, (int)width, (int)height, false);
        } else
            recomp_gles2_blit_texture(s, f, f->texture, s->capture.framebuffer, 0, 0, (int)width, (int)height, true);
    } else
        s->gl.BindFramebuffer(GL_FRAMEBUFFER, f->framebuffer);
    uint8_t *pixels = malloc((size_t)width * height * 4);
    if (!pixels)
        return false;
    s->gl.PixelStorei(GL_PACK_ALIGNMENT, 1);
    s->gl.ReadPixels(0, 0, (GLsizei)width, (GLsizei)height, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    bool ok = s->gl.GetError() == GL_NO_ERROR;
    FILE *file = ok ? fopen(path, "wb") : NULL;
    if (!file)
        ok = false;
    else {
        if (fprintf(file, "P6\n%u %u\n255\n", width, height) < 0)
            ok = false;
        for (unsigned y = height; y-- > 0;)
            for (unsigned x = 0; x < width; x++)
                if (fwrite(pixels + ((size_t)y * width + x) * 4, 1, 3, file) != 3)
                    ok = false;
        if (fclose(file))
            ok = false;
    }
    free(pixels);
    recomp_gles2_bind_surface(s);
    return ok;
}
