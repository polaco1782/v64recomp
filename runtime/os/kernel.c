#include "runtime.h"
#include "runtime_debug.h"

// Skip an SDK call with no native side effects. Its checked binding supplies any return value.
void recomp_os_skip(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    (void)rt;
    (void)ctx;
}

enum {
    CPU_STATUS_IE = 0x00000001,
    CPU_STATUS_IM = 0x0000ff00,
    CPU_STATUS_FR = 0x04000000,
    CPU_STATUS_CU0 = 0x10000000,
    CPU_STATUS_CU1 = 0x20000000,
};

static void interrupt_checkpoint(Runtime *rt) {
    if (recomp_checkpoint_due(rt, (rt->software_interrupts & rt->interrupt_mask) != 0))
        rt->checkpoint(rt);
}

uint32_t recomp_cpu_read_status(const Runtime *rt, const MipsContext *ctx) {
    uint32_t status = CPU_STATUS_CU1 | (rt->interrupt_mask & CPU_STATUS_IM);
    if (ctx->cpu_cu0)
        status |= CPU_STATUS_CU0;
    if (ctx->fpu_fr1)
        status |= CPU_STATUS_FR;
    if (!rt->interrupts_disabled)
        status |= CPU_STATUS_IE;
    return status;
}

void recomp_os_get_sr(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_v0(ctx) = mips_s32(recomp_cpu_read_status(rt, ctx));
}

// Return the current guest floating-point control and status flags.
void recomp_os_get_fpc_csr(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    (void)rt;
    mips_reg_v0(ctx) = mips_s32(ctx->fcr31);
}

// Return the previous guest FCR31 and apply the requested new control flags.
void recomp_os_set_fpc_csr(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    (void)rt;
    mips_reg_v0(ctx) = mips_s32(ctx->fcr31);
    mips_fp_set_control(ctx, (uint32_t)mips_reg_a0(ctx));
}

// Apply a kernel-mode Status write to the scheduler's CPU interrupt bits.
void recomp_os_set_sr(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    const uint32_t supported = CPU_STATUS_CU0 | CPU_STATUS_CU1 | CPU_STATUS_FR | CPU_STATUS_IM | CPU_STATUS_IE;
    uint32_t status = (uint32_t)mips_reg_a0(ctx);
    bool fr1 = (status & CPU_STATUS_FR) != 0;
    if ((status & ~supported) || !(status & CPU_STATUS_CU1) || fr1 != ctx->fpu_fr1)
        recomp_fail("CPU Status write requires unsupported privileged state", status);
    ctx->cpu_cu0 = (status & CPU_STATUS_CU0) != 0;
    bool was_disabled = rt->interrupts_disabled;
    uint32_t old_mask = rt->interrupt_mask;
    const uint32_t cpu_bits = CPU_STATUS_IM | CPU_STATUS_IE;
    rt->interrupt_mask = (old_mask & ~cpu_bits) | (status & cpu_bits);
    rt->interrupts_disabled = !(status & CPU_STATUS_IE);
    if (!rt->interrupts_disabled && (was_disabled || (status & CPU_STATUS_IM & ~old_mask)))
        interrupt_checkpoint(rt);
}

// Read the timer and software interrupt requests pending in the native runtime.
void recomp_os_get_cause(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t cause = rt->software_interrupts;
    if (recomp_cpu_compare_pending(rt))
        cause |= RECOMP_CAUSE_COUNTER;
    mips_reg_v0(ctx) = mips_s32(cause);
}

// Replace the two writable software interrupt bits in Cause.
void recomp_os_set_cause(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    rt->software_interrupts = (uint32_t)mips_reg_a0(ctx) & (RECOMP_CAUSE_SW1 | RECOMP_CAUSE_SW2);
    if (rt->software_interrupts & rt->interrupt_mask)
        recomp_yield_checkpoint(rt);
}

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
        interrupt_checkpoint(rt);
}

// Store the handler and stack for an SDK hardware interrupt while interrupts are disabled.
void recomp_os_set_hw_intr_routine_at(Runtime *rt, MipsContext *ctx, uint32_t table) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t slot = table + (uint32_t)mips_reg_a0(ctx) * 8;
    uint32_t handler = mips_reg_a1(ctx), stack = mips_reg_a2(ctx);
    recomp_os_disable_int(rt, ctx);
    recomp_store32(rt, slot, handler);
    recomp_store32(rt, slot + 4, stack);
    mips_reg_a0(ctx) = mips_reg_v0(ctx);
    recomp_os_restore_int(rt, ctx);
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
        interrupt_checkpoint(rt);
}

