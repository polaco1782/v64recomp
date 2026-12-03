#include "pak_internal.h"
#include "host.h"

#include <stdio.h>

#include <stdlib.h>
#include <string.h>

enum {
    PFS_MOTOR_INITIALIZED = 8,
    RUMBLE_DETECT_ADDRESS = 0x8000,
    RUMBLE_MOTOR_ADDRESS = 0xc000,
    MOTOR_NO_RESPONSE = 8,
};

typedef struct MotorRequest {
    RumblePak *pak;
    bool enabled, succeeded;
} MotorRequest;

static void output_motor(Runtime *rt, void *userdata) {
    (void)rt;
    MotorRequest *request = userdata;
    RecompRumbleOutput *output = &request->pak->output;
    request->succeeded = output->set(output->userdata, output->device, request->enabled);
}

static void motor_stopped(RumblePak *pak) {
    uint64_t elapsed = recomp_monotonic_ns() - pak->started_ns;
    fprintf(stderr, "rumble! motor was on for %.1f ms\n", (double)elapsed / 1000000.0);
    pak->enabled = false;
}

static bool set_motor(Runtime *rt, RumblePak *pak, bool enabled) {
    if (pak->enabled == enabled)
        return true;
    if (pak->output.set) {
        MotorRequest request = {.pak = pak, .enabled = enabled};
        recomp_on_host(rt, output_motor, &request);
        if (!request.succeeded)
            return false;
    }
    if (enabled) {
        pak->started_ns = recomp_monotonic_ns();
        pak->enabled = true;
        fprintf(stderr, "rumble! motor on until stopped\n");
    } else
        motor_stopped(pak);
    return true;
}

static void disconnect_motor(Runtime *rt, RumblePak *pak) {
    if (!set_motor(rt, pak, false))
        motor_stopped(pak); /* The old device may already be gone. */
    pak->initialized = false;
    pak->detect_bank = 0;
}

static void update_rumble(Runtime *rt, unsigned port, const RecompRumbleOutput *output, bool toggle) {
    if (!rt->io || port >= 4)
        return;
    RumblePak *pak = &rt->io->rumble[port];
    RecompRumbleOutput next = output && output->set && output->device ? *output : (RecompRumbleOutput){0};
    bool attached = pak->manual ? pak->attached : next.device && !rt->io->paks[port];
    if (toggle) {
        attached = !attached;
        pak->manual = true;
        fprintf(stderr, "Rumble Pak %s on port %u\n", attached ? "plugged in" : "unplugged", port + 1);
    } else if (!output) {
        attached = false;
        pak->manual = false;
    }
    if (!attached)
        next = (RecompRumbleOutput){0};
    if (pak->attached == attached && pak->output.device == next.device && pak->output.userdata == next.userdata &&
        pak->output.set == next.set)
        return;
    disconnect_motor(rt, pak);
    pak->attached = attached;
    pak->output = next;
}

void recomp_input_set_rumble(Runtime *rt, unsigned port, const RecompRumbleOutput *output) {
    update_rumble(rt, port, output, false);
}

void recomp_input_toggle_rumble(Runtime *rt, unsigned port, const RecompRumbleOutput *output) {
    update_rumble(rt, port, output, true);
}

bool recomp_rumble_block(Runtime *rt, RumblePak *pak, unsigned address, const uint8_t *write, uint8_t *read) {
    if (address == RUMBLE_DETECT_ADDRESS) {
        if (write)
            pak->detect_bank = write[0];
        else
            memset(read, pak->detect_bank == 0x80 ? 0x80 : 0, PAK_BLOCK_SIZE);
        return true;
    }
    if (address == RUMBLE_MOTOR_ADDRESS && write)
        return set_motor(rt, pak, write[0] != 0);
    return false;
}

static uint8_t pak_data_crc(const uint8_t data[PAK_BLOCK_SIZE]) {
    uint8_t crc = 0;
    for (unsigned i = 0; i < PAK_BLOCK_SIZE; i++)
        crc = joybus_crc_byte(crc, data[i]);
    return joybus_crc_byte(crc, 0);
}

