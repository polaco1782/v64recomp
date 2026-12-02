#include "io_internal.h"

#include <string.h>

static bool save_eeprom_bytes(RecompIO *s, unsigned offset, const uint8_t *data, unsigned count) {
    uint8_t next[sizeof(s->eeprom)];
    memcpy(next, s->eeprom, s->eeprom_size);
    memcpy(next + offset, data, count);
    if (!recomp_save_image(s->path, next, s->eeprom_size)) {
        s->stats.persistence_failures++;
        return false;
    }
    memcpy(s->eeprom, next, s->eeprom_size);
    s->stats.eeprom_writes++;
    return true;
}

bool recomp_joybus_eeprom(Runtime *rt, RecompIO *s, unsigned tx, unsigned rx, const uint8_t *in, uint8_t *out) {
    if (!s->eeprom_size)
        return false;
    uint64_t now = recomp_count64(rt);
    bool busy = now < s->raw_eeprom_deadline;
    if (tx == 1 && rx == 3 && (in[0] == 0 || in[0] == 0xff)) {
        out[0] = 0;
        out[1] = s->eeprom_size == 2048 ? 0xc0 : 0x80;
        out[2] = busy ? 0x80 : 0;
        return true;
    }
    if (tx < 2 || in[1] * 8u >= s->eeprom_size)
        return false;
    unsigned offset = in[1] * 8u;
    if (tx == 2 && rx == 8 && in[0] == 4) {
        if (busy)
            memset(out, 0xff, 8);
        else {
            memcpy(out, s->eeprom + offset, 8);
            s->stats.eeprom_reads++;
        }
        return true;
    }
    if (tx == 10 && rx == 1 && in[0] == 5) {
        out[0] = 0x80;
        if (!busy && save_eeprom_bytes(s, offset, in + 2, 8)) {
            out[0] = 0;
            uint64_t delay = recomp_clock_frequency(rt) / 500 * 3;
            s->raw_eeprom_deadline = delay > UINT64_MAX - now ? UINT64_MAX : now + delay;
        }
        return true;
    }
    return false;
}

// Return the EEPROM type code for the configured 4-Kbit or 16-Kbit device, or zero if absent.
void recomp_os_eeprom_probe(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    RecompIO *s = io(rt);
    recomp_ram_address(rt, mips_reg_a0(ctx), RECOMP_QUEUE_BYTES);
    mips_reg_v0(ctx) = mips_s32(s->eeprom_size == 2048 ? 2 : s->eeprom_size == 512 ? 1 : 0);
    RECOMP_LOG("save", "EEPROM probe bytes=%" PRIu32 " result=%" PRId32, s->eeprom_size, (int32_t)mips_reg_v0(ctx));
}

static void transfer_eeprom(Runtime *rt, MipsContext *ctx, bool write_data, uint32_t count) {
    RecompIO *s = io(rt);
    recomp_ram_address(rt, mips_reg_a0(ctx), RECOMP_QUEUE_BYTES);
    uint32_t block = (uint8_t)mips_reg_a1(ctx), address = mips_reg_a2(ctx);
    RECOMP_LOG("save",
               "EEPROM %s block=%" PRIu32 " offset=0x%04" PRIx32 " ram=0x%08" PRIx32 " bytes=%" PRIu32 " path=%s",
               write_data ? "write" : "read", block, block * 8, address, count, s->path ? s->path : "memory");
    if (!s->eeprom_size || si_busy(s)) {
        RECOMP_LOG("save", "EEPROM transfer rejected: absent device or SI busy result=8");
        mips_reg_v0(ctx) = 8;
        return;
    }
    if (count % 8 || block * 8 > s->eeprom_size || count > s->eeprom_size - block * 8) {
        RECOMP_LOG("save", "EEPROM transfer rejected: invalid range/alignment result=-1");
        mips_reg_v0(ctx) = mips_s32(-1);
        return;
    }
    if (!count) {
        mips_reg_v0(ctx) = 0;
        return;
    }
    if (write_data) {
        uint8_t data[sizeof(s->eeprom)];
        for (uint32_t n = 0; n < count; n++)
            data[n] = recomp_load8(rt, address + n);
        if (!save_eeprom_bytes(s, block * 8, data, count)) {
            RECOMP_LOG("save", "EEPROM write failed: persistence failure result=-1");
            mips_reg_v0(ctx) = mips_s32(-1);
            return;
        }
    } else {
        recomp_copy_to_ram(rt, address, s->eeprom + block * 8, count);
        s->stats.eeprom_reads++;
    }
    /* These blocking SDK calls consume their internal SI/timer notifications. */
    mips_reg_v0(ctx) = 0;
    RECOMP_LOG("save", "EEPROM %s complete result=0", write_data ? "write" : "read");
}

