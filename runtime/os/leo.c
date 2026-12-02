#include "platform_internal.h"

// Report that the emulated platform has no attached 64DD drive.
void recomp_leo_drive_exist(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    (void)rt;
    mips_reg_v0(ctx) = 0; /* No 64DD device is attached to the native platform. */
}

// Keep the SDK's idempotent manager check and report an absent drive on initialization.
void recomp_leo_create_manager_at(Runtime *rt, MipsContext *ctx, uint32_t active) {
    RECOMP_TRACE_OS(rt, ctx);

    enum { LEO_ERROR_DEVICE_COMMUNICATION_FAILURE = 0x29 };

    mips_reg_v0(ctx) = mips_s32(recomp_load32(rt, active) ? 0 : LEO_ERROR_DEVICE_COMMUNICATION_FAILURE);
}

// Return the SDK's inactive-manager error before the command writes any output.
void recomp_leo_inactive_manager_at(Runtime *rt, MipsContext *ctx, uint32_t active) {
    RECOMP_TRACE_OS(rt, ctx);
    if (recomp_load32(rt, active))
        recomp_fail("64DD command with an active manager", ctx->pc);
    mips_reg_v0(ctx) = mips_s32(-1);
}

enum {
    LEO_COMMAND_CLEAR_QUEUE = 1,
    LEO_COMMAND_READ = 5,
    LEO_COMMAND_WRITE = 6,
    LEO_COMMAND_RESET_CLEAR = 0x0f,
    LEO_STATUS_CHECK_CONDITION = 2,
    LEO_STATUS_BUSY = 8,
    LEO_ERROR_INVALID_COMMAND = 0x1f,
    LEO_ERROR_COMMAND_TERMINATED = 0x22,
    LEO_ERROR_QUEUE_FULL = 0x23,
    LEO_ERROR_WAITING_NMI = 0x25,
    LEO_CONTROL_POST = 0x80,
};

static void leo_clear_commands(Runtime *rt, MipsContext *ctx, uint32_t command_queue) {
    uint64_t sp = mips_reg_sp(ctx);
    uint32_t frame = (uint32_t)sp - 0x30;
    uint32_t message = frame + 0x2c;
    mips_reg_sp(ctx) = mips_s32(frame);
    int32_t status;
    while ((status = recomp_queue_recv(rt, command_queue, message, RECOMP_MESG_NOBLOCK)) == 0) {
        uint32_t command = recomp_load32(rt, message);
        recomp_store8(rt, command + 5, LEO_ERROR_COMMAND_TERMINATED);
        recomp_store8(rt, command + 4, LEO_STATUS_CHECK_CONDITION);
        if (recomp_load8(rt, command + 2) & LEO_CONTROL_POST) {
            uint32_t reply_queue = recomp_load32(rt, command + 8);
            (void)recomp_queue_send(rt, reply_queue, LEO_ERROR_COMMAND_TERMINATED, RECOMP_MESG_BLOCK, false);
        }
    }
    mips_reg_v0(ctx) = mips_s32(status);
    mips_reg_sp(ctx) = sp;
}

// Cancel pending disk commands and notify the callers that requested completion messages.
void recomp_leo_clear_commands_at(Runtime *rt, MipsContext *ctx, uint32_t command_queue) {
    RECOMP_TRACE_OS(rt, ctx);
    leo_clear_commands(rt, ctx, command_queue);
}