// Compute the five-bit Controller Pak address CRC for the supplied block number.
void recomp_os_cont_address_crc(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    (void)rt;
    mips_reg_v0(ctx) = mips_s32(pak_address_crc(mips_reg_a0(ctx) << 5));
}

// Compute the eight-bit data CRC of a 32-byte Controller Pak block in guest memory.
void recomp_os_cont_data_crc(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t address = mips_reg_a0(ctx);
    uint8_t data[PAK_BLOCK_SIZE];
    for (unsigned i = 0; i < sizeof(data); i++)
        data[i] = recomp_load8(rt, address + i);
    mips_reg_v0(ctx) = mips_s32(pak_data_crc(data));
}

bool recomp_joybus_controller(Runtime *rt, RecompIO *s, unsigned port, unsigned tx, unsigned rx, const uint8_t *in,
                              uint8_t *out) {
    const RecompPad *pad = &s->pending[port];
    ControllerPak *pak = s->paks[port];
    if (!pad->connected)
        return false;
    if (tx == 1 && rx == 3 && (in[0] == 0 || in[0] == 0xff)) {
        out[0] = 5;
        out[1] = 0;
        out[2] = accessory_present(s, port) ? 1 : 2;
        return true;
    }
    if (tx == 1 && rx == 4 && in[0] == 1) {
        pak_set_u16(out, pad->buttons);
        out[2] = (uint8_t)pad->stick_x;
        out[3] = (uint8_t)pad->stick_y;
        return true;
    }
    bool write = in[0] == 3;
    if (!(write ? tx == 35 && rx == 1 : in[0] == 2 && tx == 3 && rx == 33))
        return false;
    unsigned encoded = pak_u16(in + 1), address = encoded & ~31u;
    bool valid = pak_address_crc(address) == (encoded & 31);
    if (s->rumble[port].attached) {
        if (!write)
            memset(out, 0, PAK_BLOCK_SIZE);
        bool ok =
            valid && recomp_rumble_block(rt, &s->rumble[port], address, write ? in + 3 : NULL, write ? NULL : out);
        if (write)
            out[0] = pak_data_crc(in + 3) ^ (ok ? 0 : 0xff);
        else
            out[PAK_BLOCK_SIZE] = pak_data_crc(out) ^ (ok ? 0 : 0xff);
        return true;
    }
    valid = valid && pak;
    if (!write) {
        memset(out, 0, PAK_BLOCK_SIZE);
        if (valid && address < PAK_SIZE && pak_memory_selected(pak)) {
            memcpy(out, pak->bytes + address, PAK_BLOCK_SIZE);
            s->stats.pak_reads++;
        }
        out[PAK_BLOCK_SIZE] = pak_data_crc(out) ^ (valid ? 0 : 0xff);
        return true;
    }
    if (valid && address == PAK_SIZE) {
        /* A single-bank Controller Pak accepts bank zero. */
        if (!in[3])
            pak->bank = 0;
    } else if (valid && address < PAK_SIZE && pak_memory_selected(pak))
        valid = recomp_pak_save_blocks(s, pak, address, in + 3, 1);
    out[0] = pak_data_crc(in + 3) ^ (valid ? 0 : 0xff);
    return true;
}

bool recomp_input_set(Runtime *rt, unsigned port, const RecompPad *pad) {
    if (port >= 4 || !pad)
        return false;
#ifdef RECOMP_DEBUG
    static int trace_input = -1;
    if (trace_input < 0)
        trace_input = getenv("RECOMP_DEBUG_INPUT") != NULL;
    const RecompPad *old = &io(rt)->live[port];
    if (trace_input && (old->connected != pad->connected || old->buttons != pad->buttons ||
                        old->stick_x != pad->stick_x || old->stick_y != pad->stick_y)) {
        RECOMP_LOG("input", "port=%u connected=%s buttons=0x%04x stick=(%d,%d)", port, pad->connected ? "yes" : "no",
                   pad->buttons, pad->stick_x, pad->stick_y);
    }
#endif
    RecompIO *s = io(rt);
    if (!pad->connected && s->live[port].connected)
        disconnect_motor(rt, &s->rumble[port]);
    s->live[port] = *pad;
    return true;
}

