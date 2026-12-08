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
    bool initialized, pi_created, pi_request_pending;
    uint32_t pi_access_queue, pi_request;
    uint32_t vi_queue, vi_message, pi_queue, mode_ctrl;
    uint64_t next_vi, retrace_phase;

    struct {
        uint32_t physical, received;
    } *code_load_state;

    bool has_tlb_code;
    uint8_t *sram;
    struct FlashRam *flash;
    uint32_t flash_version;
};

static inline RecompPlatform *platform(Runtime *rt) {
    if (!rt->platform)
        recomp_fail("native platform not initialized", 0);
    return rt->platform;
}

static inline uint32_t recomp_vi_clock_for_tv(uint32_t tv) {
    return tv == 0 ? UINT32_C(49656530) : tv == 2 ? UINT32_C(48628316) : UINT32_C(48681812);
}

/* The caller holds the interrupt mask while changing the handle list. */
static inline void link_pi_handle(Runtime *rt, uint32_t handle, uint32_t table_head) {
    recomp_store32(rt, handle, recomp_load32(rt, table_head));
    recomp_store32(rt, table_head, handle);
}

static inline bool recomp_flash_matches_handle(const RecompPlatform *p, uint32_t handle, uint32_t base) {
    return p->flash && handle && base == UINT32_C(0xa8000000);
}

enum { FLASH_CART_BASE = 0x08000000, FLASH_COMMAND_OFFSET = 0x10000 };

uint32_t recomp_flash_read_word(Runtime *rt, uint32_t offset);
void recomp_flash_write_word(Runtime *rt, uint32_t offset, uint32_t value);
void recomp_flash_dma(Runtime *rt, uint32_t address, uint32_t offset, uint32_t size, bool write);
void recomp_ai_poll(Runtime *rt);
void recomp_pi_service(Runtime *rt);
bool recomp_pi_rom_range(Runtime *rt, uint32_t *offset, uint32_t bytes);
void recomp_vi_poll(Runtime *rt, uint64_t now);

#endif
