#include "platform_internal.h"

static void output_ai(Runtime *rt, void *opaque) {
    AiBuffer *buffer = opaque;
    RecompPlatform *p = platform(rt);
    if (p->ai_output.start &&
        !p->ai_output.start(rt, p->ai_output.opaque, buffer->address, buffer->length, p->ai.clock, buffer->dac_rate))
        recomp_fail("native AI output failed", buffer->address);
}

static void start_ai(Runtime *rt, AiBuffer *buffer, uint64_t start, uint32_t fraction) {
    RecompPlatform *p = platform(rt);
    uint64_t units = (uint64_t)(buffer->length / 4) * recomp_clock_frequency(rt) * buffer->dac_rate + fraction;
    uint64_t ticks = units / p->ai.clock;
    if (ticks >= UINT64_MAX - start)
        recomp_fail("AI DMA schedule exhausted", buffer->address);
    buffer->start = start;
    buffer->start_fraction = fraction;
    buffer->end = start + ticks;
    buffer->end_fraction = (uint32_t)(units % p->ai.clock);
    recomp_on_host(rt, output_ai, buffer);
}

void recomp_ai_poll(Runtime *rt) {
    RecompPlatform *p = platform(rt);
    uint64_t now = recomp_count64(rt);
    while (p->ai.queued) {
        AiBuffer *b = &p->ai_buffers[0];
        if (now < b->end || (now == b->end && b->end_fraction))
            break;
        uint64_t next_start = b->end;
        uint32_t fraction = b->end_fraction;
        p->ai.completed++;
        p->ai_pending_events++;
        p->ai.queued--;
        if (p->ai.queued) {
            p->ai_buffers[0] = p->ai_buffers[1];
            start_ai(rt, &p->ai_buffers[0], next_start, fraction);
        }
    }
    p->ai.address = p->ai.length = 0;
    if (p->ai.queued) {
        const AiBuffer *b = &p->ai_buffers[0];
        uint64_t units = (now - b->start) * p->ai.clock;
        uint64_t samples =
            units < b->start_fraction ? 0 : (units - b->start_fraction) / (recomp_clock_frequency(rt) * b->dac_rate);
        p->ai.address = b->address + (uint32_t)samples * 4;
        p->ai.length = (b->length - (uint32_t)samples * 4) & ~UINT32_C(7);
    }
    /* Owner-thread transport. Retry a full pending FIFO; guest queues retain
     * their ordinary nonblocking drop behavior after scheduler delivery. */
    while (p->ai_pending_events && recomp_event_post(rt, 6)) {
        p->ai_pending_events--;
        p->ai.events++;
    }
}

RecompAiState recomp_ai_state(Runtime *rt) {
    if (!rt->platform)
        return (RecompAiState){0};
    if (rt->platform->initialized)
        recomp_ai_poll(rt);
    return rt->platform->ai;
}

void recomp_ai_write_rate(Runtime *rt, uint32_t bus, uint32_t value) {
    RecompPlatform *p = platform(rt);
    if (bus == 0x04500014) {
        p->ai.bit_rate = (value & 15) + 1;
        return;
    }
    recomp_ai_poll(rt);
    p->ai.dac_rate = (value & 0x3fff) + 1;
    p->ai.frequency = p->ai.clock / p->ai.dac_rate;
}

bool recomp_ai_set_output(Runtime *rt, const RecompAiOutput *output) {
    if (!rt->platform)
        return false;
    /* Detaching is always permitted so a sink can be destroyed before Runtime.
     * Late attachment would miss PCM for an already active DMA. */
    if (output && platform(rt)->ai.queued)
        return false;
    platform(rt)->ai_output = output ? *output : (RecompAiOutput){0};
    return true;
}

void recomp_ai_pause_output(Runtime *rt, bool paused) {
    if (rt->platform && rt->platform->ai_output.pause)
        rt->platform->ai_output.pause(rt->platform->ai_output.opaque, paused);
}

// Return the remaining byte count for the active audio DMA buffer.
void recomp_os_ai_get_length(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    RecompAiState state = recomp_ai_state(rt);
    mips_reg_v0(ctx) = state.length;
}

// Report whether both audio DMA FIFO slots are occupied.
void recomp_os_ai_device_busy(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_v0(ctx) = mips_s32(recomp_ai_state(rt).queued == 2);
}

