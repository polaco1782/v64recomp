#include "gles2/internal.h"
#include <stdio.h>

#ifndef __EMSCRIPTEN__
static uint64_t texture_editor_paused_ns;

static void apply_texture_edit(RecompRDPGles2 *s) {
    s->original_textures = false;
    recomp_gles2_reload_textures(s);
}

uint64_t recomp_rdp_gles2_editor_paused_ns(void) {
    return texture_editor_paused_ns;
}

void recomp_rdp_gles2_enable_texture_editor(RecompRDPGles2 *s) {
    recomp_gles2_require_owner(s);
    if (s->editor)
        return;
    s->editor = gles2_editor_create(s->texture_overrides);
    if (!s->editor) {
        fprintf(stderr, "GLES2 texture editor unavailable: no texture override directory\n");
        return;
    }
    /* Programs built before enabling the editor have no triangle ID output. */
    recomp_gles2_reset_combiners(s);
    s->textures_dirty = true;
}

static bool run_texture_editor(RecompRDPGles2 *s) {
    const uint64_t start = recomp_monotonic_ns();
    recomp_ai_pause_output(s->rt, true);
    recomp_sdl_input_release_mouse(s->input);
    const TextureEditorScene scene = {.context = s,
                                      .window = s->window,
                                      .max_texture_size = s->max_texture_size,
                                      .display = recomp_gles2_editor_display,
                                      .hit = recomp_gles2_editor_hit,
                                      .pick_keys = recomp_gles2_pick_keys};
    Gles2EditorResult result = gles2_editor_run(s->editor, s->texture_pack, s->texture_zip, &scene);
    if (SDL_GL_GetCurrentContext() != s->context && SDL_GL_MakeCurrent(s->window, s->context) != 0)
        recomp_fail("cannot restore GLES2 context after texture editor", 0);
    if (result & GLES2_EDITOR_CHANGED)
        apply_texture_edit(s);
    if (!(result & GLES2_EDITOR_OPEN_FAILED))
        texture_editor_paused_ns += recomp_monotonic_ns() - start;
    recomp_ai_pause_output(s->rt, false);
    return !(result & GLES2_EDITOR_QUIT);
}
#endif

static RecompInputEvent gles2_input_event(void *opaque, const SDL_Event *event) {
    RecompRDPGles2 *s = opaque;
#ifdef RECOMP_GLES2_CHEATS
    if (s->cheats && gles2_cheats_event(s->cheats, event))
        return RECOMP_INPUT_CONSUMED;
#endif
    if (event->type != SDL_KEYDOWN || event->key.repeat)
        return RECOMP_INPUT_CONTINUE;
    SDL_Scancode key = event->key.keysym.scancode;
    if (key == SDL_SCANCODE_F8 && event->key.windowID == SDL_GetWindowID(s->window)) {
#ifndef __EMSCRIPTEN__
        if (s->editor) {
            if (!run_texture_editor(s))
                return RECOMP_INPUT_QUIT;
        } else {
            fprintf(stderr, "GLES2 texture editor disabled or unavailable (try --texture-editor)\n");
        }
#else
        fprintf(stderr, "GLES2 texture editor unavailable in this build\n");
#endif
        return RECOMP_INPUT_CONSUMED;
    }
    if (key == SDL_SCANCODE_F2 && s->torch_mode && s->torch_source) {
        if (event->key.keysym.mod & KMOD_SHIFT) {
            s->show_torch_shadows = !s->show_torch_shadows;
            fprintf(stderr, "GLES torch shadows: %s\n", s->show_torch_shadows ? "on" : "off");
        } else {
            s->show_torches = !s->show_torches;
            fprintf(stderr, "GLES torch lighting: %s\n", s->show_torches ? "on" : "off");
        }
    }
    if (key == SDL_SCANCODE_F3 && s->screen_effects) {
        s->show_occlusion = !s->show_occlusion;
        fprintf(stderr, "GLES ambient occlusion: %s\n", s->show_occlusion ? "on" : "off");
    }
    if (key == SDL_SCANCODE_F9 && s->screen_effects) {
        s->show_reflections = !s->show_reflections;
        fprintf(stderr, "GLES screen-space reflections: %s\n", s->show_reflections ? "on" : "off");
    }
    if (key == SDL_SCANCODE_F6)
        fprintf(stderr, "GLES2 render mode: %s\n", recomp_gles2_cycle_view(s));
#ifndef __EMSCRIPTEN__
    if (key == SDL_SCANCODE_F5) {
        s->original_textures = !s->original_textures;
        recomp_gles2_reload_textures(s);
    }
#endif
    if (key == SDL_SCANCODE_F7) {
        if (!recomp_sdl_input_config(s->input)->aspect_update) {
            fprintf(stderr, "GLES2 widescreen is not available for this game or configuration.\n");
        } else {
            s->expanded_aspect = !s->expanded_aspect;
            if (s->expanded_aspect) {
                int width, height;
                recomp_gles2_drawable_size(s, &width, &height);
                if (height <= 0 || (double)width <= (4.0 / 3.0) * height)
                    fprintf(stderr, "GLES2 widescreen requested: resize the window to a wider ratio.\n");
                else
                    fprintf(stderr, "GLES2 widescreen requested for supported gameplay scenes.\n");
            } else {
                fprintf(stderr, "GLES2 widescreen off: original aspect.\n");
            }
        }
    }
    return RECOMP_INPUT_CONTINUE;
}

bool recomp_rdp_gles2_input(RecompRDPGles2 *s, RecompPad *pad) {
    recomp_gles2_require_owner(s);
#ifndef __EMSCRIPTEN__
    if (gles2_editor_poll_ai(s->editor))
        apply_texture_edit(s);
#endif
    if (!recomp_sdl_input_events(s->input, gles2_input_event, s))
        return false;
    s->presentation_aspect = 0;
    const RecompRdpInputConfig *config = recomp_sdl_input_config(s->input);
    if (config->aspect_update) {
        int width, height;
        recomp_gles2_drawable_size(s, &width, &height);
        float aspect = s->expanded_aspect && height > 0 ? fmaxf(4.0f / 3, (float)width / height) : 4.0f / 3;
        if (config->aspect_update(config->aspect_userdata, aspect))
            s->presentation_aspect = aspect;
    }
    bool ui_active = false;
#ifdef RECOMP_GLES2_CHEATS
    if (s->cheats)
        ui_active = gles2_cheats_update(s->cheats);
#endif
    recomp_sdl_input_read(s->input, ui_active, pad);
    return true;
}

RecompRumbleOutput recomp_rdp_gles2_rumble_output(RecompRDPGles2 *s) {
    recomp_gles2_require_owner(s);
    return recomp_sdl_input_rumble_output(s->input);
}

void recomp_rdp_gles2_set_input_config(RecompRDPGles2 *s, const RecompGles2InputConfig *config) {
    recomp_gles2_require_owner(s);
    recomp_sdl_input_configure(s->input, config);
}

RecompMouseFrame recomp_rdp_gles2_mouse_frame(RecompRDPGles2 *s) {
    recomp_gles2_require_owner(s);
    return recomp_sdl_input_mouse_frame(s->input);
}

RecompCameraStick recomp_rdp_gles2_camera_stick(RecompRDPGles2 *s) {
    recomp_gles2_require_owner(s);
    return recomp_sdl_input_camera_stick(s->input);
}
