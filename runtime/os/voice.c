#include "io_internal.h"

#include <string.h>

enum {
    VOICE_ERR_NO_CONTROLLER = 1,
    VOICE_ERR_TRANSFER = 4,
    VOICE_ERR_INVALID = 5,
    VOICE_ERR_DEVICE = 11,
    VOICE_ERR_NOT_READY = 12,
    VOICE_ERR_DICTIONARY_FULL = 13,
    VOICE_ERR_WORD = 14,
    VOICE_ERR_RESULT = 15,
    VOICE_READ_36 = 0x09,
    VOICE_WRITE_20 = 0x0a,
    VOICE_READ_2 = 0x0b,
    VOICE_WRITE_4 = 0x0c,
    VOICE_ADC_COMMAND = 0x0d,
};

static int32_t voice_si_transfer(Runtime *rt, MipsContext *ctx, RecompFunction dma, uint32_t pif, uint32_t queue,
                                 RawSITransfer transfer) {
    int32_t result = sdk_si_dma(rt, ctx, dma, pif, transfer);
    (void)recomp_queue_recv(rt, queue, 0, RECOMP_MESG_BLOCK);
    return result;
}

// Reset one controller channel through its linked SI access and completion queues.
void recomp_os_cont_channel_reset(Runtime *rt, MipsContext *ctx, uint32_t pif, RecompFunction acquire,
                                  RecompFunction release, RecompFunction dma) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t queue = mips_reg_a0(ctx), port = mips_reg_a1(ctx);
    unsigned skip = mips_i32(port) > 0 ? port : 0;
    uint64_t sp = mips_reg_sp(ctx);
    mips_reg_sp(ctx) = mips_s32((uint32_t)sp - 0x28);
    acquire(rt, ctx);
    recomp_store32(rt, pif + 60, 1);
    recomp_fill_ram(rt, pif, 0, skip);
    recomp_store8(rt, pif + skip, 0xfd);
    recomp_store8(rt, pif + skip + 1, 0xfe);
    voice_si_transfer(rt, ctx, dma, pif, queue, SI_WRITE_PACKET);
    int32_t result = voice_si_transfer(rt, ctx, dma, pif, queue, SI_READ_PACKET);
    release(rt, ctx);
    mips_reg_sp(ctx) = sp;
    mips_reg_v0(ctx) = mips_s32(result);
}

static void write_voice_header(Runtime *rt, uint32_t header, uint8_t tx, uint8_t rx, uint8_t command) {
    recomp_store8(rt, header, tx);
    recomp_store8(rt, header + 1, rx);
    recomp_store8(rt, header + 2, command);
}

static void prepare_voice_packet(Runtime *rt, uint32_t pif, unsigned port, uint8_t tx, uint8_t rx, uint8_t command) {
    recomp_store32(rt, pif + 60, 1);
    recomp_fill_ram(rt, pif, 0, port);
    write_voice_header(rt, pif + port, tx, rx, command);
    recomp_store8(rt, pif + port + 2 + tx + rx, 0xfe);
}

static int32_t voice_status_result(Runtime *rt, uint32_t slot, uint32_t output) {
    uint8_t reply = recomp_load8(rt, slot + 1);
    uint16_t type = recomp_load8(rt, slot + 3) | ((uint16_t)recomp_load8(rt, slot + 4) << 8);
    uint8_t status = recomp_load8(rt, slot + 5);
    recomp_store8(rt, output, status);
    if (reply & 0x80)
        return VOICE_ERR_NO_CONTROLLER;
    if (reply & 0x40)
        return VOICE_ERR_TRANSFER;
    if (type != 0x0100)
        return VOICE_ERR_DEVICE;
    return status & 4 ? VOICE_ERR_TRANSFER : 0;
}

// Query the voice unit status through the linked SI queue and retry failed reads.
void recomp_os_voice_get_status(Runtime *rt, MipsContext *ctx, uint32_t pif, uint32_t last_command,
                                RecompFunction acquire, RecompFunction release, RecompFunction dma) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t queue = mips_reg_a0(ctx), port = mips_reg_a1(ctx), output = mips_reg_a2(ctx);
    if (port >= 4) {
        mips_reg_v0(ctx) = VOICE_ERR_INVALID;
        return;
    }
    uint64_t sp = mips_reg_sp(ctx);
    mips_reg_sp(ctx) = mips_s32((uint32_t)sp - 0x68);
    acquire(rt, ctx);
    prepare_voice_packet(rt, pif, port, 1, 3, 0);
    recomp_store8(rt, last_command, 0xfe);
    voice_si_transfer(rt, ctx, dma, pif, queue, SI_WRITE_PACKET);
    int32_t result;
    unsigned reads = 0;
    do {
        voice_si_transfer(rt, ctx, dma, pif, queue, SI_READ_PACKET);
        result = voice_status_result(rt, pif + port, output);
    } while (result == VOICE_ERR_TRANSFER && ++reads < 4);
    release(rt, ctx);
    mips_reg_sp(ctx) = sp;
    mips_reg_v0(ctx) = mips_s32(result);
}