static void update_global_int_mask(Runtime *rt, MipsContext *ctx, uint32_t address, uint32_t keep, uint32_t set) {
    recomp_os_disable_int(rt, ctx);
    uint64_t enabled = mips_reg_v0(ctx);
    recomp_store32(rt, address, (recomp_load32(rt, address) & keep) | set);
    mips_reg_a0(ctx) = enabled;
    recomp_os_restore_int(rt, ctx);
}

// Enable the requested bits in the SDK's global interrupt mask.
void recomp_os_set_global_int_mask(Runtime *rt, MipsContext *ctx, uint32_t global_address) {
    RECOMP_TRACE_OS(rt, ctx);
    update_global_int_mask(rt, ctx, global_address, UINT32_MAX, (uint32_t)mips_reg_a0(ctx));
}

// Clear requested global mask bits while preserving CPU IE and the RCP interrupt line.
void recomp_os_reset_global_int_mask(Runtime *rt, MipsContext *ctx, uint32_t global_address) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t keep = ~(uint32_t)mips_reg_a0(ctx) | UINT32_C(0x401);
    update_global_int_mask(rt, ctx, global_address, keep, 0);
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

// Read the head of the SDK active list mirrored in guest memory by the scheduler.
void recomp_os_get_active_queue_at(Runtime *rt, MipsContext *ctx, uint32_t head) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_v0(ctx) = mips_s32(recomp_load32(rt, head));
}

// Link a thread after existing entries of equal priority, including when a fault handler resumes it.
void recomp_os_enqueue_thread(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t queue = mips_reg_a0(ctx), thread = mips_reg_a1(ctx);
    int64_t priority = mips_i32(recomp_load32(rt, thread + 4));
    uint64_t link = mips_reg_a0(ctx);
    uint32_t next = recomp_load32(rt, queue);
    int64_t next_priority = mips_i32(recomp_load32(rt, next + 4));
    while (next_priority >= priority) {
        link = mips_s32(next);
        next = recomp_load32(rt, next);
        next_priority = mips_i32(recomp_load32(rt, next + 4));
    }
    recomp_store32(rt, thread, next);
    recomp_store32(rt, (uint32_t)link, thread);
    recomp_store32(rt, thread + 8, queue);
    mips_reg_at(ctx) = 1;
    mips_reg_t6(ctx) = (uint64_t)next_priority;
    mips_reg_t7(ctx) = (uint64_t)priority;
    mips_reg_t8(ctx) = mips_s32(next);
    mips_reg_t9(ctx) = link;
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

// Return the device access token, waiting for queue space when the SDK calls for a blocking send.
void recomp_os_release_access_blocking(Runtime *rt, MipsContext *ctx, uint32_t queue) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_v0(ctx) = mips_s32(recomp_queue_send(rt, queue, 0, RECOMP_MESG_BLOCK, false));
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
    uint32_t event = (uint32_t)mips_reg_a0(ctx);
    /* Development SDKs register RDB events 15 through 22 during startup. */
    if (event >= RECOMP_OS_EVENTS && event <= 22)
        return;
    recomp_event_bind(rt, event, mips_reg_a1(ctx), mips_reg_a2(ctx));
}

enum {
    SCHED_INTERRUPT_QUEUE = 0x40,
    SCHED_COMMAND_QUEUE = 0x78,
    SCHED_THREAD = 0xb0,
    SCHED_CLIENTS = 0x260,
};

