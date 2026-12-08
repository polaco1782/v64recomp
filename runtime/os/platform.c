#include "platform_internal.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>

static void poll_platform(Runtime *rt) {
    RecompPlatform *p = platform(rt);
    uint64_t now = recomp_count64(rt);
    if (p->initialized)
        recomp_ai_poll(rt);
    recomp_pi_service(rt);
    recomp_vi_poll(rt, now);
}

bool recomp_platform_init(Runtime *rt, const RecompPlatformConfig *config) {
    if (rt->platform || !rt->clock || !rt->scheduler || !rt->rom || !config || !config->vi_period_ticks ||
        (config->code_load_count && !config->code_loads) || (config->sram_size && config->sram_size != 32768))
        return false;
    uint32_t addresses[] = {config->clock_rate,   config->final_rom,     config->timer_list,     config->current_time,
                            config->base_counter, config->vi_intr_count, config->app_nmi_buffer, config->vi_clock};
    const unsigned sizes[] = {8, 4, 4, 8, 4, 4, 64, 4};
    for (unsigned i = 0; i < sizeof(addresses) / sizeof(addresses[0]); i++)
        if (addresses[i]) {
            if (addresses[i] % (sizes[i] == 8 ? 8 : 4))
                return false;
            recomp_ram_address(rt, addresses[i], sizes[i]);
        }
    for (size_t i = 0; i < config->code_load_count; i++) {
        const RecompBootLoad *s = &config->code_loads[i];
        uint32_t offset = s->rom_offset;
        if (s->section >= rt->section_count || !s->size || s->vram % 4 || s->size % 4 ||
            !recomp_pi_rom_range(rt, &offset, s->size) || offset != s->rom_offset)
            return false;
        if ((uint64_t)s->vram + s->size > (UINT64_C(1) << 32))
            return false;
        uint32_t physical = s->vram >= 0xc0000000 ? s->vram : recomp_ram_address(rt, s->vram, s->size);
        for (size_t j = 0; j < i; j++) {
            const RecompBootLoad *old = &config->code_loads[j];
            uint32_t other = old->vram >= 0xc0000000 ? old->vram : recomp_ram_address(rt, old->vram, old->size);
            bool overlap = physical < (uint64_t)other + old->size && other < (uint64_t)physical + s->size;
            const uint32_t *groups = config->code_load_groups;
            if (old->section == s->section || (overlap && (!groups || !groups[i] || groups[i] != groups[j])))
                return false;
        }
    }
    RecompPlatform *p = calloc(1, sizeof(*p));
    if (!p)
        return false;
    p->config = *config;
    p->code_load_state = calloc(config->code_load_count ? config->code_load_count : 1, sizeof(*p->code_load_state));
    if (!p->code_load_state) {
        free(p);
        return false;
    }
    for (size_t i = 0; i < config->code_load_count; i++) {
        const RecompBootLoad *s = &config->code_loads[i];
        bool mapped = s->vram >= 0xc0000000;
        p->has_tlb_code |= mapped;
        p->code_load_state[i].physical = mapped ? UINT32_MAX : recomp_ram_address(rt, s->vram, s->size);
    }
    if (config->sram_size) {
        p->sram = malloc(config->sram_size);
        if (!p->sram) {
            free(p->code_load_state);
            free(p);
            return false;
        }
        memset(p->sram, 0xff, config->sram_size);
        if (config->sram_path) {
            FILE *save = fopen(config->sram_path, "rb");
            bool valid = true;
            if (save) {
                valid = fread(p->sram, 1, config->sram_size, save) == config->sram_size && fgetc(save) == EOF;
                if (fclose(save))
                    valid = false;
                RECOMP_LOG("save", "SRAM load path=%s bytes=%" PRIu32 " result=%s", config->sram_path,
                           config->sram_size, valid ? "ok" : "invalid image/read failure");
            } else {
                valid = errno == ENOENT;
                RECOMP_LOG("save", "SRAM load path=%s result=%s", config->sram_path,
                           valid ? "new image (initial=0xff)" : strerror(errno));
            }
            if (!valid) {
                free(p->sram);
                free(p->code_load_state);
                free(p);
                return false;
            }
        }
        RECOMP_LOG("save", "SRAM configured bytes=%" PRIu32 " path=%s", config->sram_size,
                   config->sram_path ? config->sram_path : "memory");
    }
    p->vi.retrace_count = 1;
    rt->platform = p;
    recomp_pi_refresh_code_mappings(rt);
    rt->destroy_platform = recomp_platform_destroy;
    rt->poll_platform = poll_platform;
    return true;
}

