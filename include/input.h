#ifndef RECOMP_INPUT_H
#define RECOMP_INPUT_H
#include "runtime.h"
#include <math.h>

#ifdef __cplusplus
extern "C" {
#endif
typedef struct RecompInput RecompInput;

typedef struct RecompCameraStick {
    float x, y; /* Normalized after the radial deadzone; right/down are positive. */
    bool active;
} RecompCameraStick;

#define RECOMP_STICK_MAX 80

/* Convert either deadzone-adjusted SDL axis to signed guest stick travel.
 * The adapter selects the Y sign for movement or its game's pitch convention. */
static inline int8_t recomp_stick_axis(float normalized) {
    return (int8_t)lroundf(normalized * RECOMP_STICK_MAX);
}

/* SDL gamepad input, owned and polled by the SDL window's host thread. Keyboard
 * input remains available. poll() merges into a freshly initialized pad, keeping
 * the stronger of its existing stick vector and the controller's analog vector.
 * The first recognized controller drives port 1; unplugging permits replacement.
 * With a camera output, the right stick supplies held camera axes and the D-pad
 * supplies C-buttons. NULL keeps the original N64 mapping. The output is reset
 * each poll; active means a controller is attached, even with a centered stick. */
RecompInput *recomp_input_create(void);
void recomp_input_destroy(RecompInput *);
void recomp_input_poll(RecompInput *, RecompPad *, RecompCameraStick *camera);
RecompRumbleOutput recomp_input_rumble_output(RecompInput *);
/* Compute the digital stick from SDL's current scancode array. This does not
 * change buttons or merge gamepads. Arrows are reserved for C-buttons only
 * when arrows_are_c_buttons is set. */
void recomp_input_keyboard_stick(RecompPad *, const uint8_t *keys, bool arrows_are_c_buttons, bool wasd);
#ifdef __cplusplus
}
#endif
#endif
