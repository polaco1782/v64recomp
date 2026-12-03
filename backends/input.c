#include "input.h"
#include <SDL.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

struct RecompInput {
    SDL_GameController *controller;
    uint16_t held_axes;
    bool rumbling;
    uint32_t rumble_refresh;
};

static uint32_t rumble_device(const RecompInput *input) {
#if SDL_VERSION_ATLEAST(2, 0, 18)
    if (input && input->controller && SDL_GameControllerHasRumble(input->controller)) {
        SDL_JoystickID id = SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(input->controller));
        if (id >= 0)
            return (uint32_t)id + 1;
    }
#else
    (void)input;
#endif
    return 0;
}

static bool set_rumble(void *userdata, uint32_t device, bool enabled) {
#if SDL_VERSION_ATLEAST(2, 0, 9)
    RecompInput *input = userdata;
    if (!device || device != rumble_device(input))
        return false;
    /* Renew the effect while the guest motor stays on. A finite duration
     * also stops the physical motor if the game is paused or suspended. */
    if (!enabled)
        input->rumbling = false; /* A failed stop must not renew the effect. */
    input->rumble_refresh = SDL_GetTicks() + 120;
    Uint16 strength = enabled ? UINT16_MAX : 0;
    if (SDL_GameControllerRumble(input->controller, strength, strength, enabled ? 250 : 0) < 0)
        return false;
    input->rumbling = enabled;
    return true;
#else
    (void)userdata;
    (void)device;
    (void)enabled;
    return false;
#endif
}

RecompRumbleOutput recomp_input_rumble_output(RecompInput *input) {
    uint32_t device = rumble_device(input);
    return device ? (RecompRumbleOutput){.userdata = input, .device = device, .set = set_rumble}
                  : (RecompRumbleOutput){0};
}

static void connect_controller(RecompInput *input) {
    if (input->controller && !SDL_GameControllerGetAttached(input->controller)) {
        SDL_GameControllerClose(input->controller);
        input->controller = NULL;
        input->held_axes = 0;
        input->rumbling = false;
        fprintf(stderr, "Gamepad disconnected; keyboard input remains available.\n");
    }
    if (input->controller)
        return;
    for (int i = 0; i < SDL_NumJoysticks(); i++) {
        if (!SDL_IsGameController(i))
            continue;
        input->controller = SDL_GameControllerOpen(i);
        if (!input->controller)
            continue;
        const char *name = SDL_GameControllerName(input->controller);
        fprintf(stderr, "Gamepad: %s (analog left stick, N64 controls)\n", name ? name : "unknown controller");
        break;
    }
}

RecompInput *recomp_input_create(void) {
    if (SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER) != 0) {
        fprintf(stderr, "Gamepad initialization failed: %s\n", SDL_GetError());
        return NULL;
    }
    RecompInput *input = calloc(1, sizeof(*input));
    if (!input)
        SDL_QuitSubSystem(SDL_INIT_GAMECONTROLLER);
    return input;
}

void recomp_input_destroy(RecompInput *input) {
    if (!input)
        return;
    if (input->controller) {
        if (input->rumbling)
            set_rumble(input, rumble_device(input), false);
        SDL_GameControllerClose(input->controller);
    }
    free(input);
    SDL_QuitSubSystem(SDL_INIT_GAMECONTROLLER);
}

static float axis(RecompInput *input, SDL_GameControllerAxis which) {
    Sint16 value = SDL_GameControllerGetAxis(input->controller, which);
    return value / (value < 0 ? 32768.0f : 32767.0f);
}

static void axis_button(RecompInput *input, float value, uint16_t bit) {
    /* Hysteresis prevents C-buttons or triggers chattering at the boundary. */
    if (value >= 0.5f)
        input->held_axes |= bit;
    else if (value <= 0.4f)
        input->held_axes &= (uint16_t)~bit;
}

static RecompCameraStick stick(RecompInput *input, SDL_GameControllerAxis horizontal, SDL_GameControllerAxis vertical) {
    RecompCameraStick result = {.active = true};
    const float deadzone = 0.12f;
    float x = axis(input, horizontal), y = axis(input, vertical);
    float radius = sqrtf(x * x + y * y);
    if (radius > deadzone) {
        float travel = (fminf(radius, 1.0f) - deadzone) / (1.0f - deadzone);
        result.x = travel * x / radius;
        result.y = travel * y / radius;
    }
    return result;
}