// Write the voice unit converter setting, reusing the SDK packet for the same port.
void recomp_os_voice_set_ad_converter(Runtime *rt, MipsContext *ctx, uint32_t pif, uint32_t last_command,
                                      uint32_t last_port, RecompFunction acquire, RecompFunction status,
                                      RecompFunction release, RecompFunction dma) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t queue = mips_reg_a0(ctx), port = mips_reg_a1(ctx);
    uint8_t value = (uint8_t)mips_reg_a2(ctx);
    if (port >= 4) {
        mips_reg_v0(ctx) = VOICE_ERR_INVALID;
        return;
    }
    uint64_t sp = mips_reg_sp(ctx);
    mips_reg_sp(ctx) = mips_s32((uint32_t)sp - 0x68);
    acquire(rt, ctx);
    uint32_t slot = pif + port;
    int32_t result;
    unsigned attempts = 0;
    do {
        if (recomp_load8(rt, last_command) != VOICE_ADC_COMMAND || recomp_load32(rt, last_port) != port) {
            recomp_store8(rt, last_command, VOICE_ADC_COMMAND);
            recomp_store32(rt, last_port, port);
            prepare_voice_packet(rt, pif, port, 3, 1, VOICE_ADC_COMMAND);
            recomp_store8(rt, slot + 5, 0);
        }
        recomp_store8(rt, slot + 3, value);
        recomp_store8(rt, slot + 4, pak_address_crc((unsigned)value << 8));
        voice_si_transfer(rt, ctx, dma, pif, queue, SI_WRITE_PACKET);
        voice_si_transfer(rt, ctx, dma, pif, queue, SI_READ_PACKET);
        result = 0;
        if (recomp_load8(rt, slot + 1) & 0xc0) {
            result = VOICE_ERR_NO_CONTROLLER;
        } else if (recomp_load8(rt, slot + 5) & 1) {
            mips_reg_a0(ctx) = mips_s32(queue);
            mips_reg_a1(ctx) = mips_s32(port);
            mips_reg_a2(ctx) = mips_s32((uint32_t)mips_reg_sp(ctx) + 0x5b);
            status(rt, ctx);
            result = mips_i32(mips_reg_v0(ctx));
            if (result)
                break;
            result = VOICE_ERR_TRANSFER;
        }
    } while (result == VOICE_ERR_TRANSFER && ++attempts < 4);
    release(rt, ctx);
    mips_reg_sp(ctx) = sp;
    mips_reg_v0(ctx) = mips_s32(result);
}

// Program the voice input mode before applying the indexed gain setting.
void recomp_os_voice_control_gain(Runtime *rt, MipsContext *ctx, uint32_t gains, RecompFunction set_converter) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t handle = mips_reg_a0(ctx);
    bool analog = mips_reg_a1(ctx) != 0;
    uint32_t gain = mips_reg_a2(ctx);
    uint64_t sp = mips_reg_sp(ctx);
    mips_reg_sp(ctx) = mips_s32((uint32_t)sp - 0x18);
    mips_reg_a0(ctx) = mips_s32(recomp_load32(rt, handle));
    mips_reg_a1(ctx) = mips_s32(recomp_load32(rt, handle + 4));
    mips_reg_a2(ctx) = analog ? 0x98 : 0x18;
    set_converter(rt, ctx);
    if (!mips_reg_v0(ctx)) {
        if (gain >= 8) {
            mips_reg_v0(ctx) = VOICE_ERR_INVALID;
        } else {
            mips_reg_a0(ctx) = mips_s32(recomp_load32(rt, handle));
            mips_reg_a1(ctx) = mips_s32(recomp_load32(rt, handle + 4));
            mips_reg_a2(ctx) = (uint8_t)(recomp_load8(rt, gains + gain) + 2);
            set_converter(rt, ctx);
        }
    }
    mips_reg_sp(ctx) = sp;
}

static uint8_t voice_data_crc(Runtime *rt, uint32_t address, uint32_t bytes) {
    uint8_t crc = 0;
    for (uint32_t i = 0; i < bytes; i++)
        crc = joybus_crc_byte(crc, recomp_load8(rt, address + i));
    return joybus_crc_byte(crc, 0);
}

// Compute the Joybus data CRC over a variable-length voice payload.
void recomp_os_voice_data_crc(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_v0(ctx) = voice_data_crc(rt, mips_reg_a0(ctx), mips_reg_a1(ctx));
}