static uint8_t controller_channel_count(const MipsContext *ctx) {
    uint8_t channels = (uint8_t)mips_reg_a0(ctx);
    return channels > 4 ? 4 : channels;
}

// Set the number of controller channels to poll, capped at four.
void recomp_os_cont_set_ch(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    io(rt)->max_channels = controller_channel_count(ctx);
    mips_reg_v0(ctx) = 0;
}

static void set_controller_channels(Runtime *rt, MipsContext *ctx, uint32_t max_channels, uint32_t last_command,
                                    RecompFunction acquire, RecompFunction release, uint32_t frame_size) {
    uint8_t channels = controller_channel_count(ctx);
    uint64_t sp = mips_reg_sp(ctx);
    mips_reg_sp(ctx) = mips_s32((uint32_t)sp - frame_size);
    acquire(rt, ctx);
    io(rt)->max_channels = channels;
    recomp_store8(rt, max_channels, channels);
    recomp_store8(rt, last_command, 0xfe);
    release(rt, ctx);
    mips_reg_sp(ctx) = sp;
    mips_reg_v0(ctx) = 0;
}

// Hold SI access while updating the poll count and invalidating the SDK's last command.
void recomp_os_cont_set_ch_linked(Runtime *rt, MipsContext *ctx, uint32_t max_channels, uint32_t last_command,
                                  RecompFunction acquire, RecompFunction release) {
    RECOMP_TRACE_OS(rt, ctx);
    set_controller_channels(rt, ctx, max_channels, last_command, acquire, release, 0x18);
}

// Update the linked controller globals using the SDK's 32-byte stack frame.
void recomp_os_cont_set_ch_linked_frame_32(Runtime *rt, MipsContext *ctx, uint32_t max_channels, uint32_t last_command,
                                           RecompFunction acquire, RecompFunction release) {
    RECOMP_TRACE_OS(rt, ctx);
    set_controller_channels(rt, ctx, max_channels, last_command, acquire, release, 0x20);
}

static int32_t init_motor(Runtime *rt, uint32_t queue, uint32_t pfs, unsigned channel) {
    if (channel >= 4)
        return PFS_ERR_INVALID;
    recomp_ram_address_write_slow(rt, pfs, 0x68);
    recomp_store32(rt, pfs, 0);
    recomp_store32(rt, pfs + 4, queue);
    recomp_store32(rt, pfs + 8, channel);
    recomp_store8(rt, pfs + 0x65, 0x80);
    RecompIO *s = io(rt);
    if (!rumble_present(s, channel))
        return pak_present(s, channel) ? PFS_ERR_DEVICE : PFS_ERR_NOPACK;
    recomp_ram_address(rt, queue, RECOMP_QUEUE_BYTES);
    s->rumble[channel].detect_bank = 0x80;
    s->rumble[channel].initialized = true;
    return 0;
}

// Initialize the SDK motor handle for an attached Rumble Pak or return the accessory error.
void recomp_os_motor_init(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t pfs = mips_reg_a1(ctx);
    int32_t status = init_motor(rt, mips_reg_a0(ctx), pfs, mips_reg_a2(ctx));
    if (!status)
        recomp_store32(rt, pfs, PFS_MOTOR_INITIALIZED);
    mips_reg_v0(ctx) = mips_s32(status);
}

// Initialize a Rumble Pak and set the early SDK's per-channel readiness word.
void recomp_os_motor_init_legacy(Runtime *rt, MipsContext *ctx, uint32_t ready) {
    RECOMP_TRACE_OS(rt, ctx);
    unsigned channel = mips_reg_a2(ctx);
    int32_t status = init_motor(rt, mips_reg_a0(ctx), mips_reg_a1(ctx), channel);
    if (!status) {
        uint32_t word = ready + channel * 4;
        if (!recomp_load32(rt, word))
            recomp_store32(rt, word, 1);
    }
    mips_reg_v0(ctx) = mips_s32(status);
}