// Return the AI status bits for DMA activity and a full FIFO.
void recomp_os_ai_get_status(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    RecompAiState state = recomp_ai_state(rt);
    mips_reg_v0(ctx) =
        mips_s32((state.queued ? UINT32_C(0x40000000) : 0) | (state.queued == 2 ? UINT32_C(0x80000000) : 0));
}

// Queue a PCM buffer for audio DMA, returning -1 if the FIFO is full.
void recomp_os_ai_set_next_buffer(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    RecompPlatform *p = platform(rt);
    if (!p->initialized)
        recomp_fail("AI DMA before OS initialization", ctx->pc);
    recomp_ai_poll(rt);
    if (p->ai.queued == 2) {
        p->ai.rejected++;
        mips_reg_v0(ctx) = mips_s32(-1);
        return;
    }
    uint32_t address = mips_reg_a0(ctx), bytes = mips_reg_a1(ctx);
    /* A zero AI length does not enqueue DMA. Rayman 2 primes its audio ring
     * with an empty buffer before the first synthesis task. */
    if (!bytes) {
        mips_reg_v0(ctx) = 0;
        return;
    }
    if (address % 8 || bytes % 8 || bytes > UINT32_C(0x3fff8))
        recomp_fail("unsupported or unaligned AI buffer", ctx->pc);
    uint32_t physical = recomp_dma_address(rt, address, bytes, false);
    if (physical % 8)
        recomp_fail("unaligned physical AI buffer", physical);
    AiBuffer buffer = {.address = physical, .length = bytes, .dac_rate = p->ai.dac_rate};
    if (!p->ai.queued)
        start_ai(rt, &buffer, recomp_count64(rt), 0);
    p->ai_buffers[p->ai.queued++] = buffer;
    p->ai.submissions++;
    RECOMP_STAT_ADD(rt, ai_bytes, bytes);
    recomp_ai_poll(rt);
    mips_reg_v0(ctx) = 0;
}

// Set the audio clock divisor and return the sample rate it produces.
void recomp_os_ai_set_frequency(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    RecompPlatform *p = platform(rt);
    if (!p->initialized)
        recomp_fail("AI frequency before OS initialization", ctx->pc);
    recomp_ai_poll(rt);
    uint32_t frequency = mips_reg_a0(ctx), clock = p->ai.clock;
    if (!frequency)
        recomp_fail("unsupported zero AI frequency", ctx->pc);
    if (frequency > clock) {
        mips_reg_v0(ctx) = mips_s32(-1);
        return;
    }
    /* Preserve SDK binary32 rounding; a double/integer shortcut can choose a
     * different divisor. Only the temporary context's scratch FPRs change. */
    MipsContext scratch = *ctx;
    scratch.fpr[0] = clock;
    mips_fp_convert(&scratch, 2, 0, MIPS_FP_W, MIPS_FP_S, -1);
    scratch.fpr[0] = frequency;
    mips_fp_convert(&scratch, 4, 0, MIPS_FP_W, MIPS_FP_S, -1);
    mips_fp_binary(&scratch, 6, 2, 4, MIPS_FP_S, MIPS_FP_DIV);
    scratch.fpr[2] = UINT32_C(0x3f000000);
    mips_fp_binary(&scratch, 8, 6, 2, MIPS_FP_S, MIPS_FP_ADD);
    uint32_t saved_fcr31 = scratch.fcr31;
    mips_fp_convert(&scratch, 10, 8, MIPS_FP_S, MIPS_FP_W, 1);
    ctx->fcr31 = saved_fcr31; /* SDK restores FCSR saved before its truncation. */
    uint32_t dac = scratch.fpr[10];
    if (dac < 132) {
        mips_reg_v0(ctx) = mips_s32(-1);
        return;
    }
    uint32_t bit_rate = (dac / 66) & 255;
    if (bit_rate > 16)
        bit_rate = 16;
    /* Future AI DMA support must model the hardware's 14-bit DAC register for
     * unusually low rates. This startup subset rejects that unsupported case. */
    if (dac > 16384)
        recomp_fail("unsupported AI divisor above hardware range", ctx->pc);
    if (p->ai.queued && dac != p->ai.dac_rate)
        recomp_fail("AI frequency changes during DMA require explicit support", ctx->pc);
    p->ai.dac_rate = dac;
    p->ai.bit_rate = bit_rate;
    p->ai.frequency = clock / dac;
    p->ai.enabled = true;
    mips_reg_v0(ctx) = mips_s32(p->ai.frequency);
}