static void voice_copy(Runtime *rt, MipsContext *ctx, uint32_t src, uint32_t dest, unsigned bytes) {
    mips_reg_a0(ctx) = mips_s32(src);
    mips_reg_a1(ctx) = mips_s32(dest);
    mips_reg_a2(ctx) = bytes;
    recomp_os_bcopy(rt, ctx);
}

static void voice_block_transfer(Runtime *rt, MipsContext *ctx, uint32_t pif, uint32_t last_command, uint32_t last_port,
                                 RecompFunction acquire, RecompFunction status, RecompFunction release,
                                 RecompFunction dma, uint8_t command, unsigned bytes, bool write) {
    uint32_t queue = mips_reg_a0(ctx), port = mips_reg_a1(ctx), buffer = mips_reg_a3(ctx);
    uint16_t block = mips_reg_a2(ctx);
    uint64_t sp = mips_reg_sp(ctx);
    uint32_t frame = (uint32_t)sp - (write ? 0x70 : 0x68);
    mips_reg_sp(ctx) = mips_s32(frame);
    acquire(rt, ctx);
    int32_t result;
    for (unsigned attempt = 0; attempt < 4; attempt++) {
        uint32_t slot = pif + port;
        if (recomp_load8(rt, last_command) != command || recomp_load32(rt, last_port) != port) {
            unsigned skip = mips_i32(port) > 0 ? port : 0;
            slot = pif + skip;
            recomp_store8(rt, last_command, command);
            recomp_store32(rt, last_port, port);
            recomp_fill_ram(rt, pif, 0, skip);
            recomp_store32(rt, pif + 60, 1);
            recomp_store8(rt, slot, 0xff);
            write_voice_header(rt, slot + 1, write ? 3 + bytes : 3, write ? 1 : bytes + 1, command);
            recomp_store8(rt, slot + 6 + bytes, 0xff);
            recomp_store8(rt, slot + 7 + bytes, 0xfe);
        }
        uint32_t data = slot + 6;
        recomp_store8(rt, slot + 4, block >> 3);
        recomp_store8(rt, slot + 5, (block << 5) | pak_address_crc((unsigned)block << 5));
        if (write)
            voice_copy(rt, ctx, buffer, data, bytes);
        (void)sdk_si_dma(rt, ctx, dma, pif, SI_WRITE_PACKET);
        uint8_t crc = write ? voice_data_crc(rt, buffer, bytes) : 0;
        (void)recomp_queue_recv(rt, queue, 0, RECOMP_MESG_BLOCK);
        voice_si_transfer(rt, ctx, dma, pif, queue, SI_READ_PACKET);
        if (recomp_load8(rt, slot + 2) & 0xc0) {
            result = VOICE_ERR_NO_CONTROLLER;
            break;
        }
        if (!write)
            crc = voice_data_crc(rt, data, bytes);
        if (recomp_load8(rt, data + bytes) == crc) {
            if (!write)
                voice_copy(rt, ctx, data, buffer, bytes);
            result = 0;
            break;
        }

        mips_reg_a0(ctx) = mips_s32(queue);
        mips_reg_a1(ctx) = mips_s32(port);
        mips_reg_a2(ctx) = mips_s32(frame + (write ? 0x6b : 0x63));
        status(rt, ctx);
        result = mips_i32(mips_reg_v0(ctx));
        if (result)
            break;
        result = VOICE_ERR_TRANSFER;
    }
    release(rt, ctx);
    mips_reg_sp(ctx) = sp;
    mips_reg_v0(ctx) = mips_s32(result);
}

// Read two bytes from a voice unit address and check the reply CRC.
void recomp_os_voice_read2(Runtime *rt, MipsContext *ctx, uint32_t pif, uint32_t last_command, uint32_t last_port,
                           RecompFunction acquire, RecompFunction status, RecompFunction release, RecompFunction dma) {
    RECOMP_TRACE_OS(rt, ctx);
    voice_block_transfer(rt, ctx, pif, last_command, last_port, acquire, status, release, dma, VOICE_READ_2, 2, false);
}

// Read 36 bytes from a voice unit address and check the reply CRC.
void recomp_os_voice_read36(Runtime *rt, MipsContext *ctx, uint32_t pif, uint32_t last_command, uint32_t last_port,
                            RecompFunction acquire, RecompFunction status, RecompFunction release, RecompFunction dma) {
    RECOMP_TRACE_OS(rt, ctx);
    voice_block_transfer(rt, ctx, pif, last_command, last_port, acquire, status, release, dma, VOICE_READ_36, 36,
                         false);
}