static void create_scheduler(Runtime *rt, MipsContext *ctx, uint32_t modes, uint32_t worker, uint32_t start_return,
                             RecompFunction vi_manager, RecompFunction start_thread, uint32_t frame_size) {
    uint32_t object = mips_reg_a0(ctx), thread_stack = mips_reg_a1(ctx);
    int32_t priority = mips_i32(mips_reg_a2(ctx));
    uint8_t mode = mips_reg_a3(ctx);
    uint64_t sp = mips_reg_sp(ctx), ra = mips_reg_ra(ctx);
    uint32_t interrupts = object + SCHED_INTERRUPT_QUEUE, thread = object + SCHED_THREAD;
    mips_reg_sp(ctx) = mips_s32((uint32_t)sp - frame_size);

    recomp_store16(rt, object, 1);
    recomp_fill_ram(rt, object + SCHED_CLIENTS, 0, 0x20);
    recomp_store16(rt, object + 0x20, 4);
    uint32_t retraces = recomp_load8(rt, (uint32_t)sp + 0x13);
    recomp_queue_create(rt, interrupts, object + 0x58, 8);
    recomp_queue_create(rt, object + SCHED_COMMAND_QUEUE, object + 0x90, 8);

    mips_reg_a0(ctx) = 254;
    vi_manager(rt, ctx);
    mips_reg_a0(ctx) = mips_s32(modes + 80 * mode);
    recomp_os_vi_set_mode(rt, ctx);
    mips_reg_a0(ctx) = 1;
    recomp_os_vi_black(rt, ctx);
    recomp_event_bind(rt, 4, interrupts, 0x29b);
    recomp_event_bind(rt, 9, interrupts, 0x29c);
    recomp_event_bind(rt, 14, interrupts, 0x29d);
    mips_reg_a0(ctx) = mips_s32(interrupts);
    mips_reg_a1(ctx) = 0x29a;
    mips_reg_a2(ctx) = retraces;
    recomp_os_vi_set_event(rt, ctx);

    recomp_thread_create(rt, thread, 4, worker, object, thread_stack, priority);
    mips_reg_a0(ctx) = mips_s32(thread);
    mips_reg_a1(ctx) = 4;
    mips_reg_a2(ctx) = mips_s32(worker);
    mips_reg_a3(ctx) = mips_s32(object);
    mips_reg_ra(ctx) = mips_s32(start_return);
    start_thread(rt, ctx);
    mips_reg_ra(ctx) = ra;
    mips_reg_sp(ctx) = sp;
}

// Initialize the SDK scheduler and start its worker using native queues and events.
void recomp_os_create_scheduler(Runtime *rt, MipsContext *ctx, uint32_t modes, uint32_t worker, uint32_t start_return,
                                RecompFunction vi_manager, RecompFunction start_thread) {
    RECOMP_TRACE_OS(rt, ctx);
    create_scheduler(rt, ctx, modes, worker, start_return, vi_manager, start_thread, 0x38);
}

// Initialize the SDK scheduler with the smaller guest frame used by this variant.
void recomp_os_create_scheduler_small_frame(Runtime *rt, MipsContext *ctx, uint32_t modes, uint32_t worker,
                                            uint32_t start_return, RecompFunction vi_manager,
                                            RecompFunction start_thread) {
    RECOMP_TRACE_OS(rt, ctx);
    create_scheduler(rt, ctx, modes, worker, start_return, vi_manager, start_thread, 0x28);
}

// Return the embedded command queue used to submit graphics and audio tasks.
void recomp_os_sc_get_cmd_queue(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    (void)rt;
    mips_reg_v0(ctx) = mips_s32((uint32_t)mips_reg_a0(ctx) + SCHED_COMMAND_QUEUE);
}

// Register a scheduler client while its event interrupts are masked.
void recomp_os_sc_add_client(Runtime *rt, MipsContext *ctx, RecompFunction set_mask) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t head = (uint32_t)mips_reg_a0(ctx) + SCHED_CLIENTS;
    uint32_t client = mips_reg_a1(ctx), queue = mips_reg_a2(ctx);
    mips_reg_a0(ctx) = 1;
    set_mask(rt, ctx);
    uint64_t previous_mask = mips_reg_v0(ctx);
    recomp_store32(rt, client + 4, queue);
    recomp_store32(rt, client, recomp_load32(rt, head));
    recomp_store32(rt, head, client);
    mips_reg_a0(ctx) = previous_mask;
    set_mask(rt, ctx);
}

// Unlink a scheduler client while its event interrupts are masked.
void recomp_os_sc_remove_client(Runtime *rt, MipsContext *ctx, RecompFunction set_mask) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t link = (uint32_t)mips_reg_a0(ctx) + SCHED_CLIENTS;
    uint32_t client = mips_reg_a1(ctx), next = recomp_load32(rt, link);
    mips_reg_a0(ctx) = 1;
    set_mask(rt, ctx);
    uint64_t previous_mask = mips_reg_v0(ctx);
    while (next) {
        if (next == client) {
            recomp_store32(rt, link, recomp_load32(rt, client));
            break;
        }
        link = next;
        next = recomp_load32(rt, link);
    }
    mips_reg_a0(ctx) = previous_mask;
    set_mask(rt, ctx);
}
