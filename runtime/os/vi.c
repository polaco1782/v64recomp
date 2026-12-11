#include "platform_internal.h"
#include "timing.h"
#include <math.h>

enum {
    VI_MODE_UPDATED = 1,
    VI_XSCALE_UPDATED = 2,
    VI_YSCALE_UPDATED = 4,
    VI_CONTROL_UPDATED = 8,
    VI_BUFFER_UPDATED = 0x10,
    VI_STATE_BLACK = 0x20,
    VI_STATE_REPEATLINE = 0x40,
    VI_STATE_FADE = 0x80,
    VI_CTRL_SERRATE = 0x40,
    VI_CTRL_ANTIALIAS = 0x300,
    VI_CTRL_DITHER_FILTER = 0x10000,
};

RecompViState recomp_vi_state(Runtime *rt) {
    return platform(rt)->vi;
}

/* The native VI manager advances one field per configured period. Sample
 * that clock without polling the scheduler or delivering a retrace event. */
static unsigned current_half_line(Runtime *rt) {
    RecompPlatform *p = platform(rt);
    if (!p->vi.mode)
        return 0;
    unsigned last = (p->vi_next_global ? p->scanout.v_sync : recomp_load32(rt, p->vi.mode + 16)) & 0x3ff;
    if (!last)
        return 0;
    uint64_t period = p->config.vi_period_ticks;
    uint64_t start = p->vi.manager_created ? p->next_vi - period : 0;
    uint64_t elapsed = recomp_count64(rt) - start;
    unsigned field = 0;
    if (p->vi.special_features & VI_CTRL_SERRATE)
        field = p->field ^ (unsigned)((elapsed / period) & 1);
    unsigned lines = (last - field) / 2 + 1;
    unsigned index = (unsigned)((double)(elapsed % period) * lines / (double)period);
    /* Very large virtual periods can round the final tick up in double. */
    if (index >= lines)
        index = lines - 1;
    return index * 2 + field;
}

void recomp_os_vi_get_current_line(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_v0(ctx) = mips_s32(current_half_line(rt));
}

// Return the current video field parity.
void recomp_os_vi_get_current_field(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_v0(ctx) = mips_s32((current_half_line(rt) & 1));
}

bool recomp_vi_latched_registers(Runtime *rt, RecompViRegisters *out) {
    RecompPlatform *p = platform(rt);
    if (!p->vi_next_global)
        return false;
    *out = p->scanout;
    return true;
}

static uint32_t vi_next_context(Runtime *rt) {
    RecompPlatform *p = platform(rt);
    return p->vi_next_global ? recomp_load32(rt, p->vi_next_global) : 0;
}

static void vi_set_flags(Runtime *rt, uint32_t context, uint16_t flags) {
    recomp_store16(rt, context, recomp_load16(rt, context) | flags);
}

/* The native manager can have received VI setters before an explicit SDK
 * swap first exposes the guest globals. Populate an uninitialized next
 * context from those setters while preserving guest repeat-line/fade data. */
static void vi_init_pending_context(Runtime *rt, uint32_t next) {
    RecompPlatform *p = platform(rt);
    if (!p->vi.manager_created || !p->vi.mode)
        recomp_fail("SDK VI context has no mode", next);
    uint16_t flags = p->vi_pending_flags | (recomp_load16(rt, next) & (VI_STATE_REPEATLINE | VI_STATE_FADE));
    recomp_store16(rt, next, flags);
    recomp_store16(rt, next + 2, (uint16_t)p->vi.retrace_count);
    recomp_store32(rt, next + 4, p->vi.framebuffer);
    recomp_store32(rt, next + 8, p->vi.mode);
    recomp_store32(rt, next + 12, p->vi.special_features);
    recomp_store32(rt, next + 16, p->vi_queue);
    recomp_store32(rt, next + 20, p->vi_message);
    uint32_t bits;
    memcpy(&bits, &p->vi.x_factor, sizeof(bits));
    recomp_store32(rt, next + 24, bits);
    uint32_t scale = recomp_load32(rt, p->vi.mode + 32) & 0xfff;
    recomp_store32(rt, next + 32, (uint32_t)((float)scale * p->vi.x_factor) & 0xfff);
    memcpy(&bits, &p->vi.y_factor, sizeof(bits));
    recomp_store32(rt, next + 36, bits);
}