// Write four bytes to a voice unit address and check the reply CRC.
void recomp_os_voice_write4(Runtime *rt, MipsContext *ctx, uint32_t pif, uint32_t last_command, uint32_t last_port,
                            RecompFunction acquire, RecompFunction status, RecompFunction release, RecompFunction dma) {
    RECOMP_TRACE_OS(rt, ctx);
    voice_block_transfer(rt, ctx, pif, last_command, last_port, acquire, status, release, dma, VOICE_WRITE_4, 4, true);
}

// Write 20 bytes to a voice unit address and check the reply CRC.
void recomp_os_voice_write20(Runtime *rt, MipsContext *ctx, uint32_t pif, uint32_t last_command, uint32_t last_port,
                             RecompFunction acquire, RecompFunction status, RecompFunction release,
                             RecompFunction dma) {
    RECOMP_TRACE_OS(rt, ctx);
    voice_block_transfer(rt, ctx, pif, last_command, last_port, acquire, status, release, dma, VOICE_WRITE_20, 20,
                         true);
}

// Read the voice unit's command result and update the state in its handle.
void recomp_os_voice_check_result(Runtime *rt, MipsContext *ctx, RecompFunction status, RecompFunction read2) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t handle = mips_reg_a0(ctx), output = mips_reg_a1(ctx);
    uint64_t sp = mips_reg_sp(ctx);
    uint32_t frame = (uint32_t)sp - 0x28;
    mips_reg_sp(ctx) = mips_s32(frame);
    mips_reg_a0(ctx) = mips_s32(recomp_load32(rt, handle));
    mips_reg_a1(ctx) = mips_s32(recomp_load32(rt, handle + 4));
    mips_reg_a2(ctx) = mips_s32(output);
    status(rt, ctx);
    if (!mips_reg_v0(ctx)) {
        if (recomp_load8(rt, output) & 1) {
            mips_reg_v0(ctx) = VOICE_ERR_RESULT;
        } else {
            mips_reg_a0(ctx) = mips_s32(recomp_load32(rt, handle));
            mips_reg_a1(ctx) = mips_s32(recomp_load32(rt, handle + 4));
            mips_reg_a2(ctx) = 0;
            mips_reg_a3(ctx) = mips_s32(frame + 0x20);
            read2(rt, ctx);
            if (!mips_reg_v0(ctx)) {
                recomp_store8(rt, handle + 0xc, recomp_load8(rt, frame + 0x20) & 7);
                uint8_t flags = recomp_load8(rt, frame + 0x20);
                uint8_t code = recomp_load8(rt, frame + 0x21);
                mips_reg_v0(ctx) = flags & 0x40 ? VOICE_ERR_RESULT : code << 8;
            }
        }
    }
    mips_reg_sp(ctx) = sp;
}

static void voice_handle_arguments(Runtime *rt, MipsContext *ctx, uint32_t handle) {
    mips_reg_a1(ctx) = mips_s32(recomp_load32(rt, handle + 4));
    mips_reg_a0(ctx) = mips_s32(recomp_load32(rt, handle));
}

static int32_t voice_check_status(Runtime *rt, MipsContext *ctx, uint32_t handle, uint32_t output,
                                  RecompFunction status, uint8_t mask, int32_t busy_result) {
    voice_handle_arguments(rt, ctx, handle);
    mips_reg_a2(ctx) = mips_s32(output);
    status(rt, ctx);
    int32_t result = mips_i32(mips_reg_v0(ctx));
    return !result && (recomp_load8(rt, output) & mask) ? busy_result : result;
}

static int32_t voice_command_block(Runtime *rt, MipsContext *ctx, uint32_t handle, uint32_t payload,
                                   RecompFunction transfer) {
    voice_handle_arguments(rt, ctx, handle);
    mips_reg_a2(ctx) = 0;
    mips_reg_a3(ctx) = mips_s32(payload);
    transfer(rt, ctx);
    return mips_i32(mips_reg_v0(ctx));
}

static int32_t voice_command_result(Runtime *rt, MipsContext *ctx, uint32_t handle, uint32_t output,
                                    RecompFunction check_result) {
    mips_reg_a0(ctx) = mips_s32(handle);
    mips_reg_a1(ctx) = mips_s32(output);
    check_result(rt, ctx);
    return mips_i32(mips_reg_v0(ctx));
}

