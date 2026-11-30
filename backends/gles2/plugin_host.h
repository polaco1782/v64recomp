#ifndef RECOMP_GLES_PLUGIN_HOST_H
#define RECOMP_GLES_PLUGIN_HOST_H
#include "cheats.h"
#include "host.h"
#include "rdp_plugin.h"
#include "timing.h"

/* Private bridge: GLES uses the existing game's runtime, including its
 * failure observers and cheat engine. Never link a second copy into gles3. */
#define RECOMP_GLES_HOST_VOID(X)                                                                                       \
    X(recomp_ai_pause_output, (Runtime * rt, bool p), (rt, p))                                                         \
    X(recomp_cheats_apply, (Runtime * rt, const RecompCheatCode *c, size_t n, bool b), (rt, c, n, b))                  \
    X(recomp_set_failure_handler, (RecompFailureHandler h, void *p), (h, p))
#ifdef _WIN32
#define RECOMP_GLES_HOST_WINDOWS(X) X(wchar_t *, recomp_wide_path, (const char *p), (p))
#else
#define RECOMP_GLES_HOST_WINDOWS(X)
#endif
#define RECOMP_GLES_HOST_RET(X)                                                                                        \
    X(bool, recomp_cheats_validate, (const Runtime *rt, const RecompCheatCode *c, size_t n, char *p, size_t s),        \
      (rt, c, n, p, s))                                                                                                \
    X(bool, recomp_create_directories, (const char *p), (p))                                                           \
    X(bool, recomp_save_image, (const char *p, const uint8_t *b, size_t n), (p, b, n))                                 \
    X(bool, recomp_vi_registers, (Runtime * rt, RecompViRegisters * v), (rt, v))                                       \
    X(RecompViState, recomp_vi_state, (Runtime * rt), (rt))                                                            \
    X(uint16_t, recomp_load16_shared, (Runtime * rt, uint32_t a), (rt, a))                                             \
    X(uint32_t, recomp_ram_address, (Runtime * rt, uint32_t a, size_t n), (rt, a, n))                                  \
    X(uint32_t, recomp_ram_address_write_slow, (Runtime * rt, uint32_t a, size_t n), (rt, a, n))                       \
    X(uint64_t, recomp_monotonic_ns, (void), ())                                                                       \
    X(uint64_t, recomp_timing_clock, (void), ())                                                                       \
    X(uint64_t, recomp_timing_thread_clock, (void), ())                                                                \
    RECOMP_GLES_HOST_WINDOWS(X)

typedef struct RecompGlesHost {
    size_t size, runtime_size;
    void (*fail)(const char *, uint32_t);
#define RECOMP_GLES_SLOT(ret, name, proto, args) ret(*name) proto;
#define RECOMP_GLES_VOID_SLOT(name, proto, args) RECOMP_GLES_SLOT(void, name, proto, args)
    RECOMP_GLES_HOST_RET(RECOMP_GLES_SLOT)
    RECOMP_GLES_HOST_VOID(RECOMP_GLES_VOID_SLOT)
#undef RECOMP_GLES_SLOT
#undef RECOMP_GLES_VOID_SLOT
} RecompGlesHost;

#endif
