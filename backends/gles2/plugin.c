#include "rdp_gles2.h"
#include <stdlib.h>
#include <string.h>

#ifndef __EMSCRIPTEN__
#include "plugin_host.h"
static const RecompGlesHost *host;

#define RECOMP_GLES_FORWARD(ret, name, proto, args)                                                                    \
    ret name proto {                                                                                                   \
        return host->name args;                                                                                        \
    }
#define RECOMP_GLES_VOID_FORWARD(name, proto, args)                                                                    \
    void name proto {                                                                                                  \
        host->name args;                                                                                               \
    }
RECOMP_GLES_HOST_RET(RECOMP_GLES_FORWARD)
RECOMP_GLES_HOST_VOID(RECOMP_GLES_VOID_FORWARD)
#undef RECOMP_GLES_FORWARD
#undef RECOMP_GLES_VOID_FORWARD

_Noreturn void recomp_fail(const char *message, uint32_t address) {
    host->fail(message, address);
    abort();
}
#endif

static void *create(const RecompRdpCreateInfo *info) {
#ifndef __EMSCRIPTEN__
    const RecompGlesHost *bridge = info->gles_host;
    if (!bridge || bridge->size != sizeof(*bridge) || bridge->runtime_size != sizeof(Runtime))
        return NULL;
    host = bridge;
#endif
    RecompRDPGles2 *s = recomp_rdp_gles2_create(info);
    if (!s)
        return NULL;
#ifdef RECOMP_GLES2_CHEATS
    recomp_rdp_gles2_enable_cheats(s, info->data_path);
#endif
#ifndef __EMSCRIPTEN__
    recomp_rdp_gles2_set_texture_path(s, info->data_path);
    const char *editor = getenv("RECOMP_GLES2_TEXTURE_EDITOR");
    if (info->texture_editor || !editor || strcmp(editor, "0"))
        recomp_rdp_gles2_enable_texture_editor(s);
#endif
    return s;
}

static void set_vi(void *s, const RecompViRegisters *vi, uint32_t base) {
    recomp_rdp_gles2_set_framebuffer(s, base, vi);
}

/* Exact C function types at the ABI boundary (no function-pointer casts). */
#define GLES_WRAP(ret, name, tail, args)                                                                               \
    static ret name(void *s tail) {                                                                                    \
        return recomp_rdp_gles2_##name args;                                                                           \
    }
#define GLES_VOID(name, tail, args)                                                                                    \
    static void name(void *s tail) {                                                                                   \
        recomp_rdp_gles2_##name args;                                                                                  \
    }
#define TAIL(...) , __VA_ARGS__
GLES_VOID(destroy, , (s))
GLES_VOID(set_midpoint, TAIL(const RecompRdpMidpoint *frame), (s, frame))
GLES_VOID(submit, TAIL(const uint32_t *w, size_t n, bool parked), (s, w, n, parked))
GLES_WRAP(bool, ready, TAIL(bool wait), (s, wait))
GLES_VOID(collect, TAIL(uint64_t *elapsed, uint64_t *cpu), (s, elapsed, cpu))
GLES_WRAP(bool, full_sync, , (s))
GLES_WRAP(bool, present, , (s))
GLES_WRAP(bool, input, TAIL(RecompPad *pad), (s, pad))
GLES_WRAP(RecompRumbleOutput, rumble_output, , (s))
GLES_WRAP(bool, capture, TAIL(const char *path), (s, path))
GLES_VOID(set_input_config, TAIL(const RecompRdpInputConfig *config), (s, config))
GLES_WRAP(RecompMouseFrame, mouse_frame, , (s))
GLES_WRAP(RecompCameraStick, camera_stick, , (s))
GLES_VOID(set_ram_scanout, , (s))
GLES_VOID(set_framebuffer_sizes, TAIL(const RecompFramebufferSize *sizes, size_t count), (s, sizes, count))
GLES_VOID(set_level_reflections, TAIL(RecompReflectionSource source), (s, source))
GLES_VOID(set_torch_source, TAIL(RecompTorchSource source), (s, source))
#undef TAIL
#undef GLES_WRAP
#undef GLES_VOID

static const RecompRdpPlugin api = {
    .abi = RECOMP_RDP_ABI_V1,
    .size = sizeof(api),
    .name = "GLES3",
    .create = create,
    .destroy = destroy,
    .submit = submit,
    .ready = ready,
    .collect = collect,
    .full_sync = full_sync,
    .set_vi = set_vi,
    .present = present,
    .input = input,
    .capture = capture,
    .set_input_config = set_input_config,
    .mouse_frame = mouse_frame,
    .camera_stick = camera_stick,
    .set_ram_scanout = set_ram_scanout,
    .set_framebuffer_sizes = set_framebuffer_sizes,
    .set_level_reflections = set_level_reflections,
    .set_torch_source = set_torch_source,
#ifndef __EMSCRIPTEN__
    .editor_paused_ns = recomp_rdp_gles2_editor_paused_ns,
#endif
    .rumble_output = rumble_output,
    .set_midpoint = set_midpoint,
};

#ifdef __EMSCRIPTEN__
const RecompRdpPlugin *recomp_rdp_builtin_gles(void) {
#else
RECOMP_RDP_EXPORT const RecompRdpPlugin *recomp_rdp_plugin_v1(void) {
#endif
    return &api;
}
