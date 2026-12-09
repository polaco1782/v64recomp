#include "renderer_input.h"
#include <stdlib.h>

struct RecompSdlInput {
    SDL_Window *window;
    RecompInput *input;
    Runtime *runtime;
    void (*toggle_rumble)(Runtime *, unsigned, const RecompRumbleOutput *);
    void (*f4_pressed)(void);
    RecompRdpInputConfig input_config;
    RecompMouseFrame mouse_frame;
    RecompCameraStick camera_stick;
    bool mouse_captured, mouse_released;
    bool menu_confirm_down, menu_confirm_blocked;
};

RecompSdlInput *recomp_sdl_input_create(SDL_Window *window, const RecompRdpCreateInfo *info) {
    if (!window)
        return NULL;
    RecompSdlInput *s = calloc(1, sizeof(*s));
    if (!s)
        return NULL;
    s->window = window;
    if (info->size >= offsetof(RecompRdpCreateInfo, f4_pressed) + sizeof(info->f4_pressed))
        s->f4_pressed = info->f4_pressed;
    if (info->size >= offsetof(RecompRdpCreateInfo, toggle_rumble) + sizeof(info->toggle_rumble)) {
        s->runtime = info->runtime;
        s->toggle_rumble = info->toggle_rumble;
    }
    s->input = recomp_input_create();
    if (!s->input) {
        free(s);
        return NULL;
    }
    return s;
}

void recomp_sdl_input_release_mouse(RecompSdlInput *s) {
    if (s->mouse_captured)
        SDL_SetRelativeMouseMode(SDL_FALSE);
    s->mouse_captured = false;
    s->mouse_frame = (RecompMouseFrame){0};
}

void recomp_sdl_input_destroy(RecompSdlInput *s) {
    if (!s)
        return;
    recomp_sdl_input_release_mouse(s);
    recomp_input_destroy(s->input);
    free(s);
}

bool recomp_sdl_input_events(RecompSdlInput *s, RecompInputEventHook hook, void *userdata) {
    s->mouse_frame = (RecompMouseFrame){0};
    s->camera_stick = (RecompCameraStick){0};
    SDL_Event event;
    while (SDL_PollEvent(&event)) {
        if (event.type == SDL_QUIT)
            return false;
        if (event.type == SDL_DROPFILE || event.type == SDL_DROPTEXT) {
            SDL_free(event.drop.file);
            continue;
        }
        if (event.type == SDL_WINDOWEVENT && event.window.event == SDL_WINDOWEVENT_FOCUS_LOST &&
            event.window.windowID == SDL_GetWindowID(s->window)) {
            s->mouse_released = true;
            s->mouse_frame = (RecompMouseFrame){0};
        }
        if (hook) {
            RecompInputEvent result = hook(userdata, &event);
            if (result == RECOMP_INPUT_QUIT)
                return false;
            if (result == RECOMP_INPUT_CONSUMED)
                continue;
        }
        if (event.type == SDL_MOUSEMOTION && s->mouse_captured) {
            s->mouse_frame.dx += event.motion.xrel;
            s->mouse_frame.dy += event.motion.yrel;
        }
        if (event.type == SDL_MOUSEWHEEL && s->mouse_captured) {
            int64_t delta = event.wheel.y;
            if (event.wheel.direction == SDL_MOUSEWHEEL_FLIPPED)
                delta = -delta;
            s->mouse_frame.wheel = recomp_mouse_wheel_sum(s->mouse_frame.wheel, delta);
        }
        if (event.type != SDL_KEYDOWN)
            continue;
        SDL_Scancode key = event.key.keysym.scancode;
        if (key == SDL_SCANCODE_F10)
            return false;
        if (!event.key.repeat) {
            if (s->mouse_captured && !s->input_config.menu_confirm &&
                event.key.windowID == SDL_GetWindowID(s->window)) {
                // A quick tap can be released before SDL_GetKeyboardState is sampled.
                if (key == SDL_SCANCODE_SPACE)
                    s->mouse_frame.actions |= RECOMP_MOUSE_JUMP;
                if (key >= SDL_SCANCODE_1 && key <= SDL_SCANCODE_0) {
                    unsigned number = (unsigned)(key - SDL_SCANCODE_1) + 1;
                    s->mouse_frame.actions =
                        (s->mouse_frame.actions & ~RECOMP_MOUSE_NUMBER_MASK) | (number << RECOMP_MOUSE_NUMBER_SHIFT);
                }
            }
            if (key == SDL_SCANCODE_F1 && event.key.windowID == SDL_GetWindowID(s->window) && s->toggle_rumble) {
                RecompRumbleOutput output = recomp_input_rumble_output(s->input);
                s->toggle_rumble(s->runtime, 0, &output);
            }
            if (key == SDL_SCANCODE_ESCAPE) {
                if (!s->input_config.mouse_enabled)
                    return false;
                s->mouse_released = s->mouse_captured;
            }
            if (key == SDL_SCANCODE_F4 && event.key.windowID == SDL_GetWindowID(s->window)) {
                if (s->f4_pressed)
                    s->f4_pressed();
                else
                    s->mouse_released = false;
            }
        }
        if (s->input_config.fov_adjust && (SDL_GetWindowFlags(s->window) & SDL_WINDOW_INPUT_FOCUS) &&
            (key == SDL_SCANCODE_KP_PLUS || key == SDL_SCANCODE_KP_MINUS))
            s->input_config.fov_adjust(key == SDL_SCANCODE_KP_PLUS ? 1 : -1);
    }
    return true;
}