void recomp_input_keyboard_stick(RecompPad *pad, const uint8_t *keys, bool arrows_are_c_buttons, bool wasd) {
    bool up =
        (!arrows_are_c_buttons && keys[SDL_SCANCODE_UP]) || ((wasd || arrows_are_c_buttons) && keys[SDL_SCANCODE_W]);
    bool down =
        (!arrows_are_c_buttons && keys[SDL_SCANCODE_DOWN]) || ((wasd || arrows_are_c_buttons) && keys[SDL_SCANCODE_S]);
    bool left =
        (!arrows_are_c_buttons && keys[SDL_SCANCODE_LEFT]) || ((wasd || arrows_are_c_buttons) && keys[SDL_SCANCODE_A]);
    bool right =
        (!arrows_are_c_buttons && keys[SDL_SCANCODE_RIGHT]) || ((wasd || arrows_are_c_buttons) && keys[SDL_SCANCODE_D]);
    const int x = right - left, y = up - down;
    const int travel = x && y ? 56 : RECOMP_STICK_MAX;
    pad->stick_x = (int8_t)(x * travel);
    pad->stick_y = (int8_t)(y * travel);
}

void recomp_input_poll(RecompInput *input, RecompPad *pad, RecompCameraStick *camera) {
    if (camera)
        *camera = (RecompCameraStick){0};
    if (!input)
        return;
    SDL_GameControllerUpdate();
    connect_controller(input);
    if (!input->controller)
        return;
    if (input->rumbling && SDL_TICKS_PASSED(SDL_GetTicks(), input->rumble_refresh))
        set_rumble(input, rumble_device(input), true);
    pad->connected = true;

    static const struct {
        SDL_GameControllerButton source;
        uint16_t target;
    } bindings[] = {{SDL_CONTROLLER_BUTTON_A, 0x8000},
                    {SDL_CONTROLLER_BUTTON_X, 0x4000},
                    {SDL_CONTROLLER_BUTTON_B, 0x0004},
                    {SDL_CONTROLLER_BUTTON_Y, 0x0002},
                    {SDL_CONTROLLER_BUTTON_START, 0x1000},
                    {SDL_CONTROLLER_BUTTON_DPAD_UP, 0x0800},
                    {SDL_CONTROLLER_BUTTON_DPAD_DOWN, 0x0400},
                    {SDL_CONTROLLER_BUTTON_DPAD_LEFT, 0x0200},
                    {SDL_CONTROLLER_BUTTON_DPAD_RIGHT, 0x0100},
                    {SDL_CONTROLLER_BUTTON_LEFTSHOULDER, 0x0020},
                    {SDL_CONTROLLER_BUTTON_RIGHTSHOULDER, 0x0010},
                    {SDL_CONTROLLER_BUTTON_RIGHTSTICK, 0x0008}};

    for (unsigned i = 0; i < sizeof(bindings) / sizeof(*bindings); i++) {
        uint16_t target = bindings[i].target;
        if (camera && (target & 0x0f00))
            target >>= 8; // D-pad directions become the corresponding C-buttons.
        if (SDL_GameControllerGetButton(input->controller, bindings[i].source))
            pad->buttons |= target;
    }
    axis_button(input, axis(input, SDL_CONTROLLER_AXIS_TRIGGERLEFT), 0x2000);
    axis_button(input, axis(input, SDL_CONTROLLER_AXIS_TRIGGERRIGHT), 0x0010);
    if (camera) {
        input->held_axes &= (uint16_t)~0x000f;
        *camera = stick(input, SDL_CONTROLLER_AXIS_RIGHTX, SDL_CONTROLLER_AXIS_RIGHTY);
    } else {
        float right_x = axis(input, SDL_CONTROLLER_AXIS_RIGHTX), right_y = axis(input, SDL_CONTROLLER_AXIS_RIGHTY);
        axis_button(input, -right_y, 0x0008);
        axis_button(input, right_y, 0x0004);
        axis_button(input, -right_x, 0x0002);
        axis_button(input, right_x, 0x0001);
    }
    pad->buttons |= input->held_axes;

    /* A radial 12% deadzone preserves direction and rescales the remaining
     * travel continuously. Use a nominal 80-unit radius like keyboard input;
     * diagonal magnitude stays within rounding error of the same range. */
    RecompCameraStick left = stick(input, SDL_CONTROLLER_AXIS_LEFTX, SDL_CONTROLLER_AXIS_LEFTY);
    int sx = recomp_stick_axis(left.x), sy = recomp_stick_axis(-left.y);
    if (sx * sx + sy * sy > pad->stick_x * pad->stick_x + pad->stick_y * pad->stick_y) {
        pad->stick_x = (int8_t)sx;
        pad->stick_y = (int8_t)sy;
    }
}
