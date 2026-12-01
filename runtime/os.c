#include "runtime.h"
#include "runtime_debug.h"

static uint32_t argument(MipsContext *ctx, unsigned index) {
    return (uint32_t)ctx->gpr[4 + index];
}

static int32_t signed_argument(MipsContext *ctx, unsigned index) {
    return (int32_t)mips_i32(ctx->gpr[4 + index]);
}

static void result(MipsContext *ctx, int32_t value) {
    mips_set(ctx, 2, mips_s32((uint32_t)value));
}

void recomp_os_disable_int(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    result(ctx, rt->interrupts_disabled ? 0 : 1);
    rt->interrupts_disabled = true;
}

void recomp_os_restore_int(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    rt->interrupts_disabled = !(argument(ctx, 0) & 1);
    if (!rt->interrupts_disabled)
        recomp_checkpoint(rt);
}

/* SDK variant with __OSGlobalIntMask filtering. Its MTC0 sequence preserves
 * Status.IE while replacing only IM bits; RCP bits use the same global mask. */
void recomp_os_set_int_mask_at(Runtime *rt, MipsContext *ctx, uint32_t global_address) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t global = recomp_load32(rt, global_address);
    uint32_t enabled = rt->interrupts_disabled ? 0u : 1u;
    uint32_t previous = (rt->interrupt_mask & UINT32_C(0xff00)) | enabled | (~global & UINT32_C(0xff00));
    uint32_t rcp = rt->interrupt_mask & UINT32_C(0x003f0000);
    if (rcp)
        rcp |= ~global & UINT32_C(0x003f0000);
    rt->interrupt_mask = (argument(ctx, 0) & global & UINT32_C(0x003fff00)) | enabled;
    result(ctx, (int32_t)(previous | rcp));
    if (enabled)
        recomp_checkpoint(rt);
}

uint32_t recomp_virtual_to_physical(Runtime *rt, uint32_t address) {
    if (address >= UINT32_C(0x80000000) && address < UINT32_C(0xc0000000)) {
        return address & UINT32_C(0x1fffffff);
    }
    uint32_t physical;
    if (rt->resolve_address && rt->resolve_address(rt, address, 1, false, &physical)) {
        return recomp_ram_address(rt, physical, 1);
    }
    bool found = false;
    uint32_t translated = UINT32_MAX;
    for (unsigned i = 0; i < 32; i++) {
        const RecompPageMapping *m = &rt->page_mappings[i];
        if (m->installed && address >= m->virtual_base &&
            (uint64_t)address < (uint64_t)m->virtual_base + 2 * m->page_size) {
            if (found)
                recomp_fail("overlapping native page mappings", address);
            found = true;
            uint32_t offset = address - m->virtual_base;
            unsigned page = offset / m->page_size;
            if (m->physical[page] != UINT32_MAX)
                translated = m->physical[page] + offset % m->page_size;
        }
    }
    /* __osProbeTLB returns -1 for a probe miss or an invalid EntryLo half.
     * Translation does not dereference the result; actual RAM accesses retain
     * their normal bounds/validity checks. */
    return translated;
}

void recomp_os_virtual_to_physical(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    result(ctx, (int32_t)recomp_virtual_to_physical(rt, argument(ctx, 0)));
}

void recomp_os_create_thread(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    /* o32: arguments five and six occupy the caller's outgoing stack area. */
    uint32_t sp = (uint32_t)ctx->gpr[29];
    uint32_t stack = (uint32_t)recomp_load(rt, sp + 16, 4);
    int32_t priority = (int32_t)mips_i32(recomp_load(rt, sp + 20, 4));
    recomp_thread_create(rt, argument(ctx, 0), signed_argument(ctx, 1), argument(ctx, 2), argument(ctx, 3), stack,
                         priority);
}

void recomp_os_start_thread(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    recomp_thread_start(rt, argument(ctx, 0));
}

void recomp_os_stop_thread(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    recomp_thread_stop(rt, argument(ctx, 0));
}

void recomp_os_destroy_thread(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    recomp_thread_destroy(rt, argument(ctx, 0));
}

void recomp_os_yield_thread(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    (void)ctx;
    recomp_thread_yield(rt);
}

void recomp_os_get_thread_pri(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    result(ctx, recomp_thread_priority(rt, argument(ctx, 0)));
}

