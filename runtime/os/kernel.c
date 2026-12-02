#include "runtime.h"
#include "runtime_debug.h"

// Disable guest interrupts and return the previous enable bit.
void recomp_os_disable_int(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_v0(ctx) = mips_s32(rt->interrupts_disabled ? 0 : 1);
    rt->interrupts_disabled = true;
}

// Restore the saved interrupt enable bit and check for pending work if interrupts are enabled.
void recomp_os_restore_int(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    rt->interrupts_disabled = !(mips_reg_a0(ctx) & 1);
    if (!rt->interrupts_disabled)
        recomp_checkpoint(rt);
}

// Return the previous mask and apply the globally allowed CPU and RCP interrupt bits, preserving Status.IE.
void recomp_os_set_int_mask_at(Runtime *rt, MipsContext *ctx, uint32_t global_address) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t global = recomp_load32(rt, global_address);
    uint32_t enabled = rt->interrupts_disabled ? 0u : 1u;
    uint32_t previous = (rt->interrupt_mask & UINT32_C(0xff00)) | enabled | (~global & UINT32_C(0xff00));
    uint32_t rcp = rt->interrupt_mask & UINT32_C(0x003f0000);
    if (rcp)
        rcp |= ~global & UINT32_C(0x003f0000);
    rt->interrupt_mask = (mips_reg_a0(ctx) & global & UINT32_C(0x003fff00)) | enabled;
    mips_reg_v0(ctx) = mips_s32((previous | rcp));
    if (enabled)
        recomp_checkpoint(rt);
}

// Initialize a stopped guest thread with its entry point, argument, stack and priority.
void recomp_os_create_thread(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    /* o32: arguments five and six occupy the caller's outgoing stack area. */
    uint32_t sp = (uint32_t)mips_reg_sp(ctx);
    uint32_t stack = (uint32_t)recomp_load(rt, sp + 16, 4);
    int32_t priority = (int32_t)mips_i32(recomp_load(rt, sp + 20, 4));
    recomp_thread_create(rt, mips_reg_a0(ctx), (int32_t)mips_i32(mips_reg_a1(ctx)), mips_reg_a2(ctx), mips_reg_a3(ctx),
                         stack, priority);
}

// Start or resume a guest thread and let the scheduler reconsider which thread should run.
void recomp_os_start_thread(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    recomp_thread_start(rt, mips_reg_a0(ctx));
}

// Suspend a guest thread until it is started again.
void recomp_os_stop_thread(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t object = mips_reg_a0(ctx);
    uint16_t state = object ? recomp_load16(rt, object + 0x10) : RECOMP_OS_RUNNING;
    if (state == RECOMP_OS_RUNNING)
        recomp_thread_stop(rt, 0);
    else if (state == RECOMP_OS_RUNNABLE || state == RECOMP_OS_WAITING)
        recomp_thread_stop(rt, object);
}

// Retire a guest thread so the scheduler cannot resume it.
void recomp_os_destroy_thread(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    recomp_thread_destroy(rt, mips_reg_a0(ctx));
}

// Put the running thread back on the ready queue and let the scheduler choose the next thread.
void recomp_os_yield_thread(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    (void)ctx;
    recomp_thread_yield(rt);
}

// Return the scheduling priority of the selected thread, or of the caller for a null thread pointer.
void recomp_os_get_thread_pri(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_v0(ctx) = mips_s32(recomp_thread_priority(rt, mips_reg_a0(ctx)));
}

// Return the selected thread's ID, using the caller for a null thread pointer.
void recomp_os_get_thread_id(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_v0(ctx) = mips_s32(recomp_thread_id(rt, mips_reg_a0(ctx)));
}

// Change a guest thread's priority and reschedule if another ready thread now takes precedence.
void recomp_os_set_thread_pri(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    recomp_thread_set_priority(rt, mips_reg_a0(ctx), (int32_t)mips_i32(mips_reg_a1(ctx)));
}

// Initialize an empty message queue backed by the caller's guest buffer.
void recomp_os_create_mesg_queue(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    recomp_queue_create(rt, mips_reg_a0(ctx), mips_reg_a1(ctx), (int32_t)mips_i32(mips_reg_a2(ctx)));
}

// Append a message to the queue, waiting for space only in blocking mode.
void recomp_os_send_mesg(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_v0(ctx) =
        mips_s32(recomp_queue_send(rt, mips_reg_a0(ctx), mips_reg_a1(ctx), (int32_t)mips_i32(mips_reg_a2(ctx)), false));
}

// Return the device access token to its queue with a nonblocking send.
void recomp_os_release_access(Runtime *rt, MipsContext *ctx, uint32_t queue) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_v0(ctx) = mips_s32(recomp_queue_send(rt, queue, 0, RECOMP_MESG_NOBLOCK, false));
}

static int32_t create_access_queue(Runtime *rt, uint32_t initialized, uint32_t queue, uint32_t messages) {
    recomp_store32(rt, initialized, 1);
    recomp_queue_create(rt, queue, messages, 1);
    return recomp_queue_send(rt, queue, 0, RECOMP_MESG_NOBLOCK, false);
}

// Initialize a single-slot device access queue and seed it with one token.
void recomp_os_create_access_queue(Runtime *rt, MipsContext *ctx, uint32_t initialized, uint32_t queue,
                                   uint32_t messages) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_v0(ctx) = mips_s32(create_access_queue(rt, initialized, queue, messages));
}

// Call the SDK queue initializer if needed, then wait for the device access token.
void recomp_os_get_access(Runtime *rt, MipsContext *ctx, uint32_t initialized, uint32_t queue, RecompFunction create) {
    RECOMP_TRACE_OS(rt, ctx);
    if (!recomp_load32(rt, initialized))
        create(rt, ctx);
    mips_reg_v0(ctx) = mips_s32(recomp_queue_recv(rt, queue, (uint32_t)mips_reg_sp(ctx) - 4, RECOMP_MESG_BLOCK));
}

// Initialize the device access queue in place if needed, then wait for its token.
void recomp_os_get_access_inline(Runtime *rt, MipsContext *ctx, uint32_t initialized, uint32_t queue,
                                 uint32_t messages) {
    RECOMP_TRACE_OS(rt, ctx);
    if (!recomp_load32(rt, initialized))
        create_access_queue(rt, initialized, queue, messages);
    mips_reg_v0(ctx) = mips_s32(recomp_queue_recv(rt, queue, (uint32_t)mips_reg_sp(ctx) - 16, RECOMP_MESG_BLOCK));
}

// Insert a message at the front of the queue, waiting for space only in blocking mode.
void recomp_os_jam_mesg(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_v0(ctx) =
        mips_s32(recomp_queue_send(rt, mips_reg_a0(ctx), mips_reg_a1(ctx), (int32_t)mips_i32(mips_reg_a2(ctx)), true));
}

// Remove the front message from the queue, waiting for one only in blocking mode.
void recomp_os_recv_mesg(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_v0(ctx) =
        mips_s32(recomp_queue_recv(rt, mips_reg_a0(ctx), mips_reg_a1(ctx), (int32_t)mips_i32(mips_reg_a2(ctx))));
}

// Register the queue and message to use when the specified OS event occurs.
void recomp_os_set_event_mesg(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    recomp_event_bind(rt, mips_reg_a0(ctx), mips_reg_a1(ctx), mips_reg_a2(ctx));
}
