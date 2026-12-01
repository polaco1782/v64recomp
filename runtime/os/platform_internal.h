#ifndef RECOMP_OS_PLATFORM_INTERNAL_H
#define RECOMP_OS_PLATFORM_INTERNAL_H

#include "runtime.h"
#include "runtime_debug.h"

typedef struct AiBuffer {
    uint32_t address, length, dac_rate, start_fraction, end_fraction;
    uint64_t start, end;
} AiBuffer;

struct RecompPlatform {
    RecompPlatformConfig config;
    RecompViState vi;
    RecompViRegisters scanout;
    uint32_t vi_next_global, vi_offset_global;
    unsigned field;
    bool vi_gcc_scale;
    uint16_t vi_pending_flags;
    RecompAiState ai;
    AiBuffer ai_buffers[2];
    RecompAiOutput ai_output;
    uint64_t ai_pending_events;
    bool initialized, pi_created;
    uint32_t vi_queue, vi_message, pi_queue, mode_ctrl;
    uint64_t next_vi, retrace_phase;
    uint32_t *code_received;
    uint8_t *sram;
};

static inline RecompPlatform *platform(Runtime *rt) {
    if (!rt->platform)
        recomp_fail("native platform not initialized", 0);
    return rt->platform;
}

static inline uint32_t recomp_vi_clock_for_tv(uint32_t tv) {
    return tv == 0 ? UINT32_C(49656530) : tv == 2 ? UINT32_C(48628316) : UINT32_C(48681812);
}

void recomp_ai_poll(Runtime *rt);
void recomp_pi_service(Runtime *rt);
bool recomp_pi_rom_range(Runtime *rt, uint32_t *offset, uint32_t bytes);
void recomp_vi_poll(Runtime *rt, uint64_t now);

#endif
