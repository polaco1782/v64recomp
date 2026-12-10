#ifndef RECOMP_RDP_PLUGIN_H
#define RECOMP_RDP_PLUGIN_H
#include "torch_lights.h"

#ifdef __cplusplus
extern "C" {
#endif

#define RECOMP_RDP_ABI_V1 1u
#define RECOMP_RDP_ENTRY_V1 "recomp_rdp_plugin_v1"
#define RECOMP_RDP_WINDOW_WIDTH 1280
#define RECOMP_RDP_WINDOW_HEIGHT 960
#if defined(_WIN32)
#define RECOMP_RDP_EXPORT __declspec(dllexport)
#elif defined(__GNUC__)
#define RECOMP_RDP_EXPORT __attribute__((visibility("default")))
#else
#define RECOMP_RDP_EXPORT
#endif

typedef struct RecompRdpInputConfig {
    bool mouse_enabled, mouse_gameplay, keyboard_c_buttons, gamepad_camera;
    bool separate_mouse_actions, wasd_stick;
    uint16_t menu_confirm;
    void (*fov_adjust)(int);
    bool (*aspect_update)(void *, float);
    void *aspect_userdata;
} RecompRdpInputConfig;

/* Version 1 is a same-process C ABI. No C++ ownership crosses this boundary.
 * RDRAM is shared, with guest byte a at rdram[a ^ 3] on little-endian hosts.
 * The runtime token is opaque to independent plugins. The private GLES
 * compatibility services are not part of the portable contract. */
typedef struct RecompRdpCreateInfo {
    uint32_t size;
    uint8_t *rdram;
    size_t rdram_size;
    const char *title, *data_path;
    void (*fail)(const char *, uint32_t);
    Runtime *runtime;
    bool texture_editor;
    const void *gles_host;
    /* Optional canonical big-endian ROM header, valid for the create call. */
    const uint8_t *rom_header;
    size_t rom_header_size;
    /* Optional live accessory control, called on the input owner thread. */
    void (*toggle_rumble)(Runtime *, unsigned port, const RecompRumbleOutput *);
    /* Optional Rice/GLideN64 ZIP selected by the host, UTF-8. */
    const char *texture_pack;
    bool log_texture_loads;
    /* Optional title-specific action for an F4 key press in the game window. */
    void (*f4_pressed)(void);
    /* Optional presentation preference. A zero-initialized host selects 60fps mode. */
    bool native_frame_rate;
} RecompRdpCreateInfo;

static inline bool recomp_rdp_native_rate(const RecompRdpCreateInfo *info) {
    return info->size >= offsetof(RecompRdpCreateInfo, native_frame_rate) + sizeof(info->native_frame_rate) &&
           info->native_frame_rate;
}

static inline bool recomp_rdp_same_scanout(const RecompViRegisters *a, const RecompViRegisters *b) {
    return (a->status & 3) >= 2 && !(a->status & 0x40) && a->status == b->status && a->width == b->width && a->x_scale == b->x_scale &&
           a->y_scale == b->y_scale && a->h_start == b->h_start && a->v_start == b->v_start && a->v_sync == b->v_sync &&
           a->h_sync == b->h_sync;
}

enum { RECOMP_RDP_FRAME_SLOTS = 4 };

typedef struct RecompRdpMidpoint {
    const uint32_t *words;
    size_t count;
    uint32_t address;
    unsigned slot;
    bool matrix_task;
} RecompRdpMidpoint;

/* Replay this task's verified RSP program in a private, installed-size copy
 * of RDRAM. Call only during prepare_rsp_interpolation. Returned words stay
 * immutable through collection of the corresponding native submission. */
typedef const uint32_t *(*RecompRdpReplayTask)(void *context, uint8_t *private_ram, size_t *word_count);

typedef struct RecompRdpPlugin {
    uint32_t abi, size;
    const char *name;
    void *(*create)(const RecompRdpCreateInfo *);
    void (*destroy)(void *);
    /* All callbacks are on the owner. Submit receives native uint32_t RDP
     * words in bus order, from the recompiled RSP or DPC. The guest cannot
     * run during submit; guest_parked additionally promises it remains
     * parked through collect (the synchronous raw DPC path).
     * The buffer stays immutable through collect. submit must not use live
     * RDRAM on a worker while the guest is running. collect is on the host
     * with the guest parked and must publish all RDRAM writes before return.
     * ready(wait=true) must guarantee collection can proceed. */
    void (*submit)(void *, const uint32_t *, size_t, bool guest_parked);
    bool (*ready)(void *, bool wait);
    void (*collect)(void *, uint64_t *elapsed_ns, uint64_t *cpu_ns);
    /* Whether the last collected batch encountered an RDP FULL_SYNC. The
     * frontend alone owns guest SP and DP interrupts. */
    bool (*full_sync)(void *);
    /* VI registers are a snapshot; base is the pre-field-offset buffer address.
     * A NULL snapshot means the guest hasn't programmed the VI yet. */
    void (*set_vi)(void *, const RecompViRegisters *, uint32_t base);
    /* Returns true only for an interpolated presentation. */
    bool (*present)(void *);
    /* Optional presentation, input and GLES-specific features. */
    bool (*input)(void *, RecompPad *);
    bool (*capture)(void *, const char *);
    void (*set_input_config)(void *, const RecompRdpInputConfig *);
    RecompMouseFrame (*mouse_frame)(void *);
    RecompCameraStick (*camera_stick)(void *);
    void (*set_ram_scanout)(void *);
    void (*set_framebuffer_sizes)(void *, const RecompFramebufferSize *, size_t);
    void (*set_level_reflections)(void *, RecompReflectionSource);
    void (*set_torch_source)(void *, RecompTorchSource);
    uint64_t (*editor_paused_ns)(void);
    /* Optional tail extension. Port 1 uses the same gamepad as input(). */
    RecompRumbleOutput (*rumble_output)(void *);
    /* Optional. Owner-side VI, presentation and input callbacks can use published
     * state while a graphics batch is pending. Other callbacks retain their fences. */
    bool (*can_present_pending)(void *);
    /* Optional native display-list path for a verified microcode. False declines
     * before executing the list. True completes SP; full_sync() reports DP. */
    bool (*submit_display_list)(void *, const RecompGraphicsMicrocode *, uint32_t code, uint32_t data, uint32_t list,
                                uint32_t list_bytes);
    void (*set_rdp_half_hook)(void *, RecompRdpHalfHook);
    /* Optional. Update the game window on the owner thread. */
    void (*set_window_title)(void *, const char *title);
    /* Optional read-only view of a verified task before native RSP execution.
     * Used to prepare presentation geometry. No guest events or writes. */
    void (*prepare_rsp_interpolation)(void *, const RecompGraphicsMicrocode *, const uint32_t task[16],
                                      RecompRdpReplayTask, void *context);
    /* Optional. Supplied immediately before native submit. Words have the same
     * lifetime as native submit words. All midpoint output is presentation-only. */
    void (*set_midpoint)(void *, const RecompRdpMidpoint *);
    /* Optional. Show a cached midpoint for this VI. False requests ordinary
     * present instead. A plugin with its own surface scheduler can omit this. */
    bool (*present_midpoint)(void *, unsigned slot);
} RecompRdpPlugin;

typedef const RecompRdpPlugin *(*RecompRdpEntry)(void);

#ifdef __cplusplus
}
#endif
#endif