void recomp_os_get_thread_id(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    result(ctx, recomp_thread_id(rt, argument(ctx, 0)));
}

void recomp_os_set_thread_pri(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    recomp_thread_set_priority(rt, argument(ctx, 0), signed_argument(ctx, 1));
}

void recomp_os_create_mesg_queue(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    recomp_queue_create(rt, argument(ctx, 0), argument(ctx, 1), signed_argument(ctx, 2));
}

void recomp_os_send_mesg(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    result(ctx, recomp_queue_send(rt, argument(ctx, 0), argument(ctx, 1), signed_argument(ctx, 2), false));
}

void recomp_os_jam_mesg(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    result(ctx, recomp_queue_send(rt, argument(ctx, 0), argument(ctx, 1), signed_argument(ctx, 2), true));
}

void recomp_os_recv_mesg(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    result(ctx, recomp_queue_recv(rt, argument(ctx, 0), argument(ctx, 1), signed_argument(ctx, 2)));
}

void recomp_os_set_event_mesg(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    recomp_event_bind(rt, argument(ctx, 0), argument(ctx, 1), argument(ctx, 2));
}

void recomp_os_writeback_dcache_all(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    /* CPU-generated code and native backends share coherent host RAM. */
    (void)rt;
    (void)ctx;
}

void recomp_os_cache_range(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    /* Cache instructions operate on cache tags, without reading the addressed
     * RAM. SDK callers also pass ROM aliases and entire virtual ranges.
     * Native CPU and backend snapshots already provide coherent storage. */
    (void)rt;
    (void)ctx;
}

void recomp_os_dp_device_busy(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    /* DPC_STATUS_DMA_BUSY covers command fetch. Both submission paths take
     * ownership of all command words before the guest can poll again. */
    (void)rt;
    result(ctx, 0);
}

void recomp_os_sp_device_busy(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    /* SP DMA_BUSY, DMA_FULL and IO_FULL all clear before generated RSP
     * execution gives control back to the CPU. A pending SP event is separate. */
    (void)rt;
    result(ctx, 0);
}

typedef struct DpBuffer {
    uint32_t physical, size;
} DpBuffer;

static void submit_dp_on_host(Runtime *rt, void *opaque) {
    const DpBuffer *buffer = opaque;
    bool full_sync = rt->submit_dp_buffer(rt->dp_renderer, buffer->physical, buffer->size);
    /* The renderer drains earlier draws before this list. Publish their
     * task completions before the standalone list's full-sync interrupt. */
    if (rt->poll_tasks)
        rt->poll_tasks(rt);
    if (full_sync && !recomp_event_post(rt, 9))
        recomp_fail("raw RDP completion queue exhausted", buffer->physical);
}

void recomp_os_dp_set_next_buffer(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    /* The SDK adds the low word of its o32 u64 length to the translated
     * start. DPC_START and DPC_END address eight-byte RDP words. */
    uint32_t physical = recomp_ram_address(rt, argument(ctx, 0), 1);
    uint32_t bytes = argument(ctx, 3);
    if (bytes > UINT32_MAX - physical)
        recomp_fail("wrapped raw RDP command span", physical);
    uint32_t start = physical & ~UINT32_C(7);
    uint32_t end = (physical + bytes) & ~UINT32_C(7);
    if (end != start) {
        DpBuffer buffer = {recomp_physical_address(rt, start, end - start), end - start};
        if (!rt->submit_dp_buffer)
            recomp_fail("raw RDP requires a renderer", start);
        recomp_on_host(rt, submit_dp_on_host, &buffer);
    }
    result(ctx, 0);
}

void recomp_os_dp_set_status(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    /* Native task submission owns RDP execution; hardware freeze/flush and
     * performance-counter requests do not leave a pending MMIO operation. */
    (void)rt;
    (void)ctx;
}

void recomp_os_dp_get_status(Runtime *rt, MipsContext *ctx) {
    (void)rt;
    RECOMP_TRACE_OS(rt, ctx);
    result(ctx, 0);
}

void recomp_os_dp_get_counters(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    for (unsigned i = 0; i < 4; i++)
        recomp_store(rt, argument(ctx, 0) + i * 4, 0, 4);
}