// Read consecutive eight-byte EEPROM blocks into the guest buffer.
void recomp_os_eeprom_long_read(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    transfer_eeprom(rt, ctx, false, mips_reg_a3(ctx));
}

// Write consecutive eight-byte EEPROM blocks from the guest buffer to the configured save.
void recomp_os_eeprom_long_write(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    transfer_eeprom(rt, ctx, true, mips_reg_a3(ctx));
}

// Read one eight-byte EEPROM block into guest RAM.
void recomp_os_eeprom_read(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    transfer_eeprom(rt, ctx, false, 8);
}

// Write one eight-byte block from guest RAM to the configured EEPROM save.
void recomp_os_eeprom_write(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    transfer_eeprom(rt, ctx, true, 8);
}

/* These SDK revisions share the SI semaphore and consume completion messages on the
 * caller's queue. Their checked packet and status helpers own the guest PIF layout. */
typedef enum { EEPROM_4K, EEPROM_DUAL } EepromProtocol;

static void receive_eeprom_message(Runtime *rt, MipsContext *ctx, uint32_t queue, RecompFunction receive) {
    mips_reg_a0(ctx) = mips_s32(queue);
    mips_reg_a1(ctx) = 0;
    mips_reg_a2(ctx) = RECOMP_MESG_BLOCK;
    receive(rt, ctx);
}

static void sdk_eeprom_status(Runtime *rt, MipsContext *ctx, uint32_t pif, uint32_t last_command,
                              RecompFunction receive, EepromProtocol protocol) {
    uint32_t queue = mips_reg_a0(ctx), info = mips_reg_a1(ctx);
    uint64_t sp = mips_reg_sp(ctx);
    mips_reg_sp(ctx) = mips_s32((uint32_t)sp - 0x30);
    static const uint8_t request[] = {0, 0, 0, 0, 0xff, 1, 3, 0, 0xff, 0xff, 0xff, 0xff, 0xfe};
    recomp_fill_ram(rt, pif, 0, JOYBUS_PACKET_SIZE);
    recomp_copy_to_ram(rt, pif, request, sizeof(request));
    recomp_store32(rt, pif + 60, 1);
    (void)recomp_si_start_packet(rt, pif, SI_WRITE_PACKET);
    receive_eeprom_message(rt, ctx, queue, receive);

    recomp_store8(rt, last_command, protocol == EEPROM_4K ? 5 : 0xfe);
    int32_t status = recomp_si_start_packet(rt, pif, SI_READ_EEPROM);
    receive_eeprom_message(rt, ctx, queue, receive);
    if (!status) {
        recomp_store32(rt, pif, 0);
        status = (recomp_load8(rt, pif + 6) & 0xc0) >> 4;
        uint16_t type = recomp_load8(rt, pif + 8) | ((uint16_t)recomp_load8(rt, pif + 9) << 8);
        uint8_t device_status = recomp_load8(rt, pif + 10);
        recomp_store8(rt, info + 3, (uint8_t)status);
        recomp_store16(rt, info, type);
        recomp_store8(rt, info + 2, device_status);
    }
    mips_reg_sp(ctx) = sp;
    mips_reg_v0(ctx) = mips_s32(status);
}