static void select_framebuffer(Runtime *rt, RecompViState *vi, uint32_t framebuffer) {
    if (!vi->black && framebuffer && framebuffer != vi->current_framebuffer)
        recomp_timing_add(rt, RECOMP_TIMING_VI_SWAP, 0, 1);
    vi->current_framebuffer = framebuffer;
}

static void swap_vi_context(Runtime *rt, bool first_swap) {
    RecompPlatform *p = platform(rt);
    /* The checked bodies link __osViCurr immediately before __osViNext and
     * recycle a complete 48-byte context, including its event and scale data. */
    uint32_t next = recomp_load32(rt, p->vi_next_global);
    uint32_t current = recomp_load32(rt, p->vi_next_global - 4);
    if (!next || !current)
        recomp_fail("uninitialized SDK VI context", p->vi_next_global);
    recomp_ram_address(rt, next, 48);
    recomp_ram_address_write_slow(rt, current, 48);
    if (first_swap && !recomp_load32(rt, next + 8))
        vi_init_pending_context(rt, next);
    uint32_t mode = recomp_load32(rt, next + 8);
    if (!mode)
        recomp_fail("SDK VI context has no mode", next);
    recomp_ram_address(rt, mode, 80);
    uint32_t fb = recomp_load32(rt, next + 4);
    uint16_t flags = recomp_load16(rt, next);
    RecompViRegisters regs = recomp_vi_mode_registers(rt, mode, p->field);
    regs.status = recomp_load32(rt, next + 12);
    if (flags & VI_XSCALE_UPDATED)
        regs.x_scale = (regs.x_scale & ~0xfffu) | recomp_load32(rt, next + 32);
    if (flags & VI_YSCALE_UPDATED) {
        uint32_t bits = recomp_load32(rt, next + 36);
        float factor;
        memcpy(&factor, &bits, sizeof(factor));
        float scaled = (float)(regs.y_scale & 0xfff) * factor;
        /* IDO returns the unsigned sentinel for a negative integer result.
         * The GCC variants use TRUNC.W.S directly below 2^31. */
        if (!(scaled >= -0x1p31f && scaled < 0x1p32f))
            recomp_fail("invalid SDK VI context Y scale", next);
        uint32_t integer;
        if (scaled < 0) {
            int32_t truncated = (int32_t)scaled;
            integer = truncated < 0 && !p->vi_gcc_scale ? UINT32_MAX : (uint32_t)truncated;
        } else {
            integer = (uint32_t)scaled;
        }
        regs.y_scale = (regs.y_scale & ~0xfffu) | integer;
    }
    regs.origin =
        recomp_virtual_to_physical(rt, fb) + ((flags & (VI_STATE_REPEATLINE | VI_STATE_FADE)) ? 0 : regs.origin);
    if (flags & VI_STATE_BLACK)
        regs.h_start = 0;
    if (flags & VI_STATE_REPEATLINE)
        regs.y_scale = 0;
    if (flags & VI_STATE_FADE)
        regs.y_scale = (uint32_t)(recomp_load16(rt, next + 40) & 0x3ff) << 16;
    if (p->vi_offset_global) {
        uint32_t offset = recomp_load32(rt, p->vi_offset_global);
        regs.v_start += offset - (offset << 16);
    }
    recomp_store32(rt, next + 32, regs.x_scale);
    recomp_store32(rt, next + 44, regs.y_scale);
    recomp_store32(rt, p->vi_next_global - 4, next);
    recomp_store32(rt, p->vi_next_global, current);
    for (unsigned i = 0; i < 48; i += 4)
        recomp_store32(rt, current + i, recomp_load32(rt, next + i));

    p->scanout = regs;
    p->vi.mode = mode;
    p->mode_ctrl = recomp_load32(rt, mode + 4);
    p->vi.black = (flags & VI_STATE_BLACK) != 0;
    p->vi.special_features = regs.status;
    p->vi.framebuffer = fb;
    select_framebuffer(rt, &p->vi, fb);
    p->vi_queue = recomp_load32(rt, next + 16);
    p->vi_message = recomp_load32(rt, next + 20);
    p->vi.retrace_count = recomp_load16(rt, next + 2);
}