static void read_keyboard(RecompSdlInput *s, bool capture, RecompPad *pad) {
    const uint8_t *key = SDL_GetKeyboardState(NULL);
    uint32_t buttons = capture ? SDL_GetMouseState(NULL, NULL) : 0;
    s->menu_confirm_down = key[SDL_SCANCODE_RETURN] || key[SDL_SCANCODE_Q] || (buttons & SDL_BUTTON_LMASK);
    if (!s->menu_confirm_down)
        s->menu_confirm_blocked = false;
    if (s->input_config.menu_confirm) {
        // Native menus compare this digital pad state with the previous tick.
        if (key[SDL_SCANCODE_W] || key[SDL_SCANCODE_UP])
            pad->buttons |= 0x0800;
        if (key[SDL_SCANCODE_S] || key[SDL_SCANCODE_DOWN])
            pad->buttons |= 0x0400;
        if (key[SDL_SCANCODE_A] || key[SDL_SCANCODE_LEFT])
            pad->buttons |= 0x0200;
        if (key[SDL_SCANCODE_D] || key[SDL_SCANCODE_RIGHT])
            pad->buttons |= 0x0100;
        if (s->menu_confirm_down && !s->menu_confirm_blocked)
            pad->buttons |= s->input_config.menu_confirm;
        if (key[SDL_SCANCODE_E] || key[SDL_SCANCODE_R])
            pad->buttons |= 0x4000;
        if (key[SDL_SCANCODE_TAB] || (buttons & SDL_BUTTON_RMASK))
            pad->buttons |= 0x1000;
        if (key[SDL_SCANCODE_J])
            pad->buttons |= 0x0002;
        if (key[SDL_SCANCODE_L])
            pad->buttons |= 0x0001;
        return;
    }
    bool keyboard_c = s->input_config.keyboard_c_buttons;
    recomp_input_keyboard_stick(pad, key, keyboard_c, s->input_config.wasd_stick);
    if (keyboard_c) {
        if (key[SDL_SCANCODE_UP])
            pad->buttons |= 8;
        if (key[SDL_SCANCODE_DOWN])
            pad->buttons |= 4;
        if (key[SDL_SCANCODE_LEFT])
            pad->buttons |= 2;
        if (key[SDL_SCANCODE_RIGHT])
            pad->buttons |= 1;
    }
    if (s->input_config.mouse_enabled) {
        if (key[SDL_SCANCODE_RETURN] || key[SDL_SCANCODE_Q])
            pad->buttons |= 0x8000;
        if (key[SDL_SCANCODE_E] || key[SDL_SCANCODE_R])
            pad->buttons |= 0x4000;
        if (key[SDL_SCANCODE_TAB])
            pad->buttons |= 0x1000;
        if (capture) {
            RecompMouseFrame *m = &s->mouse_frame;
            m->move_x = (int8_t)(key[SDL_SCANCODE_D] - key[SDL_SCANCODE_A]);
            m->move_y = (int8_t)(key[SDL_SCANCODE_W] - key[SDL_SCANCODE_S]);
            if (buttons & SDL_BUTTON(SDL_BUTTON_LEFT)) {
                m->actions |= RECOMP_MOUSE_ATTACK;
                pad->buttons |= 0x2000;
            }
            if (buttons & SDL_BUTTON(SDL_BUTTON_RIGHT)) {
                m->actions |= RECOMP_MOUSE_SECONDARY_ATTACK;
                pad->buttons |= 0x10;
            }
            if (key[SDL_SCANCODE_SPACE])
                m->actions |= RECOMP_MOUSE_JUMP;
            if (key[SDL_SCANCODE_LSHIFT] || key[SDL_SCANCODE_RSHIFT])
                m->actions |= RECOMP_MOUSE_SPEED;
            if (key[SDL_SCANCODE_Q])
                m->actions |= RECOMP_MOUSE_NEXT_WEAPON;
            if (key[SDL_SCANCODE_R])
                m->actions |= RECOMP_MOUSE_PREVIOUS_WEAPON;
            if (key[SDL_SCANCODE_E])
                m->actions |= RECOMP_MOUSE_USE;
            if (key[SDL_SCANCODE_LCTRL] || key[SDL_SCANCODE_RCTRL])
                m->actions |= RECOMP_MOUSE_DEFEND;
            if (key[SDL_SCANCODE_F])
                m->actions |= RECOMP_MOUSE_STATUS;
            if (s->input_config.separate_mouse_actions)
                pad->buttons &= 0x1000;
        }
        return;
    }

    static const struct {
        SDL_Scancode key;
        uint16_t button;
    } map[] = {{SDL_SCANCODE_A, 0x8000}, {SDL_SCANCODE_RETURN, 0x8000}, {SDL_SCANCODE_X, 0x4000},
               {SDL_SCANCODE_Z, 0x2000}, {SDL_SCANCODE_S, 0x1000},      {SDL_SCANCODE_C, 0x20},
               {SDL_SCANCODE_V, 0x10},   {SDL_SCANCODE_I, 8},           {SDL_SCANCODE_K, 4},
               {SDL_SCANCODE_J, 2},      {SDL_SCANCODE_L, 1},           {SDL_SCANCODE_T, 0x800},
               {SDL_SCANCODE_G, 0x400},  {SDL_SCANCODE_F, 0x200},       {SDL_SCANCODE_H, 0x100}};

    if (s->input_config.separate_mouse_actions) {
        if (key[SDL_SCANCODE_TAB])
            pad->buttons |= 0x1000;
        if (key[SDL_SCANCODE_E])
            pad->buttons |= 0x4000;
    }
    if (s->input_config.wasd_stick && key[SDL_SCANCODE_TAB])
        pad->buttons |= 0x1000;
    for (unsigned i = 0; i < sizeof(map) / sizeof(*map); i++) {
        if (s->input_config.wasd_stick && (map[i].key == SDL_SCANCODE_A || map[i].key == SDL_SCANCODE_S))
            continue;
        if (key[map[i].key])
            pad->buttons |= map[i].button;
    }
}

