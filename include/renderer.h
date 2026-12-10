#ifndef RECOMP_RENDERER_H
#define RECOMP_RENDERER_H
#include "runtime.h"
#include "mouse_input.h"
#include "input.h"
#include "rsp.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef struct RecompRenderer RecompRenderer;

/* ROM-bound task identity and its statically compiled RSP program. */
typedef struct RecompGraphicsMicrocode {
    const char *name;
    uint32_t code_size, data_size, data_fingerprint_size;
    const char *code_sha256, *data_sha256;
    const RecompRspProgram *rsp; /* Required checked native RSP catalog. */
} RecompGraphicsMicrocode;

void recomp_renderer_set_graphics_microcodes(RecompRenderer *, const RecompGraphicsMicrocode *, size_t count);
void recomp_renderer_enable_split_interpolation(RecompRenderer *);

/* An optional game decoder for triangle packets carried by GBI half commands.
 * Return the number of eight-byte display-list commands consumed, or zero for
 * an ordinary half command. The renderer supplies word-swapped guest memory. */
typedef struct RecompRdpTriangleMesh {
    float position[48], color[48], texcoord[24];
    unsigned triangles, tile, levels;
} RecompRdpTriangleMesh;

typedef size_t (*RecompRdpHalfHook)(const uint8_t *rdram, size_t ram_size, uint32_t physical, bool perspective,
                                    RecompRdpTriangleMesh *mesh);
void recomp_renderer_set_rdp_half_hook(RecompRenderer *, RecompRdpHalfHook);

typedef struct RecompFramebufferSize {
    unsigned width, height;
} RecompFramebufferSize;

/* Additional native color-image extents, verified by the game's profile.
 * The default GLES2 adapter accepts 320x240. Bind before submitting tasks. */
void recomp_renderer_set_framebuffer_sizes(RecompRenderer *, const RecompFramebufferSize *, size_t count);
/* Present live VI memory for games that mix RDP output and software video. */
void recomp_renderer_set_ram_scanout(RecompRenderer *);
void recomp_gles2_configure_game(RecompRenderer *renderer);
/* Register before creating the renderer to bind F4 in the game window. */
void recomp_renderer_enable_interpolation(bool enabled);
void recomp_renderer_set_f4_hook(void (*pressed)(void));
RecompRenderer *recomp_renderer_create_named(Runtime *, const char *data_path, const char *window_title);
const char *recomp_renderer_name(const RecompRenderer *);
#ifndef __EMSCRIPTEN__
bool recomp_renderer_select(const char *module_path);
#ifdef _WIN32
/* Like game option parsing: zero on success, positive on cancel, negative on error. */
int recomp_renderer_choose_windows(void);
#endif
void recomp_renderer_enable_texture_editor(bool enabled);
#endif

// RGB is reflected radiance. Alpha is the receiver depth in 1/(1-window Z) units,
// zero for uncovered pixels. The returned image stays valid until the next submission.
enum { RECOMP_REFLECTION_WIDTH = 128, RECOMP_REFLECTION_HEIGHT = 96 };

typedef struct RecompLevelReflection {
    uint64_t serial;
    float rgba[RECOMP_REFLECTION_HEIGHT][RECOMP_REFLECTION_WIDTH][4];
} RecompLevelReflection;

typedef const RecompLevelReflection *(*RecompReflectionSource)(Runtime *);
void recomp_renderer_set_level_reflections(RecompRenderer *, RecompReflectionSource);
void recomp_renderer_destroy(RecompRenderer *);
bool recomp_renderer_submit(RecompRenderer *, const RecompTask *);
/* Bare-metal RDP DMA, without an RSP microcode task. Registers describe the
 * actual scanout; framebuffer is its base before the VI scanline offset. */
bool recomp_renderer_submit_rdp(RecompRenderer *, uint32_t start, uint32_t end, const RecompViRegisters *,
                                uint32_t framebuffer);
/* Program raw VI scanout for bare-metal cartridges with CPU-rendered video. */
void recomp_renderer_set_raw_vi(RecompRenderer *, const RecompViRegisters *, uint32_t framebuffer);
bool recomp_renderer_present(RecompRenderer *);
bool recomp_renderer_input(RecompRenderer *, RecompPad *);
void recomp_renderer_enable_rumble(bool);
uint64_t recomp_renderer_paused_ns(void);
/* Opt into keypad +/- FOV changes, one degree per keydown (including repeat).
 * Callback runs on the host owner with guest execution parked. */
void recomp_renderer_set_fov_hook(RecompRenderer *, void (*adjust)(int steps));
/* Opt into a game's native anamorphic projection.
 * Called with the window aspect (4:3 when F7 is off) on the parked owner.
 * Return true when the native world camera supports that aspect; presentation
 * then stretches the completed native framebuffer to the window. */
void recomp_renderer_set_aspect_hook(RecompRenderer *, bool (*update)(void *, float), void *opaque);
/* Opt-in PC controls. Gameplay false releases capture and clears motion.
 * Escape toggles capture. F4 defaults to recapture. F10 quits. */
void recomp_renderer_mouse_mode(RecompRenderer *, bool enabled, bool gameplay);
/* A game handling captured keyboard/mouse actions itself can omit their N64
 * button aliases. Start and physical controller input still reach the pad. */
void recomp_renderer_separate_mouse_actions(RecompRenderer *, bool enabled);
/* Bind Enter and captured left click to a native menu's confirm buttons,
 * WASD/arrows to navigation, and Tab/right click to Start. Zero ends menu mode. */
void recomp_renderer_menu_confirm(RecompRenderer *, uint16_t buttons);
/* Opt into arrow keys as C-buttons and WASD as the analog stick. This mapping
 * remains available when mouse capture ends, including dialog/instrument modes. */
void recomp_renderer_keyboard_c_buttons(RecompRenderer *, bool enabled);
/* Opt into WASD stick input without changing the arrow mapping. In pad-only
 * mode, Return and Tab replace A and S for the N64 A and Start buttons. */
void recomp_renderer_wasd_stick(RecompRenderer *, bool enabled);
/* Native right-stick camera and D-pad C-buttons, independent of mouse capture.
 * The held camera state is neutral while unfocused or a UI captures input. */
void recomp_renderer_gamepad_camera_mode(RecompRenderer *, bool enabled);
RecompCameraStick recomp_renderer_camera_stick(RecompRenderer *);
RecompMouseFrame recomp_renderer_mouse_frame(RecompRenderer *);
bool recomp_renderer_capture(RecompRenderer *, const char *ppm_path);
#ifdef __cplusplus
}
#endif
#endif