// Query the 4-Kbit SDK's EEPROM status and consume its SI completions.
void recomp_os_eeprom_status_4k(Runtime *rt, MipsContext *ctx, uint32_t pif, uint32_t last_command,
                                RecompFunction receive) {
    RECOMP_TRACE_OS(rt, ctx);
    sdk_eeprom_status(rt, ctx, pif, last_command, receive, EEPROM_4K);
}

// Query the dual-capacity SDK's EEPROM status and consume its SI completions.
void recomp_os_eeprom_status_dual(Runtime *rt, MipsContext *ctx, uint32_t pif, uint32_t last_command,
                                  RecompFunction receive) {
    RECOMP_TRACE_OS(rt, ctx);
    sdk_eeprom_status(rt, ctx, pif, last_command, receive, EEPROM_DUAL);
}

typedef enum { EEPROM_PACKET_4K, EEPROM_PACKET_STACK_16, EEPROM_PACKET_STACK_24 } EepromPacketLayout;

static void pack_eeprom_transfer(Runtime *rt, MipsContext *ctx, uint32_t pif, EepromPacketLayout layout, bool write) {
    uint32_t stack = mips_reg_sp(ctx), scratch = stack - 0x10, data = mips_reg_a1(ctx);
    uint8_t block = (uint8_t)mips_reg_a0(ctx);
    if (layout == EEPROM_PACKET_4K) {
        for (unsigned offset = 0; offset < 60; offset += 4)
            recomp_store32(rt, pif + offset, 0xff);
    } else if (layout == EEPROM_PACKET_STACK_24) {
        recomp_store32(rt, stack, mips_reg_a0(ctx));
    }
    recomp_store32(rt, pif + 60, 1);
    uint32_t header = write ? UINT32_C(0x0a010500) : UINT32_C(0x02080400);
    recomp_store32(rt, scratch, header | block);
    if (write) {
        /* SDK source reads can overlap the PIF buffer or the outgoing stack. */
        for (unsigned i = 0; i < 8; ++i)
            recomp_store8(rt, scratch + 4 + i, recomp_load8(rt, data + i));
        mips_reg_a1(ctx) = mips_s32(data + 8);
    } else if (layout == EEPROM_PACKET_4K) {
        recomp_fill_ram(rt, scratch + 4, 0, 8);
    }
    /* The dual-capacity SDKs copy the existing response bytes from their stack. */
    recomp_store32(rt, pif, 0);
    recomp_copy_ram(rt, pif + 4, scratch, 12, false);
    recomp_store8(rt, pif + 16, 0xfe);

    switch (layout) {
        case EEPROM_PACKET_4K:
            recomp_store32(rt, stack - 0x14, 4);
            recomp_store32(rt, stack - 4, pif + 16);
            mips_reg_a0(ctx) = block;
            break;
        case EEPROM_PACKET_STACK_16:
            mips_reg_a0(ctx) = mips_s32(recomp_load32(rt, scratch + 8));
            mips_reg_a2(ctx) = mips_s32(pif + 4);
            if (write)
                mips_reg_a3(ctx) = mips_s32(stack - 4);
            mips_reg_v0(ctx) = 0xfe;
            break;
        case EEPROM_PACKET_STACK_24:
            if (write) {
                mips_reg_a2(ctx) = mips_s32(stack - 8);
                mips_reg_a3(ctx) = mips_s32(pif);
            }
            mips_reg_v0(ctx) = mips_s32(pif + 16);
            break;
    }
}

// Build the early EEPROM read packet with an empty response area.
void recomp_os_eeprom_pack_read_4k(Runtime *rt, MipsContext *ctx, uint32_t pif) {
    RECOMP_TRACE_OS(rt, ctx);
    pack_eeprom_transfer(rt, ctx, pif, EEPROM_PACKET_4K, false);
}