static void apply_vi_context(Runtime *rt, uint32_t next_global, uint32_t offset_global, bool gcc_scale) {
    RecompPlatform *p = platform(rt);
    if (next_global < 4 || (next_global & 3) || (offset_global & 3))
        recomp_fail("misaligned SDK VI globals", next_global);
    recomp_ram_address_write_slow(rt, next_global - 4, 8);
    if (offset_global)
        recomp_ram_address(rt, offset_global, 4);
    bool first_swap = !p->vi_next_global;
    p->vi_gcc_scale = gcc_scale;
    p->vi_next_global = next_global;
    p->vi_offset_global = offset_global;
    swap_vi_context(rt, first_swap);
}

static void initialize_vi_contexts(Runtime *rt, MipsContext *ctx, uint32_t contexts, uint32_t current_global,
                                   uint32_t mode, uint32_t framebuffer, RecompFunction swap) {
    uint32_t next = contexts + 48;
    recomp_fill_ram(rt, contexts, 0, 96);
    recomp_store32(rt, current_global, contexts);
    recomp_store32(rt, current_global + 4, next);
    recomp_store16(rt, next + 2, 1);
    recomp_store16(rt, contexts + 2, 1);
    recomp_store32(rt, next + 4, framebuffer);
    recomp_store32(rt, contexts + 4, framebuffer);
    recomp_store32(rt, next + 8, mode);
    recomp_store16(rt, next, VI_STATE_BLACK);
    recomp_store32(rt, next + 12, recomp_load32(rt, mode + 4));
    /* The SDK blanks VI at vertical blank and immediately latches the black
     * context. The presenter consumes that latch between guest dispatches. */
    swap(rt, ctx);
}

static uint32_t vi_initial_mode(uint32_t tv, uint32_t pal, uint32_t mpal, uint32_t ntsc) {
    return tv == 0 ? pal : tv == 2 ? mpal : ntsc;
}

void recomp_os_vi_init(Runtime *rt, MipsContext *ctx, uint32_t contexts, uint32_t current_global, uint32_t pal,
                       uint32_t mpal, uint32_t ntsc, uint32_t tv_global, RecompFunction swap) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t tv = recomp_load32(rt, tv_global);
    initialize_vi_contexts(rt, ctx, contexts, current_global, vi_initial_mode(tv, pal, mpal, ntsc),
                           UINT32_C(0x80000000), swap);
}

void recomp_os_vi_init_clock(Runtime *rt, MipsContext *ctx, uint32_t contexts, uint32_t current_global, uint32_t pal,
                             uint32_t mpal, uint32_t ntsc, uint32_t clock_global, uint32_t tv_global,
                             RecompFunction swap) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t tv = recomp_load32(rt, tv_global);
    recomp_store32(rt, clock_global, recomp_vi_clock_for_tv(tv));
    initialize_vi_contexts(rt, ctx, contexts, current_global, vi_initial_mode(tv, pal, mpal, ntsc), 0, swap);
}

void recomp_os_vi_init_ntsc_flag(Runtime *rt, MipsContext *ctx, uint32_t contexts, uint32_t current_global,
                                 uint32_t pal, uint32_t ntsc, uint32_t ntsc_flag, uint32_t clock_global,
                                 RecompFunction swap) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t tv = recomp_load32(rt, ntsc_flag) != 0;
    recomp_store32(rt, clock_global, recomp_vi_clock_for_tv(tv));
    initialize_vi_contexts(rt, ctx, contexts, current_global, tv ? ntsc : pal, 0, swap);
}