static int32_t access_motor(Runtime *rt, uint32_t pfs, uint32_t ready, bool enabled, int32_t no_reply) {
    unsigned port = recomp_load32(rt, pfs + 8);
    if (port >= 4)
        return PFS_ERR_INVALID;
    if (ready ? !recomp_load32(rt, ready + port * 4) : !(recomp_load32(rt, pfs) & PFS_MOTOR_INITIALIZED))
        return PFS_ERR_INVALID;
    RecompIO *s = io(rt);
    if (!rumble_present(s, port))
        return pak_present(s, port) ? PFS_ERR_DEVICE : no_reply;
    if (!s->rumble[port].initialized)
        return PFS_ERR_INVALID;
    return set_motor(rt, &s->rumble[port], enabled) ? 0 : PFS_ERR_CONTRFAIL;
}

// Turn on the initialized Rumble Pak motor.
void recomp_os_motor_start(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_v0(ctx) = mips_s32(access_motor(rt, mips_reg_a0(ctx), 0, true, MOTOR_NO_RESPONSE));
}

// Turn off the initialized Rumble Pak motor.
void recomp_os_motor_stop(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_v0(ctx) = mips_s32(access_motor(rt, mips_reg_a0(ctx), 0, false, MOTOR_NO_RESPONSE));
}

// Start the motor on a channel initialized by the early SDK.
void recomp_os_motor_start_legacy(Runtime *rt, MipsContext *ctx, uint32_t ready) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_v0(ctx) = mips_s32(access_motor(rt, mips_reg_a0(ctx), ready, true, MOTOR_NO_RESPONSE));
}

// Stop the motor on a channel initialized by the early SDK.
void recomp_os_motor_stop_legacy(Runtime *rt, MipsContext *ctx, uint32_t ready) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_v0(ctx) = mips_s32(access_motor(rt, mips_reg_a0(ctx), ready, false, MOTOR_NO_RESPONSE));
}

// Apply the motor bit used by the SDK's shared start and stop routine.
void recomp_os_motor_access(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t value = mips_reg_a1(ctx);
    int32_t status = access_motor(rt, mips_reg_a0(ctx), 0, (uint8_t)value != 0, 0x80);
    if (!status && value > 1) {
        uint8_t payload[PAK_BLOCK_SIZE];
        memset(payload, (uint8_t)value, sizeof(payload));
        if (pak_data_crc(payload) != 0xeb)
            status = PFS_ERR_CONTRFAIL;
    }
    mips_reg_v0(ctx) = mips_s32(status);
}

// On first use, initialize controller polling and report connected ports and accessory status.
void recomp_os_cont_init(Runtime *rt, MipsContext *ctx, uint32_t timer_queue, uint32_t timer_message) {
    RECOMP_TRACE_OS(rt, ctx);
    RecompIO *s = io(rt);
    if (s->initialized) {
        mips_reg_v0(ctx) = 0;
        return;
    }
    uint32_t pattern = mips_reg_a1(ctx), status = mips_reg_a2(ctx);
    uint8_t mask = 0;
    recomp_ram_address(rt, mips_reg_a0(ctx), RECOMP_QUEUE_BYTES);
    recomp_ram_address_write_slow(rt, pattern, 1);
    recomp_ram_address_write_slow(rt, status, 16);
    for (unsigned n = 0; n < 4; n++) {
        bool connected = s->live[n].connected;
        if (connected)
            mask |= (uint8_t)(1u << n);
        recomp_store(rt, status + n * 4, connected ? 5 : 0, 2);
        recomp_store(rt, status + n * 4 + 2, connected && accessory_present(s, n) ? 1 : 0, 1);
        recomp_store(rt, status + n * 4 + 3, connected ? 0 : 8, 1);
    }
    recomp_store(rt, pattern, mask, 1);
    s->initialized = true;
    recomp_queue_create(rt, timer_queue, timer_message, 1);
    /* SDK initialization consumes its own SI notifications; none are left for the caller. */
    mips_reg_v0(ctx) = 0;
}