// Build the early EEPROM write packet after initializing the linked PIF buffer.
void recomp_os_eeprom_pack_write_4k(Runtime *rt, MipsContext *ctx, uint32_t pif) {
    RECOMP_TRACE_OS(rt, ctx);
    pack_eeprom_transfer(rt, ctx, pif, EEPROM_PACKET_4K, true);
}

// Build a dual-capacity EEPROM read packet from the 16-byte frame.
void recomp_os_eeprom_pack_read_stack_16(Runtime *rt, MipsContext *ctx, uint32_t pif) {
    RECOMP_TRACE_OS(rt, ctx);
    pack_eeprom_transfer(rt, ctx, pif, EEPROM_PACKET_STACK_16, false);
}

// Build a dual-capacity EEPROM write packet using the 16-byte frame.
void recomp_os_eeprom_pack_write_stack_16(Runtime *rt, MipsContext *ctx, uint32_t pif) {
    RECOMP_TRACE_OS(rt, ctx);
    pack_eeprom_transfer(rt, ctx, pif, EEPROM_PACKET_STACK_16, true);
}

// Build a dual-capacity EEPROM read packet using the 24-byte frame and argument spill.
void recomp_os_eeprom_pack_read_stack_24(Runtime *rt, MipsContext *ctx, uint32_t pif) {
    RECOMP_TRACE_OS(rt, ctx);
    pack_eeprom_transfer(rt, ctx, pif, EEPROM_PACKET_STACK_24, false);
}

// Build a dual-capacity EEPROM write packet using the 24-byte frame and argument spill.
void recomp_os_eeprom_pack_write_stack_24(Runtime *rt, MipsContext *ctx, uint32_t pif) {
    RECOMP_TRACE_OS(rt, ctx);
    pack_eeprom_transfer(rt, ctx, pif, EEPROM_PACKET_STACK_24, true);
}

static void sdk_eeprom_block(Runtime *rt, MipsContext *ctx, uint32_t pif, uint32_t last_command, RecompFunction acquire,
                             RecompFunction status, RecompFunction pack, RecompFunction release,
                             EepromProtocol protocol) {
    uint32_t queue = mips_reg_a0(ctx), data = mips_reg_a2(ctx);
    uint8_t block = mips_reg_a1(ctx);
    if (protocol == EEPROM_4K && block > 64) {
        mips_reg_v0(ctx) = mips_s32(-1);
        return;
    }

    uint64_t sp = mips_reg_sp(ctx);
    mips_reg_sp(ctx) = mips_s32((uint32_t)sp - 0x50);
    uint32_t info = (uint32_t)mips_reg_sp(ctx) + 0x20;
    acquire(rt, ctx);
    mips_reg_a0(ctx) = queue;
    mips_reg_a1(ctx) = info;
    status(rt, ctx);
    int32_t result = mips_i32(mips_reg_v0(ctx));
    if (protocol == EEPROM_4K) {
        if (result || recomp_load16(rt, info) != 0x8000) {
            /* The early 4K SDK returns from this branch with the SI token held. */
            mips_reg_sp(ctx) = sp;
            mips_reg_v0(ctx) = 8;
            return;
        }
    } else if (!result) {
        unsigned type = recomp_load16(rt, info) & 0xc000;
        if (type == 0x8000 && block >= 64)
            result = -1;
        else if (type != 0x8000 && type != 0xc000)
            result = 8;
    }
    if (!result) {
        while (recomp_load8(rt, info + 2) & 0x80) {
            mips_reg_a0(ctx) = queue;
            mips_reg_a1(ctx) = info;
            status(rt, ctx);
        }
        mips_reg_a0(ctx) = block;
        mips_reg_a1(ctx) = data;
        pack(rt, ctx);
        uint8_t command = recomp_load8(rt, pif + 6);
        (void)recomp_si_start_packet(rt, pif, SI_WRITE_PACKET);
        recomp_queue_recv(rt, queue, 0, RECOMP_MESG_BLOCK);
        if (protocol == EEPROM_4K) {
            for (unsigned i = 0; i < 60; i += 4)
                recomp_store32(rt, pif + i, 0xff);
            recomp_store32(rt, pif + 60, 0);
        }
        (void)recomp_si_start_packet(rt, pif, SI_READ_EEPROM);
        recomp_store8(rt, last_command, command);
        recomp_queue_recv(rt, queue, 0, RECOMP_MESG_BLOCK);
        result = (recomp_load8(rt, pif + 5) & 0xc0) >> 4;
        if (!result && command == 4) {
            uint64_t response = recomp_load64(rt, pif + 8);
            for (unsigned i = 0; i < 8; i++)
                recomp_store8(rt, data + i, (uint8_t)(response >> (56 - i * 8)));
        }
    }
    release(rt, ctx);
    mips_reg_sp(ctx) = sp;
    mips_reg_v0(ctx) = mips_s32(result);
}