// Submit an SDK disk command under the queue lock, or report why it cannot run.
void recomp_leo_command_at(Runtime *rt, MipsContext *ctx, uint32_t reset_called, uint32_t lock_queue,
                           uint32_t clear_flag, uint32_t command_queue) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t command = (uint32_t)mips_reg_a0(ctx);
    uint64_t sp = mips_reg_sp(ctx);
    mips_reg_sp(ctx) = mips_s32((uint32_t)sp - 0x18);
    if (recomp_load32(rt, reset_called)) {
        bool post = (recomp_load8(rt, command + 2) & LEO_CONTROL_POST) != 0;
        recomp_store8(rt, command + 4, LEO_STATUS_CHECK_CONDITION);
        recomp_store8(rt, command + 5, LEO_ERROR_WAITING_NMI);
        if (post)
            mips_reg_v0(ctx) = mips_s32(
                recomp_queue_send(rt, recomp_load32(rt, command + 8), LEO_ERROR_WAITING_NMI, RECOMP_MESG_BLOCK, false));
        mips_reg_sp(ctx) = sp;
        return;
    }

    (void)recomp_queue_recv(rt, lock_queue, 0, RECOMP_MESG_BLOCK);
    uint32_t opcode = recomp_load8(rt, command);
    recomp_store8(rt, command + 4, LEO_STATUS_BUSY);
    recomp_store8(rt, command + 5, 0);
    if (opcode == LEO_COMMAND_CLEAR_QUEUE) {
        recomp_store8(rt, clear_flag, 0xff);
        leo_clear_commands(rt, ctx, command_queue);
        recomp_store8(rt, clear_flag, 0);
        bool post = (recomp_load8(rt, command + 2) & LEO_CONTROL_POST) != 0;
        recomp_store8(rt, command + 4, 0);
        if (post)
            (void)recomp_queue_send(rt, recomp_load32(rt, command + 8), 0, RECOMP_MESG_BLOCK, false);
    } else if (!opcode || opcode >= LEO_COMMAND_RESET_CLEAR) {
        recomp_store8(rt, command + 5, LEO_ERROR_INVALID_COMMAND);
        recomp_store8(rt, command + 4, LEO_STATUS_CHECK_CONDITION);
    } else {
        if (opcode == LEO_COMMAND_READ || opcode == LEO_COMMAND_WRITE)
            recomp_store32(rt, command + 0x18, 0);
        if (recomp_queue_send(rt, command_queue, command, RECOMP_MESG_NOBLOCK, false) != 0) {
            recomp_store8(rt, command + 5, LEO_ERROR_QUEUE_FULL);
            recomp_store8(rt, command + 4, LEO_STATUS_CHECK_CONDITION);
        }
    }
    mips_reg_v0(ctx) = mips_s32(recomp_queue_send(rt, lock_queue, 0, RECOMP_MESG_BLOCK, false));
    mips_reg_sp(ctx) = sp;
}

// Issue the SDK disk ASIC reset through the checked PI word-write service.
void recomp_leo_drive_reset_at(Runtime *rt, MipsContext *ctx, uint32_t pi_handle, RecompFunction write_io) {
    RECOMP_TRACE_OS(rt, ctx);
    uint64_t sp = mips_reg_sp(ctx);
    mips_reg_sp(ctx) = mips_s32((uint32_t)sp - 0x18);
    mips_reg_a0(ctx) = mips_s32(recomp_load32(rt, pi_handle));
    mips_reg_a1(ctx) = mips_s32(UINT32_C(0x05000520));
    mips_reg_a2(ctx) = mips_s32(UINT32_C(0xaaaa0000));
    write_io(rt, ctx);
    mips_reg_sp(ctx) = sp;
}

// Run the drive reset and report the SDK wrapper's success result.
void recomp_leo_set_reset(Runtime *rt, MipsContext *ctx, RecompFunction drive_reset) {
    RECOMP_TRACE_OS(rt, ctx);
    uint64_t sp = mips_reg_sp(ctx);
    mips_reg_sp(ctx) = mips_s32((uint32_t)sp - 0x18);
    drive_reset(rt, ctx);
    mips_reg_v0(ctx) = 0;
    mips_reg_sp(ctx) = sp;
}

// Latch a disk reset and deliver the reset event and command when queues have been created.
void recomp_leo_reset_at(Runtime *rt, MipsContext *ctx, uint32_t queues_created, uint32_t reset_called,
                         uint32_t clear_flag, uint32_t command_queue, uint32_t event_queue, uint32_t reset_command) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t created = recomp_load32(rt, queues_created);
    recomp_store32(rt, reset_called, 1);
    if (!created)
        return;

    uint64_t sp = mips_reg_sp(ctx);
    mips_reg_sp(ctx) = mips_s32((uint32_t)sp - 0x18);
    recomp_store8(rt, clear_flag, 0xff);
    leo_clear_commands(rt, ctx, command_queue);
    recomp_store8(rt, clear_flag, 0);
    (void)recomp_queue_recv(rt, event_queue, 0, RECOMP_MESG_NOBLOCK);
    (void)recomp_queue_send(rt, event_queue, 0x000a0000, RECOMP_MESG_BLOCK, false);
    mips_reg_v0(ctx) = mips_s32(recomp_queue_send(rt, command_queue, reset_command, RECOMP_MESG_BLOCK, false));
    mips_reg_sp(ctx) = sp;
}