// This SDK revision saves the IPL TV type and selects MPAL for every value other than NTSC.
void recomp_os_vi_init_ntsc_mpal(Runtime *rt, MipsContext *ctx, uint32_t contexts, uint32_t current_global,
                                 uint32_t ntsc, uint32_t mpal, uint32_t tv_global, uint32_t saved_tv,
                                 uint32_t clock_global, RecompFunction swap) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t tv = recomp_load32(rt, tv_global);
    recomp_store32(rt, saved_tv, tv);
    recomp_store32(rt, clock_global, recomp_vi_clock_for_tv(tv == 1 ? 1 : 2));
    initialize_vi_contexts(rt, ctx, contexts, current_global, tv == 1 ? ntsc : mpal, 0, swap);
}

// Latch the pending VI registers for scanout and swap the guest context pointers.
void recomp_os_vi_swap_context(Runtime *rt, MipsContext *ctx, uint32_t next_global) {
    RECOMP_TRACE_OS(rt, ctx);
    (void)ctx;
    apply_vi_context(rt, next_global, 0, false);
}

// Set the signed scanline extension consumed by the next VI context swap.
void recomp_os_vi_extend_v_start(Runtime *rt, MipsContext *ctx, uint32_t offset_global) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_at(ctx) = mips_s32((offset_global + 0x8000u) & 0xffff0000u);
    recomp_store32(rt, offset_global, mips_reg_a0(ctx));
}

// Swap VI contexts and apply the guest's vertical start offset to scanout.
void recomp_os_vi_swap_context_offset(Runtime *rt, MipsContext *ctx, uint32_t next_global, uint32_t offset_global) {
    RECOMP_TRACE_OS(rt, ctx);
    (void)ctx;
    apply_vi_context(rt, next_global, offset_global, false);
}

// Swap VI contexts using the GCC SDK's vertical scale conversion.
void recomp_os_vi_swap_context_gcc(Runtime *rt, MipsContext *ctx, uint32_t next_global) {
    RECOMP_TRACE_OS(rt, ctx);
    (void)ctx;
    apply_vi_context(rt, next_global, 0, true);
}

// Swap VI contexts using GCC vertical scaling and the guest's vertical start offset.
void recomp_os_vi_swap_context_offset_gcc(Runtime *rt, MipsContext *ctx, uint32_t next_global, uint32_t offset_global) {
    RECOMP_TRACE_OS(rt, ctx);
    (void)ctx;
    apply_vi_context(rt, next_global, offset_global, true);
}

// Initialize the VI manager and latch its linked SDK contexts on the first call.
void recomp_os_create_vi_manager_with_init(Runtime *rt, MipsContext *ctx, RecompFunction initialize) {
    RECOMP_TRACE_OS(rt, ctx);
    RecompPlatform *p = platform(rt);
    if (p->vi.manager_created)
        return;
    uint64_t now = recomp_count64(rt);
    if (p->config.vi_period_ticks > UINT64_MAX - now)
        recomp_fail("VI schedule exhausted", 0);
    p->vi.manager_created = true;
    p->vi.black = true;
    p->vi_pending_flags = VI_STATE_BLACK;
    p->next_vi = now + p->config.vi_period_ticks;
    initialize(rt, ctx);
}

// Select the pending video mode and reset its control settings to the mode defaults.
void recomp_os_vi_set_mode(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    RecompPlatform *p = platform(rt);
    recomp_ram_address(rt, mips_reg_a0(ctx), 80);
    uint32_t next = vi_next_context(rt);
    if (next) {
        recomp_store32(rt, next + 8, mips_reg_a0(ctx));
        recomp_store16(rt, next, VI_MODE_UPDATED);
        recomp_store32(rt, next + 12, recomp_load32(rt, mips_reg_a0(ctx) + 4));
        return;
    }
    p->vi_pending_flags = VI_MODE_UPDATED;
    p->vi.mode = mips_reg_a0(ctx);
    /* osViSetMode assigns MODE_UPDATED to the next context's state, clearing
     * the BLACK bit set by manager initialization or an earlier osViBlack. */
    p->vi.black = false;
    p->vi.x_factor = p->vi.y_factor = 1.0f;
    p->mode_ctrl = (uint32_t)recomp_load(rt, p->vi.mode + 4, 4);
    p->vi.special_features = p->mode_ctrl;
}