// Transfer one EEPROM block using the older 4-Kbit SI protocol.
void recomp_os_eeprom_4k_block(Runtime *rt, MipsContext *ctx, uint32_t pif, uint32_t last_command,
                               RecompFunction acquire, RecompFunction status, RecompFunction pack,
                               RecompFunction release) {
    RECOMP_TRACE_OS(rt, ctx);
    sdk_eeprom_block(rt, ctx, pif, last_command, acquire, status, pack, release, EEPROM_4K);
}

// Transfer one EEPROM block using the SDK's detected 4-Kbit or 16-Kbit capacity.
void recomp_os_eeprom_dual_block(Runtime *rt, MipsContext *ctx, uint32_t pif, uint32_t last_command,
                                 RecompFunction acquire, RecompFunction status, RecompFunction pack,
                                 RecompFunction release) {
    RECOMP_TRACE_OS(rt, ctx);
    sdk_eeprom_block(rt, ctx, pif, last_command, acquire, status, pack, release, EEPROM_DUAL);
}

static void sdk_eeprom_long(Runtime *rt, MipsContext *ctx, RecompFunction transfer, uint32_t timer, uint32_t queue,
                            uint32_t message, bool delay_write) {
    uint32_t si_queue = mips_reg_a0(ctx), data = mips_reg_a2(ctx);
    uint8_t block = mips_reg_a1(ctx);
    int32_t remaining = mips_i32(mips_reg_a3(ctx));
    mips_reg_v0(ctx) = 0;
    while (remaining > 0) {
        mips_reg_a0(ctx) = si_queue;
        mips_reg_a1(ctx) = block++;
        mips_reg_a2(ctx) = data;
        transfer(rt, ctx);
        if (mips_reg_v0(ctx))
            break;
        if (delay_write) {
            recomp_timer_set(rt, timer, UINT64_C(0x89544), 0, queue, message);
            recomp_queue_recv(rt, queue, 0, RECOMP_MESG_BLOCK);
        }
        data += 8;
        remaining -= 8;
    }
}

// Read complete EEPROM blocks until the requested byte count is covered.
void recomp_os_eeprom_sdk_long_read(Runtime *rt, MipsContext *ctx, RecompFunction transfer) {
    RECOMP_TRACE_OS(rt, ctx);
    sdk_eeprom_long(rt, ctx, transfer, 0, 0, 0, false);
}

// Write complete blocks and wait for the SDK timer after each successful write.
void recomp_os_eeprom_sdk_long_write(Runtime *rt, MipsContext *ctx, uint32_t timer, uint32_t queue, uint32_t message,
                                     RecompFunction transfer) {
    RECOMP_TRACE_OS(rt, ctx);
    sdk_eeprom_long(rt, ctx, transfer, timer, queue, message, true);
}