// Submit a reset-clear command and return its status after the caller receives a reply.
void recomp_leo_reset_clear_at(Runtime *rt, MipsContext *ctx, uint32_t command_queue, uint32_t reply_queue) {
    RECOMP_TRACE_OS(rt, ctx);
    uint64_t sp = mips_reg_sp(ctx);
    uint32_t frame = (uint32_t)sp - 0x28;
    uint32_t command = frame + 0x1c;
    mips_reg_sp(ctx) = mips_s32(frame);
    recomp_store8(rt, command, LEO_COMMAND_RESET_CLEAR);
    recomp_store8(rt, command + 2, LEO_CONTROL_POST);
    recomp_store8(rt, command + 4, 0);
    recomp_store32(rt, command + 8, reply_queue);

    uint32_t result = LEO_ERROR_QUEUE_FULL;
    if (recomp_queue_send(rt, command_queue, command, RECOMP_MESG_NOBLOCK, false) == 0) {
        (void)recomp_queue_recv(rt, reply_queue, 0, RECOMP_MESG_BLOCK);
        if (recomp_load8(rt, command + 4))
            result = recomp_load8(rt, command + 5);
        else
            result = 0;
    }
    mips_reg_v0(ctx) = mips_s32(result);
    mips_reg_sp(ctx) = sp;
}

static void init_disk_handle(Runtime *rt, MipsContext *ctx, uint32_t handle, uint32_t table_head, uint32_t disk_handle,
                             bool set_domain_and_speed) {
    recomp_store8(rt, handle + 4, 2); /* 64DD disk, PI domain 2 */
    recomp_store8(rt, handle + 5, 3); /* latency */
    recomp_store8(rt, handle + 6, 6); /* page size */
    recomp_store8(rt, handle + 7, 2); /* release */
    recomp_store8(rt, handle + 8, 6); /* pulse */
    if (set_domain_and_speed) {
        recomp_store8(rt, handle + 9, 1);
        recomp_store32(rt, handle + 16, 0);
    }
    recomp_store32(rt, handle + 12, UINT32_C(0xa5000000));
    recomp_fill_ram(rt, handle + 20, 0, 0x60);

    recomp_os_disable_int(rt, ctx);
    uint32_t enabled = (uint32_t)mips_reg_v0(ctx);
    link_pi_handle(rt, handle, table_head);
    recomp_store32(rt, disk_handle, handle);
    mips_reg_a0(ctx) = enabled;
    recomp_os_restore_int(rt, ctx);
    mips_reg_v0(ctx) = mips_s32(handle);
}

void recomp_os_leo_disk_init(Runtime *rt, MipsContext *ctx, uint32_t handle, uint32_t table_head,
                             uint32_t disk_handle) {
    RECOMP_TRACE_OS(rt, ctx);
    init_disk_handle(rt, ctx, handle, table_head, disk_handle, true);
}

void recomp_os_leo_disk_init_legacy(Runtime *rt, MipsContext *ctx, uint32_t handle, uint32_t table_head,
                                    uint32_t disk_handle) {
    RECOMP_TRACE_OS(rt, ctx);
    init_disk_handle(rt, ctx, handle, table_head, disk_handle, false);
}

// The GCC body links the type field and subtracts four to recover the handle.
void recomp_os_leo_disk_init_from_type(Runtime *rt, MipsContext *ctx, uint32_t type_field, uint32_t table_head,
                                       uint32_t disk_handle) {
    recomp_os_leo_disk_init(rt, ctx, type_field - 4, table_head, disk_handle);
}

// Deliver the 64DD completion and make a PI waiter runnable for the next dispatch.
void recomp_os_leo_resume(Runtime *rt, MipsContext *ctx, uint32_t event_slot) {
    RECOMP_TRACE_OS(rt, ctx);
    (void)ctx;
    recomp_resume_pi_event(rt, event_slot);
}

// Deliver the 64DD completion using the PI slot of the linked event table.
void recomp_os_leo_resume_table(Runtime *rt, MipsContext *ctx, uint32_t event_table) {
    recomp_os_leo_resume(rt, ctx, event_table + 8 * 8);
}

// Resume a PI waiter after a 64DD error and restore the guest interrupt mask bits.
void recomp_os_leo_abnormal_resume(Runtime *rt, MipsContext *ctx, uint32_t disk_global, uint32_t mask,
                                   uint32_t event_slot) {
    RECOMP_TRACE_OS(rt, ctx);
    (void)ctx;
    /* The original writes bmCtlShadow twice to the unattached 64DD, then
     * resumes one PI waiter and restores the mask before interrupt dispatch. */
    uint32_t handle = (uint32_t)recomp_load(rt, disk_global, 4);
    (void)recomp_load(rt, handle + 0x24, 4);
    recomp_resume_pi_event(rt, event_slot);
    recomp_store(rt, mask, recomp_load(rt, mask, 4) | UINT32_C(0x00100401), 4);
}

// Locate the PI slot in the guest event table and resume the 64DD error handler's waiter.
void recomp_os_leo_abnormal_resume_table(Runtime *rt, MipsContext *ctx, uint32_t disk_global, uint32_t mask,
                                         uint32_t event_table) {
    recomp_os_leo_abnormal_resume(rt, ctx, disk_global, mask, event_table + 8 * 8);
}