void recomp_platform_destroy(Runtime *rt) {
    if (!rt->platform)
        return;
    free(rt->platform->sram);
    free(rt->platform->flash);
    free(rt->platform->code_load_state);
    free(rt->platform);
    rt->platform = NULL;
    rt->destroy_platform = NULL;
    rt->poll_platform = NULL;
    rt->platform_initialized = false;
}

uint64_t recomp_platform_next_deadline(Runtime *rt) {
    const RecompPlatform *p = platform(rt);
    uint64_t next = p->vi.manager_created ? p->next_vi : UINT64_MAX;
    if (p->ai.queued) {
        const AiBuffer *head = &p->ai_buffers[0];
        /* recomp_ai_poll completes fractional endpoints on the following tick. */
        uint64_t end = head->end + (head->end_fraction != 0);
        if (end < next)
            next = end;
    }
    return next;
}

// Initialize guest OS globals, audio clock defaults, timers and floating-point control state.
static void initialize(Runtime *rt, MipsContext *ctx, RecompFunction init_pi_timing) {
    RecompPlatform *p = platform(rt);
    if (p->initialized)
        recomp_fail("repeated OS initialization", ctx->pc);
    if (init_pi_timing)
        init_pi_timing(rt, ctx);
    p->initialized = true;
    rt->platform_initialized = true;
    recomp_si_end_boot(rt);
    uint32_t tv = (uint32_t)recomp_load(rt, UINT32_C(0x80000300), 4);
    p->ai.clock = recomp_vi_clock_for_tv(tv);
    if (p->config.vi_clock)
        recomp_store(rt, p->config.vi_clock, p->ai.clock, 4);
    p->ai.dac_rate = 16384;
    p->ai.bit_rate = 16;
    p->ai.enabled = true;
    p->ai.frequency = p->ai.clock / p->ai.dac_rate;
    if (p->config.clock_rate)
        recomp_store(rt, p->config.clock_rate, recomp_clock_frequency(rt), 8);
    if (p->config.final_rom)
        recomp_store(rt, p->config.final_rom, 1, 4);
    if (p->config.app_nmi_buffer && !recomp_load(rt, UINT32_C(0x8000030c), 4))
        for (unsigned i = 0; i < 64; i++)
            recomp_store(rt, p->config.app_nmi_buffer + i, 0, 1);
    ctx->fcr31 = UINT32_C(0x01000800);
    if (p->config.timer_list)
        recomp_store(rt, p->config.timer_list, recomp_clock_timer_sentinel(rt), 4);
    if (rt->poll_clock)
        rt->poll_clock(rt);
    /* Scheduler event delivery and coherent RAM cover the SDK's exception
     * vector setup and cache maintenance. */
}

// Initialize the guest OS services and boot globals.
void recomp_os_initialize(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    initialize(rt, ctx, NULL);
}

// Apply the linked PI timing setup before initializing the guest OS services.
void recomp_os_initialize_pi_timing(Runtime *rt, MipsContext *ctx, RecompFunction init_pi_timing) {
    RECOMP_TRACE_OS(rt, ctx);
    initialize(rt, ctx, init_pi_timing);
}

// GCC libultra can inline the PI timing record stores into __osInitialize_common.
void recomp_os_initialize_inline_pi_timing(Runtime *rt, MipsContext *ctx, uint32_t cart_type, uint32_t dom2_type) {
    recomp_os_create_speed_param(rt, ctx, cart_type, dom2_type);
    recomp_os_initialize(rt, ctx);
}

// Return the configured RDRAM size in bytes.
void recomp_os_get_mem_size(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_v0(ctx) = mips_s32(rt->rdram_size);
}