void recomp_sdl_input_read(RecompSdlInput *s, bool ui_active, RecompPad *pad) {
    bool focused = (SDL_GetWindowFlags(s->window) & SDL_WINDOW_INPUT_FOCUS) != 0;
    bool capture =
        !ui_active && focused && s->input_config.mouse_enabled && s->input_config.mouse_gameplay && !s->mouse_released;
    if (capture != s->mouse_captured) {
        if (SDL_SetRelativeMouseMode(capture ? SDL_TRUE : SDL_FALSE) != 0)
            capture = false;
        SDL_GetRelativeMouseState(NULL, NULL);
        s->mouse_frame = (RecompMouseFrame){0};
    }
    s->mouse_captured = capture;
    s->mouse_frame.active = capture;
    if (!capture)
        s->mouse_frame = (RecompMouseFrame){0};
    *pad = (RecompPad){.connected = true};
    if (!focused || ui_active)
        return;
    read_keyboard(s, capture, pad);
    recomp_input_poll(s->input, pad, s->input_config.gamepad_camera ? &s->camera_stick : NULL);
}

RecompRumbleOutput recomp_sdl_input_rumble_output(RecompSdlInput *s) {
    return recomp_input_rumble_output(s->input);
}

void recomp_sdl_input_configure(RecompSdlInput *s, const RecompRdpInputConfig *config) {
    // A held menu selection must not become a new press when the next screen
    // binds the same host key to a different native button or chord.
    if (s->input_config.menu_confirm != config->menu_confirm)
        s->menu_confirm_blocked = s->menu_confirm_down;
    s->input_config = *config;
}

RecompMouseFrame recomp_sdl_input_mouse_frame(RecompSdlInput *s) {
    RecompMouseFrame result = s->mouse_frame;
    s->mouse_frame.dx = s->mouse_frame.dy = 0;
    s->mouse_frame.wheel = 0;
    s->mouse_frame.actions &= ~RECOMP_MOUSE_NUMBER_MASK;
    return result;
}

RecompCameraStick recomp_sdl_input_camera_stick(const RecompSdlInput *s) {
    return s->camera_stick;
}

const RecompRdpInputConfig *recomp_sdl_input_config(const RecompSdlInput *s) {
    return &s->input_config;
}

bool recomp_sdl_input_mouse_captured(const RecompSdlInput *s) {
    return s && s->mouse_captured;
}