// Reset and configure the voice unit, then initialize its command state.
void recomp_os_voice_init(Runtime *rt, MipsContext *ctx, uint32_t settings, RecompFunction status, RecompFunction reset,
                          RecompFunction set_converter, RecompFunction write4, RecompFunction check_result) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t queue = mips_reg_a0(ctx), handle = mips_reg_a1(ctx), port = mips_reg_a2(ctx);
    uint64_t sp = mips_reg_sp(ctx);
    uint32_t frame = (uint32_t)sp - 0x40, output = frame + 0x37;
    mips_reg_sp(ctx) = mips_s32(frame);
    recomp_store8(rt, output, 0);
    recomp_store32(rt, handle + 4, port);
    recomp_store32(rt, handle, queue);
    recomp_store32(rt, handle + 8, 0);
    mips_reg_a0(ctx) = mips_s32(queue);
    mips_reg_a1(ctx) = mips_s32(port);
    mips_reg_a2(ctx) = mips_s32(output);
    status(rt, ctx);
    int32_t result = mips_i32(mips_reg_v0(ctx));
    if (result)
        goto done;
    mips_reg_a0(ctx) = mips_s32(queue);
    mips_reg_a1(ctx) = mips_s32(port);
    reset(rt, ctx);
    if (mips_reg_v0(ctx)) {
        result = VOICE_ERR_TRANSFER;
        goto done;
    }
    for (unsigned i = 0; i < 5; i++) {
        mips_reg_a0(ctx) = mips_s32(queue);
        mips_reg_a1(ctx) = mips_s32(port);
        mips_reg_a2(ctx) = recomp_load8(rt, settings + i);
        set_converter(rt, ctx);
        result = mips_i32(mips_reg_v0(ctx));
        if (result)
            goto done;
    }
    mips_reg_a0(ctx) = mips_s32(queue);
    mips_reg_a1(ctx) = mips_s32(port);
    mips_reg_a2(ctx) = mips_s32(output);
    status(rt, ctx);
    result = mips_i32(mips_reg_v0(ctx));
    if (result)
        goto done;
    if (recomp_load8(rt, output) & 2) {
        result = VOICE_ERR_RESULT;
        goto done;
    }
    recomp_store32(rt, frame + 0x30, 0x00000100);
    mips_reg_a0(ctx) = mips_s32(queue);
    mips_reg_a1(ctx) = mips_s32(port);
    mips_reg_a2(ctx) = 0;
    mips_reg_a3(ctx) = mips_s32(frame + 0x30);
    write4(rt, ctx);
    result = mips_i32(mips_reg_v0(ctx));
    if (!result) {
        result = voice_command_result(rt, ctx, handle, output, check_result);
        if (result & 0xff00)
            result = VOICE_ERR_INVALID;
    }
done:
    mips_reg_sp(ctx) = sp;
    mips_reg_v0(ctx) = mips_s32(result);
}

// Set the capacity of a freshly cleared voice dictionary.
void recomp_os_voice_clear_dictionary(Runtime *rt, MipsContext *ctx, RecompFunction status, RecompFunction write4,
                                      RecompFunction check_result) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t handle = mips_reg_a0(ctx);
    uint8_t words = mips_reg_a1(ctx);
    uint64_t sp = mips_reg_sp(ctx);
    uint32_t frame = (uint32_t)sp - 0x30, output = frame + 0x2b;
    mips_reg_sp(ctx) = mips_s32(frame);
    int32_t result = voice_check_status(rt, ctx, handle, output, status, 2, VOICE_ERR_RESULT);
    if (!result) {
        recomp_store32(rt, frame + 0x24, 0x02000000 | (words << 8));
        result = voice_command_block(rt, ctx, handle, frame + 0x24, write4);
        if (!result) {
            result = voice_command_result(rt, ctx, handle, output, check_result);
            if (result & 0xff00)
                result = VOICE_ERR_INVALID;
        }
    }
    mips_reg_sp(ctx) = sp;
    mips_reg_v0(ctx) = mips_s32(result);
}

// Send the voice dictionary's word mask, padding an odd byte count for the unit.
void recomp_os_voice_mask_dictionary(Runtime *rt, MipsContext *ctx, RecompFunction status, RecompFunction write20,
                                     RecompFunction check_result) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t handle = mips_reg_a0(ctx), mask = mips_reg_a1(ctx), bytes = mips_reg_a2(ctx);
    uint64_t sp = mips_reg_sp(ctx);
    uint32_t frame = (uint32_t)sp - 0x48, output = frame + 0x3b, payload = frame + 0x24;
    mips_reg_sp(ctx) = mips_s32(frame);
    int32_t result = voice_check_status(rt, ctx, handle, output, status, 2, VOICE_ERR_RESULT);
    if (!result) {
        bool odd = (bytes & 1) != 0;
        bytes += odd;
        recomp_fill_ram(rt, payload, 0, 20);
        recomp_store8(rt, payload + 18 - bytes, 4);
        for (uint32_t i = 0; mips_i32(i) < mips_i32(bytes); i++)
            recomp_store8(rt, payload + 20 - bytes + i, recomp_load8(rt, mask + i));
        if (odd)
            recomp_store8(rt, payload + 19, 0);
        result = voice_command_block(rt, ctx, handle, payload, write20);
        if (!result) {
            result = voice_command_result(rt, ctx, handle, output, check_result);
            if (result & 0xff00)
                result = VOICE_ERR_INVALID;
        }
    }
    mips_reg_sp(ctx) = sp;
    mips_reg_v0(ctx) = mips_s32(result);
}