static float vi_scale(MipsContext *ctx) {
    float value;
    memcpy(&value, &ctx->fpr[12], sizeof(value));
    if (!isfinite(value) || value < 0 || value > 16)
        recomp_fail("invalid VI scale factor", ctx->pc);
    return value;
}

// Set the horizontal scale factor for the pending video output.
void recomp_os_vi_set_x_scale(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    float factor = vi_scale(ctx);
    uint32_t next = vi_next_context(rt);
    if (next) {
        recomp_store32(rt, next + 24, (uint32_t)ctx->fpr[12]);
        uint32_t mode = recomp_load32(rt, next + 8);
        uint32_t scale = recomp_load32(rt, mode + 32) & 0xfff;
        recomp_store32(rt, next + 32, (uint32_t)((float)scale * factor) & 0xfff);
        vi_set_flags(rt, next, VI_XSCALE_UPDATED);
        return;
    }
    platform(rt)->vi_pending_flags |= VI_XSCALE_UPDATED;
    platform(rt)->vi.x_factor = factor;
}

// Set the vertical scale factor for the pending video output.
void recomp_os_vi_set_y_scale(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    float factor = vi_scale(ctx);
    uint32_t next = vi_next_context(rt);
    if (next) {
        recomp_store32(rt, next + 36, (uint32_t)ctx->fpr[12]);
        vi_set_flags(rt, next, VI_YSCALE_UPDATED);
        return;
    }
    platform(rt)->vi_pending_flags |= VI_YSCALE_UPDATED;
    platform(rt)->vi.y_factor = factor;
}

// Select whether the VI blanks the display on the next update.
void recomp_os_vi_black(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    bool black = (uint8_t)mips_reg_a0(ctx) != 0;
    uint32_t next = vi_next_context(rt);
    if (next) {
        uint16_t flags = recomp_load16(rt, next);
        recomp_store16(rt, next, black ? flags | VI_STATE_BLACK : flags & ~VI_STATE_BLACK);
        return;
    }
    RecompPlatform *p = platform(rt);
    p->vi_pending_flags = black ? p->vi_pending_flags | VI_STATE_BLACK : p->vi_pending_flags & ~VI_STATE_BLACK;
    p->vi.black = black;
}

// The VI manager latches the pending repeat-line flag on the next retrace.
void recomp_os_vi_repeat_line(Runtime *rt, MipsContext *ctx, uint32_t next_global) {
    RECOMP_TRACE_OS(rt, ctx);
    bool repeat = (uint8_t)mips_reg_a0(ctx) != 0;
    recomp_os_disable_int(rt, ctx);
    uint32_t next = recomp_load32(rt, next_global);
    uint16_t flags = recomp_load16(rt, next);
    recomp_store16(rt, next, repeat ? flags | VI_STATE_REPEATLINE : flags & ~VI_STATE_REPEATLINE);
    mips_reg_a0(ctx) = mips_reg_v0(ctx);
    recomp_os_restore_int(rt, ctx);
}

// Apply the requested video feature flags to the pending VI control register.
void recomp_os_vi_set_special_features(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    RecompPlatform *p = platform(rt);
    uint32_t next = vi_next_context(rt);
    uint32_t ctrl = next ? recomp_load32(rt, next + 12) : p->vi.special_features;
    uint32_t flags = mips_reg_a0(ctx), bits[] = {8, 4, 16};
    for (unsigned i = 0; i < 3; i++) {
        if (flags & (1u << (i * 2)))
            ctrl |= bits[i];
        if (flags & (2u << (i * 2)))
            ctrl &= ~bits[i];
    }
    if (flags & 0x40)
        ctrl = (ctrl | VI_CTRL_DITHER_FILTER) & ~(uint32_t)VI_CTRL_ANTIALIAS;
    if (flags & 0x80) {
        uint32_t mode_ctrl = next ? recomp_load32(rt, recomp_load32(rt, next + 8) + 4) : p->mode_ctrl;
        ctrl = (ctrl & ~(uint32_t)VI_CTRL_DITHER_FILTER) | (mode_ctrl & VI_CTRL_ANTIALIAS);
    }
    if (next) {
        recomp_store32(rt, next + 12, ctrl);
        vi_set_flags(rt, next, VI_CONTROL_UPDATED);
    } else {
        p->vi_pending_flags |= VI_CONTROL_UPDATED;
        p->vi.special_features = ctrl;
    }
}

