#ifndef RECOMP_RENDERER_INPUT_H
#define RECOMP_RENDERER_INPUT_H
#include "rdp_plugin.h"
#include <SDL.h>

#ifdef __cplusplus
extern "C" {
#endif

/* SDL controls shared by renderer backends. All calls stay on the window owner
 * thread. Renderers can consume their own UI events without reimplementing
 * keyboard, pad, mouse capture, or menu transitions. */
typedef struct RecompSdlInput RecompSdlInput;

typedef enum RecompInputEvent {
    RECOMP_INPUT_CONTINUE,
    RECOMP_INPUT_CONSUMED,
    RECOMP_INPUT_QUIT,
} RecompInputEvent;

typedef RecompInputEvent (*RecompInputEventHook)(void *, const SDL_Event *);

RecompSdlInput *recomp_sdl_input_create(SDL_Window *, const RecompRdpCreateInfo *);
void recomp_sdl_input_destroy(RecompSdlInput *);
bool recomp_sdl_input_events(RecompSdlInput *, RecompInputEventHook, void *);
void recomp_sdl_input_read(RecompSdlInput *, bool ui_active, RecompPad *);
RecompRumbleOutput recomp_sdl_input_rumble_output(RecompSdlInput *);
void recomp_sdl_input_release_mouse(RecompSdlInput *);
bool recomp_sdl_input_mouse_captured(const RecompSdlInput *);
void recomp_sdl_input_configure(RecompSdlInput *, const RecompRdpInputConfig *);
const RecompRdpInputConfig *recomp_sdl_input_config(const RecompSdlInput *);
RecompMouseFrame recomp_sdl_input_mouse_frame(RecompSdlInput *);
RecompCameraStick recomp_sdl_input_camera_stick(const RecompSdlInput *);

#ifdef __cplusplus
}
#endif
#endif