// Encode a word as little-endian character pairs and add it to the voice dictionary.
void recomp_os_voice_set_word(Runtime *rt, MipsContext *ctx, RecompFunction status, RecompFunction write20,
                              RecompFunction check_result) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t handle = mips_reg_a0(ctx), word = mips_reg_a1(ctx);
    uint64_t sp = mips_reg_sp(ctx);
    uint32_t frame = (uint32_t)sp - 0x58, output = frame + 0x4b, payload = frame + 0x20;
    mips_reg_sp(ctx) = mips_s32(frame);
    int32_t result = voice_check_status(rt, ctx, handle, output, status, 2, VOICE_ERR_RESULT);
    if (result)
        goto done;
    uint32_t bytes = 0;
    while (recomp_load8(rt, word + bytes))
        bytes += 2;
    recomp_fill_ram(rt, payload, 0, 40);
    uint32_t dst = payload + 38 - bytes;
    for (uint32_t i = 0; mips_i32(i) < mips_i32(bytes); i += 2) {
        recomp_store8(rt, dst + i + 1, recomp_load8(rt, word + i));
        recomp_store8(rt, dst + i, recomp_load8(rt, word + i + 1));
    }
    recomp_store8(rt, payload + 34 - bytes, 3);
    if (mips_i32(bytes) >= 15) {
        result = voice_command_block(rt, ctx, handle, payload, write20);
        if (result)
            goto done;
    }
    result = voice_command_block(rt, ctx, handle, payload + 20, write20);
    if (!result) {
        result = voice_command_result(rt, ctx, handle, output, check_result);
        if (result & 0x100)
            result = VOICE_ERR_DICTIONARY_FULL;
        else if (result & 0x200)
            result = VOICE_ERR_WORD;
        else if (result & 0xff00)
            result = VOICE_ERR_INVALID;
    }
done:
    mips_reg_sp(ctx) = sp;
    mips_reg_v0(ctx) = mips_s32(result);
}

static bool voice_small_tsu(uint16_t kana) {
    return kana == 0x82c1 || kana == 0x8362;
}

static bool voice_syllabic_n(uint16_t kana) {
    return kana == 0x82f1 || kana == 0x8393;
}

static bool voice_valid_kana(uint16_t kana) {
    return kana == 0x815b || (kana >= 0x829f && kana <= 0x82f1) || (kana >= 0x8340 && kana <= 0x8396 && kana != 0x837f);
}

static bool voice_starts_word(uint16_t kana) {
    return kana != 0x815b && kana != 0x82ec && kana != 0x838e && kana != 0x8395 && kana != 0x8396 &&
           !voice_small_tsu(kana) && !voice_syllabic_n(kana);
}

static const uint16_t *voice_small_kana_predecessors(uint16_t kana) {
    static const uint16_t small_a[] = {0x82d3, 0x8374, 0x8394, 0};
    static const uint16_t small_i[] = {0x82a4, 0x82c4, 0x82c5, 0x82d3, 0x8345, 0x8365, 0x8366, 0x8374, 0x8394, 0};
    static const uint16_t small_u[] = {0x82c6, 0x82c7, 0x82d3, 0x8367, 0x8368, 0x8374, 0x8394, 0};
    static const uint16_t small_e[] = {0x82a4, 0x82b5, 0x82b6, 0x82bf, 0x82c0, 0x82c2, 0x82d3, 0x8345,
                                       0x8356, 0x8357, 0x8360, 0x8361, 0x8363, 0x8374, 0x8394, 0};
    static const uint16_t small_o[] = {0x82a4, 0x82d3, 0x8345, 0x8374, 0x8394, 0};
    static const uint16_t small_ya_yu_yo[] = {0x82ab, 0x82ac, 0x82b5, 0x82b6, 0x82bf, 0x82c0, 0x82c9, 0x82d0, 0x82d1,
                                              0x82d2, 0x82dd, 0x82e8, 0x834c, 0x834d, 0x8356, 0x8357, 0x8360, 0x8361,
                                              0x836a, 0x8371, 0x8372, 0x8373, 0x837e, 0x838a, 0x8394, 0};
    switch (kana) {
        case 0x829f:
        case 0x8340:
            return small_a;
        case 0x82a1:
        case 0x8342:
            return small_i;
        case 0x82a3:
        case 0x8344:
            return small_u;
        case 0x82a5:
        case 0x8346:
            return small_e;
        case 0x82a7:
        case 0x8348:
            return small_o;
        case 0x82e1:
        case 0x82e3:
        case 0x82e5:
        case 0x8383:
        case 0x8385:
        case 0x8387:
            return small_ya_yu_yo;
        default:
            return NULL;
    }
}