// Select the queue, message and retrace interval for VI notifications.
void recomp_os_vi_set_event(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    RecompPlatform *p = platform(rt);
    uint32_t next = vi_next_context(rt);
    if (next) {
        recomp_store32(rt, next + 16, mips_reg_a0(ctx));
        recomp_store32(rt, next + 20, mips_reg_a1(ctx));
        recomp_store16(rt, next + 2, (uint16_t)mips_reg_a2(ctx));
        return;
    }
    p->vi_queue = mips_reg_a0(ctx);
    p->vi_message = mips_reg_a1(ctx);
    p->vi.retrace_count = (uint16_t)mips_reg_a2(ctx);
    p->retrace_phase = 0;
}

// Select the framebuffer to display at the next retrace.
void recomp_os_vi_swap_buffer(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    /* The SDK records the pending pointer even while VI output is black. */
    uint32_t next = vi_next_context(rt);
    if (next) {
        recomp_store32(rt, next + 4, mips_reg_a0(ctx));
        vi_set_flags(rt, next, VI_BUFFER_UPDATED);
        return;
    }
    platform(rt)->vi_pending_flags |= VI_BUFFER_UPDATED;
    platform(rt)->vi.framebuffer = mips_reg_a0(ctx);
}

// Return the guest address of the framebuffer currently selected for scanout.
void recomp_os_vi_get_current_framebuffer(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_v0(ctx) = mips_s32(platform(rt)->vi.current_framebuffer);
}

// Return the guest address of the framebuffer selected for the next retrace.
void recomp_os_vi_get_next_framebuffer(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t next = vi_next_context(rt);
    mips_reg_v0(ctx) = mips_s32((next ? recomp_load32(rt, next + 4) : platform(rt)->vi.framebuffer));
}

// Read the framebuffer from the SDK's linked current or pending VI context.
void recomp_os_vi_get_framebuffer_at(Runtime *rt, MipsContext *ctx, uint32_t context_global) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t framebuffer = recomp_load32(rt, recomp_load32(rt, context_global) + 4);
    recomp_checkpoint(rt);
    mips_reg_v0(ctx) = mips_s32(framebuffer);
}

// Return the type byte from the selected guest video mode.
void recomp_os_vi_get_current_mode(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t mode = platform(rt)->vi.mode;
    if (!mode)
        recomp_fail("VI mode query before mode selection", ctx->pc);
    mips_reg_v0(ctx) = mips_s32(recomp_load(rt, mode, 1));
}