// Wait for the serial interface to become idle and refresh each configured port's controller status.
void recomp_os_cont_reset(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    RecompIO *s = io(rt);
    if (!s->initialized)
        recomp_fail("controller reset before osContInit", ctx->pc);
    uint32_t status = mips_reg_a1(ctx);
    recomp_ram_address(rt, mips_reg_a0(ctx), RECOMP_QUEUE_BYTES);
    /* Finish an earlier asynchronous transfer without consuming its event or
     * discarding its input snapshot. Guest execution is serialized once idle. */
    while (si_busy(s))
        recomp_thread_yield(rt);
    if (s->max_channels)
        recomp_ram_address_write_slow(rt, status, s->max_channels * 4);
    for (unsigned n = 0; n < s->max_channels; n++) {
        bool connected = s->live[n].connected;
        recomp_store(rt, status + n * 4 + 3, connected ? 0 : 8, 1);
        if (connected) {
            recomp_store(rt, status + n * 4, 5, 2);
            recomp_store(rt, status + n * 4 + 2, accessory_present(s, n) ? 1 : 0, 1);
        }
    }
    /* osContReset waits for and consumes all of its own SI notifications. */
    mips_reg_v0(ctx) = 0;
}

// Start an asynchronous controller input read, returning -1 if the serial interface is busy.
void recomp_os_cont_start_read(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    RecompIO *s = io(rt);
    if (!s->initialized)
        recomp_fail("controller read before osContInit", ctx->pc);
    recomp_ram_address(rt, mips_reg_a0(ctx), RECOMP_QUEUE_BYTES);
    if (si_busy(s)) {
        mips_reg_v0(ctx) = mips_s32(-1);
        return;
    }
    recomp_si_begin(rt, s, ctx->pc);
    s->stats.read_pending = true;
    s->stats.reads_started++;
    mips_reg_v0(ctx) = 0;
}

// Copy the last sampled buttons, stick positions and connection errors into the guest pad array.
void recomp_os_cont_get_read(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    RecompIO *s = io(rt);
    if (!s->initialized)
        recomp_fail("controller result before osContInit", ctx->pc);
    uint32_t pads = mips_reg_a0(ctx);
    if (s->max_channels)
        recomp_ram_address_write_slow(rt, pads, s->max_channels * 6);
    for (unsigned n = 0; n < s->max_channels; n++) {
        const RecompPad *pad = &s->result[n];
        recomp_store(rt, pads + n * 6 + 4, pad->connected ? 0 : 8, 1);
        if (pad->connected) {
            recomp_store(rt, pads + n * 6, pad->buttons, 2);
            recomp_store(rt, pads + n * 6 + 2, (uint8_t)pad->stick_x, 1);
            recomp_store(rt, pads + n * 6 + 3, (uint8_t)pad->stick_y, 1);
        }
    }
}

// Start an asynchronous controller status query, returning -1 if the serial interface is busy.
void recomp_os_cont_start_query(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    RecompIO *s = io(rt);
    if (!s->initialized)
        recomp_fail("controller query before osContInit", ctx->pc);
    recomp_ram_address(rt, mips_reg_a0(ctx), RECOMP_QUEUE_BYTES);
    if (si_busy(s)) {
        mips_reg_v0(ctx) = mips_s32(-1);
        return;
    }
    recomp_si_begin(rt, s, ctx->pc);
    s->stats.query_pending = true;
    s->stats.queries_started++;
    mips_reg_v0(ctx) = 0;
}

// Write each polled controller's type, accessory status and connection error to guest memory.
void recomp_os_cont_get_query(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    RecompIO *s = io(rt);
    if (!s->initialized)
        recomp_fail("controller status before osContInit", ctx->pc);
    uint32_t status = mips_reg_a0(ctx);
    if (s->max_channels)
        recomp_ram_address_write_slow(rt, status, s->max_channels * 4);
    const RecompPad *pads = s->stats.queries_completed ? s->query_result : s->live;
    for (unsigned n = 0; n < s->max_channels; n++) {
        recomp_store(rt, status + n * 4, pads[n].connected ? 5 : 0, 2);
        recomp_store(rt, status + n * 4 + 2, pads[n].connected && accessory_present(s, n) ? 1 : 0, 1);
        recomp_store(rt, status + n * 4 + 3, pads[n].connected ? 0 : 8, 1);
    }
}