static bool voice_kana_follows(uint16_t kana, uint16_t previous) {
    if (!previous && !voice_starts_word(kana))
        return false;
    if (voice_syllabic_n(previous) && (kana == 0x815b || voice_syllabic_n(kana)))
        return false;
    if (voice_small_tsu(previous) && (kana == 0x815b || voice_small_tsu(kana) || (kana >= 0x829f && kana <= 0x82a8) ||
                                      (kana >= 0x82c8 && kana <= 0x82cc) || (kana >= 0x82dc && kana <= 0x82f1) ||
                                      (kana >= 0x8340 && kana <= 0x8349) || (kana >= 0x8369 && kana <= 0x836d) ||
                                      (kana >= 0x837d && kana <= 0x8393)))
        return false;

    const uint16_t *allowed = voice_small_kana_predecessors(kana);
    if (!allowed)
        return true;
    for (; *allowed; allowed++)
        if (*allowed == previous)
            return true;
    return false;
}

// Validate the SDK's Shift-JIS character set and legal pairs for a dictionary word.
void recomp_os_voice_check_word(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    uint64_t sp = mips_reg_sp(ctx);
    uint32_t frame = (uint32_t)sp - 0x10, word = mips_reg_a0(ctx);
    mips_reg_sp(ctx) = mips_s32(frame);
    /* The SDK leaves the last examined character and consumed byte count on the guest stack.
     * It reads that character even when the input starts with its terminator. */
    recomp_store32(rt, frame + 0xc, 0);
    uint16_t previous = 0;
    uint32_t bytes = 0;
    uint8_t lead = recomp_load8(rt, word);
    bool valid = true;
    while (lead) {
        uint16_t kana = (lead << 8) | recomp_load8(rt, word + 1);
        recomp_store16(rt, frame + 6, kana);
        if (!voice_valid_kana(kana) || !voice_kana_follows(kana, previous)) {
            valid = false;
            break;
        }
        bytes += 2;
        recomp_store32(rt, frame + 0xc, bytes);
        previous = kana;
        word += 2;
        lead = recomp_load8(rt, word);
    }
    mips_reg_v0(ctx) = valid && !voice_small_tsu(recomp_load16(rt, frame + 6)) ? 0 : VOICE_ERR_WORD;
    mips_reg_sp(ctx) = sp;
}

// Start a voice recognition read and mark the handle ready to collect its result.
void recomp_os_voice_start_read_data(Runtime *rt, MipsContext *ctx, RecompFunction status, RecompFunction write4,
                                     RecompFunction check_result) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t handle = mips_reg_a0(ctx);
    uint64_t sp = mips_reg_sp(ctx);
    uint32_t frame = (uint32_t)sp - 0x30, output = frame + 0x2b;
    mips_reg_sp(ctx) = mips_s32(frame);
    int32_t result = voice_check_status(rt, ctx, handle, output, status, 2, VOICE_ERR_RESULT);
    if (!result) {
        if (recomp_load32(rt, handle + 8)) {
            result = VOICE_ERR_INVALID;
        } else {
            recomp_store32(rt, frame + 0x24, 0x05000000);
            result = voice_command_block(rt, ctx, handle, frame + 0x24, write4);
            if (!result) {
                result = voice_command_result(rt, ctx, handle, output, check_result);
                if (result & 0xff00)
                    result = VOICE_ERR_INVALID;
                else
                    recomp_store32(rt, handle + 8, 1);
            }
        }
    }
    mips_reg_sp(ctx) = sp;
    mips_reg_v0(ctx) = mips_s32(result);
}

// Stop a voice recognition read, polling up to twenty times for command completion.
void recomp_os_voice_stop_read_data(Runtime *rt, MipsContext *ctx, RecompFunction status, RecompFunction write4,
                                    RecompFunction check_result) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t handle = mips_reg_a0(ctx);
    uint64_t sp = mips_reg_sp(ctx);
    uint32_t frame = (uint32_t)sp - 0x48, output = frame + 0x3f;
    mips_reg_sp(ctx) = mips_s32(frame);
    int32_t result = voice_check_status(rt, ctx, handle, output, status, 2, VOICE_ERR_RESULT);
    if (result)
        goto done;
    if (!recomp_load32(rt, handle + 8)) {
        result = VOICE_ERR_INVALID;
        goto done;
    }
    recomp_store32(rt, frame + 0x38, 0x00000700);
    result = voice_command_block(rt, ctx, handle, frame + 0x38, write4);
    if (result)
        goto done;
    for (unsigned reply = 0; reply < 20; reply++) {
        result = voice_command_result(rt, ctx, handle, output, check_result);
        if (result & 0xff00) {
            unsigned code = result & 7;
            if (code != 0 && code != 7) {
                /* The unit rejected the stop. Leave the handle available for another attempt. */
                result = VOICE_ERR_INVALID;
                break;
            }
            result = 0;
        }
        recomp_store32(rt, handle + 8, 0);
        if (result != VOICE_ERR_RESULT)
            break;
    }