void recomp_vi_poll(Runtime *rt, uint64_t now) {
    RecompPlatform *p = platform(rt);
    if (!p->vi.manager_created || now < p->next_vi)
        return;
    uint64_t due = (now - p->next_vi) / p->config.vi_period_ticks + 1;
    if (due > (UINT64_MAX - p->next_vi) / p->config.vi_period_ticks || due > UINT64_MAX - p->vi.retraces)
        recomp_fail("VI schedule exhausted", 0);
    p->next_vi += due * p->config.vi_period_ticks;
    p->vi.retraces += due;
    if (p->vi_next_global) {
        /* After the first swap both slots hold the same context. Pairs of
         * subsequent retraces preserve slot order and interlaced field parity. */
        unsigned swaps = due == 1 ? 1 : 2 + (unsigned)(due & 1);
        while (swaps--) {
            p->field = p->scanout.status & VI_CTRL_SERRATE ? p->field ^ 1u : 0;
            swap_vi_context(rt, false);
        }
    } else {
        p->field = p->vi.special_features & VI_CTRL_SERRATE ? p->field ^ (unsigned)(due & 1) : 0;
        select_framebuffer(rt, &p->vi, p->vi.framebuffer);
    }
    uint64_t count = p->vi.retrace_count ? p->vi.retrace_count : 1;
    uint64_t deliveries = due / count + (due % count + p->retrace_phase) / count;
    p->retrace_phase = (due % count + p->retrace_phase) % count;
    if (p->config.vi_intr_count)
        recomp_store(rt, p->config.vi_intr_count, (uint32_t)p->vi.retraces, 4);
    if (p->config.current_time)
        recomp_store(rt, p->config.current_time, recomp_get_time(rt), 8);
    if (p->config.base_counter)
        recomp_store(rt, p->config.base_counter, recomp_cpu_count_at(rt, now), 4);
    /* A host stall (such as reloading textures) must not replay a queue full
     * of old VI notifications before pending SP/DP completions are delivered.
     * Those completions share the game's scheduler queue and can be lost,
     * leaving the guest waiting forever. Coalesce overdue notifications while
     * retaining the elapsed retraces and the requested retrace-count phase. */
    if (p->vi_queue && deliveries)
        (void)recomp_queue_send(rt, p->vi_queue, p->vi_message, RECOMP_MESG_NOBLOCK, false);
}

RecompViRegisters recomp_vi_mode_registers(Runtime *rt, uint32_t mode, unsigned field) {
    uint32_t field_mode = mode + field * 20;
    return (RecompViRegisters){
        .origin = recomp_load32(rt, field_mode + 40),
        .current_line = field,
        .width = (uint32_t)recomp_load(rt, mode + 8, 4),
        .intr = (uint32_t)recomp_load(rt, field_mode + 56, 4),
        .burst = (uint32_t)recomp_load(rt, mode + 12, 4),
        .v_sync = (uint32_t)recomp_load(rt, mode + 16, 4),
        .h_sync = (uint32_t)recomp_load(rt, mode + 20, 4),
        .leap = (uint32_t)recomp_load(rt, mode + 24, 4),
        .h_start = (uint32_t)recomp_load(rt, mode + 28, 4),
        .v_start = (uint32_t)recomp_load(rt, field_mode + 48, 4),
        .v_burst = (uint32_t)recomp_load(rt, field_mode + 52, 4),
        .x_scale = (uint32_t)recomp_load(rt, mode + 32, 4),
        .y_scale = (uint32_t)recomp_load(rt, field_mode + 44, 4),
    };
}

bool recomp_vi_registers(Runtime *rt, RecompViRegisters *regs) {
    RecompViState vi = recomp_vi_state(rt);
    if (!regs || !vi.mode)
        return false;
    if (recomp_vi_latched_registers(rt, regs))
        return true;
    *regs = recomp_vi_mode_registers(rt, vi.mode, 0);
    regs->status = vi.black || !vi.framebuffer ? vi.special_features & ~3u : vi.special_features;
    regs->origin = !vi.black && vi.framebuffer ? recomp_ram_address(rt, vi.framebuffer, 1) + regs->origin : 0;
    regs->x_scale = (regs->x_scale & ~0xfffu) | ((uint32_t)((regs->x_scale & 0xfff) * vi.x_factor) & 0xfff);
    regs->y_scale = (regs->y_scale & ~0xfffu) | ((uint32_t)((regs->y_scale & 0xfff) * vi.y_factor) & 0xfff);
    /* Games can suppress scanout with a reversed active interval while
     * preparing their first framebuffer. */
    if ((regs->h_start & 0x3ff) <= ((regs->h_start >> 16) & 0x3ff) ||
        (regs->v_start & 0x3ff) <= ((regs->v_start >> 16) & 0x3ff) || !regs->width || !(regs->x_scale & 0xfff) ||
        !(regs->y_scale & 0xfff))
        regs->status &= ~3u;
    if (!vi.black && vi.framebuffer)
        recomp_physical_address(rt, regs->origin, 1);
    return true;
}