done:
    mips_reg_sp(ctx) = sp;
    mips_reg_v0(ctx) = mips_s32(result);
}

static uint16_t voice_read_le16(Runtime *rt, uint32_t address) {
    uint8_t high = recomp_load8(rt, address + 1);
    return (high << 8) | recomp_load8(rt, address);
}

static void voice_decode_read_data(Runtime *rt, uint32_t payload, uint32_t result) {
    recomp_store16(rt, result, voice_read_le16(rt, payload + 4));
    recomp_store16(rt, result + 2, recomp_load8(rt, payload + 6));
    recomp_store16(rt, result + 4, voice_read_le16(rt, payload + 8));
    recomp_store16(rt, result + 6, voice_read_le16(rt, payload + 10));
    recomp_store16(rt, result + 8, voice_read_le16(rt, payload + 12));
    for (unsigned i = 0; i < 5; i++) {
        recomp_store16(rt, result + 10 + 2 * i, voice_read_le16(rt, payload + 14 + 4 * i));
        recomp_store16(rt, result + 20 + 2 * i, voice_read_le16(rt, payload + 16 + 4 * i));
    }
    if (recomp_load16(rt, result + 10) == 0x7fff)
        recomp_store16(rt, result + 2, 0);
}

// Advance the voice read state and decode the unit's recognition results.
void recomp_os_voice_get_read_data(Runtime *rt, MipsContext *ctx, uint32_t initial_status, RecompFunction status,
                                   RecompFunction read2, RecompFunction write4, RecompFunction read36) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t handle = mips_reg_a0(ctx), output = mips_reg_a1(ctx);
    uint64_t sp = mips_reg_sp(ctx);
    uint32_t frame = (uint32_t)sp - 0x68, payload = frame + 0x38, unit_status = frame + 0x5f;
    mips_reg_sp(ctx) = mips_s32(frame);
    uint32_t state = recomp_load32(rt, handle + 8);
    int32_t result = VOICE_ERR_INVALID;
    if (state < 1 || state > 4)
        goto done;
    if (state == 1) {
        result = voice_check_status(rt, ctx, handle, unit_status, status, 1, VOICE_ERR_NOT_READY);
        if (result)
            goto done;
        result = voice_command_block(rt, ctx, handle, payload, read2);
        if (result)
            goto done;
        uint8_t code = recomp_load8(rt, payload) & 7;
        recomp_store8(rt, handle + 0xc, code);
        recomp_store8(rt, initial_status, code);
        if (code != 0 && code != 7) {
            result = VOICE_ERR_NOT_READY;
            goto done;
        }
        state = 2;
        recomp_store32(rt, handle + 8, state);
    }
    if (state == 2) {
        result = voice_check_status(rt, ctx, handle, unit_status, status, 2, VOICE_ERR_RESULT);
        if (result)
            goto done;
        recomp_store32(rt, payload, 0x00000600);
        result = voice_command_block(rt, ctx, handle, payload, write4);
        if (result)
            goto done;
        state = 3;
        recomp_store32(rt, handle + 8, state);
    }
    if (state == 3) {
        result = voice_check_status(rt, ctx, handle, unit_status, status, 1, VOICE_ERR_RESULT);
        if (result)
            goto done;
        result = voice_command_block(rt, ctx, handle, payload, read36);
        if (result)
            goto done;
        voice_decode_read_data(rt, payload, output);
        uint8_t code = recomp_load8(rt, payload + 34) & 7;
        uint8_t previous = recomp_load8(rt, initial_status);
        recomp_store8(rt, handle + 0xc, code);
        if (!previous || !code) {
            recomp_store32(rt, handle + 8, 0);
            goto done;
        }
    }
    recomp_store32(rt, handle + 8, 4);
    result = voice_check_status(rt, ctx, handle, unit_status, status, 1, VOICE_ERR_RESULT);
    if (result)
        goto done;
    result = voice_command_block(rt, ctx, handle, payload, read2);
    if (!result) {
        recomp_store8(rt, handle + 0xc, recomp_load8(rt, payload) & 7);
        if (recomp_load8(rt, payload) & 7)
            result = VOICE_ERR_RESULT;
        else
            recomp_store32(rt, handle + 8, 0);
    }
done:
    mips_reg_sp(ctx) = sp;
    mips_reg_v0(ctx) = mips_s32(result);
}
