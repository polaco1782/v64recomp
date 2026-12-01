#define _POSIX_C_SOURCE 200809L
#include "runtime.h"
#include "runtime_debug.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#include <io.h>
#include <share.h>
#else
#include <unistd.h>
#endif

enum {
    PAK_SIZE = 32768,
    PAK_BLOCK_SIZE = 32,
    JOYBUS_PACKET_SIZE = 64,
    PFS_ERR_NOPACK = 1,
    PFS_ERR_NEW_PACK = 2,
    PFS_ERR_INCONSISTENT = 3,
    PFS_ERR_CONTRFAIL = 4,
    PFS_ERR_INVALID = 5,
    PFS_ERR_ID_FATAL = 10,
    PFS_ERR_DEVICE = 11
};

typedef enum { SI_IDLE, SI_READ_PACKET, SI_WRITE_PACKET } RawSITransfer;

typedef struct ControllerPak {
    uint8_t bytes[PAK_SIZE], bank;
    char *path;
} ControllerPak;

struct RecompIO {
    RecompPad live[4], pending[4], result[4], query_result[4];
    bool initialized, published;
    uint8_t max_channels;
    uint32_t eeprom_size;
    uint32_t cont_init_queue, cont_init_messages;
    int32_t cont_init_queue_capacity;
    uint64_t si_transfer_ticks, si_deadline;
    uint64_t raw_eeprom_deadline;
    RawSITransfer raw_si;
    uint32_t raw_si_address;
    uint8_t raw_packet[JOYBUS_PACKET_SIZE], joybus_packet[JOYBUS_PACKET_SIZE];
    bool joybus_configured;
    uint8_t eeprom[2048];
    char *path;
    ControllerPak *paks[4];
    RecompIOStats stats;
};

static RecompIO *io(Runtime *rt) {
    if (!rt->io)
        recomp_fail("native controller/EEPROM services not initialized", 0);
    return rt->io;
}

static unsigned pak_u16(const uint8_t *p) {
    return (unsigned)p[0] * 256 + p[1];
}

static void pak_set_u16(uint8_t *p, unsigned value) {
    p[0] = (uint8_t)(value >> 8);
    p[1] = (uint8_t)value;
}

static void pak_id_checksum(const uint8_t *id, uint16_t *sum, uint16_t *inverse) {
    *sum = *inverse = 0;
    for (unsigned i = 0; i < 28; i += 2) {
        unsigned word = pak_u16(id + i);
        *sum += word;
        *inverse += (uint16_t)~word;
    }
}

static void pak_format(ControllerPak *pak, unsigned port) {
    uint8_t *id = pak->bytes + 32;
    /* A stable identity per port; the checksummed ID is mirrored four times. */
    id[7] = (uint8_t)(port + 1);
    pak_set_u16(id + 24, 1);
    id[26] = 1;
    uint16_t sum, inverse;
    pak_id_checksum(id, &sum, &inverse);
    pak_set_u16(id + 28, sum);
    pak_set_u16(id + 30, inverse);
    memcpy(pak->bytes + 96, id, 32);
    memcpy(pak->bytes + 128, id, 32);
    memcpy(pak->bytes + 192, id, 32);
    for (unsigned page = 5; page < 128; page++)
        pak_set_u16(pak->bytes + 256 + page * 2, 3);
    pak->bytes[257] = (123 * 3) & 255;
    memcpy(pak->bytes + 512, pak->bytes + 256, 256);
}

static bool pak_present(RecompIO *s, unsigned port) {
    return port < 4 && s->live[port].connected && s->paks[port];
}

static bool si_busy(const RecompIO *s) {
    return s->raw_si != SI_IDLE || s->stats.read_pending || s->stats.query_pending;
}

static void start_si(Runtime *rt, RecompIO *s, uint32_t address) {
    if (s->si_transfer_ticks) {
        uint64_t now = recomp_count64(rt);
        if (s->si_transfer_ticks > UINT64_MAX - now)
            recomp_fail("SI schedule exhausted", address);
        s->si_deadline = now + s->si_transfer_ticks;
    }
    s->published = false;
    memcpy(s->pending, s->live, sizeof(s->pending));
}

static bool save_pak_block(RecompIO *s, ControllerPak *pak, unsigned offset, const uint8_t *data) {
    uint8_t next[PAK_SIZE];
    memcpy(next, pak->bytes, sizeof(next));
    memcpy(next + offset, data, PAK_BLOCK_SIZE);
    if (!recomp_save_image(pak->path, next, sizeof(next))) {
        s->stats.persistence_failures++;
        return false;
    }
    memcpy(pak->bytes, next, sizeof(next));
    s->stats.pak_writes++;
    return true;
}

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

/* Joybus uses polynomial division over an aligned address (5 bits) or
 * a 32-byte block followed by a zero byte (8 bits). */
static unsigned pak_address_crc(unsigned address) {
    unsigned crc = 0;
    for (unsigned bit = 0x8000; bit; bit >>= 1)
        crc = ((crc << 1) | !!(address & bit)) ^ (crc & 0x10 ? 0x15 : 0);
    return crc & 31;
}

static uint8_t pak_data_crc(const uint8_t data[PAK_BLOCK_SIZE]) {
    uint8_t crc = 0;
    for (unsigned n = 0; n <= PAK_BLOCK_SIZE; n++) {
        unsigned v = n < PAK_BLOCK_SIZE ? data[n] : 0;
        for (unsigned bit = 0x80; bit; bit >>= 1)
            crc = (uint8_t)(((crc << 1) | !!(v & bit)) ^ (crc & 0x80 ? 0x85 : 0));
    }
    return crc;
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

static bool joybus_controller(RecompIO *s, unsigned port, unsigned tx, unsigned rx, const uint8_t *in, uint8_t *out) {
    const RecompPad *pad = &s->pending[port];
    ControllerPak *pak = s->paks[port];
    if (!pad->connected)
        return false;
    if (tx == 1 && rx == 3 && (in[0] == 0 || in[0] == 0xff)) {
        out[0] = 5;
        out[1] = 0;
        out[2] = pak ? 1 : 2;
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
    bool valid = pak && pak_address_crc(address) == (encoded & 31);
    if (!write) {
        memset(out, 0, PAK_BLOCK_SIZE);
        if (valid && address < PAK_SIZE && !pak->bank) {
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
    } else if (valid && address < PAK_SIZE && !pak->bank)
        valid = save_pak_block(s, pak, address, in + 3);
    out[0] = pak_data_crc(in + 3) ^ (valid ? 0 : 0xff);
    return true;
}

static bool joybus_eeprom(Runtime *rt, RecompIO *s, unsigned tx, unsigned rx, const uint8_t *in, uint8_t *out) {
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

/* This is an SDK service, not PIF firmware or a mapped register device.
 * The write installs a packet; the read queries the five supported channels.
 * Keeping the packet lets stock SDK polling issue consecutive reads. */
static void joybus_run(Runtime *rt, RecompIO *s) {
    unsigned end = JOYBUS_PACKET_SIZE - 1;
    uint8_t *p = s->joybus_packet;
    for (unsigned off = 0, channel = 0; off < end && channel < 5;) {
        unsigned type = p[off];
        if (type == 0xfe)
            break;
        if (type == 0xff) {
            off++;
            continue;
        }
        if (type == 0 || type == 0xfd) {
            off++;
            channel++;
            continue;
        }
        if (end - off < 2)
            break;
        unsigned tx = type & 63, rx = p[off + 1] & 63;
        if (!tx || !rx || tx + rx > end - off - 2) {
            p[off + 1] = (uint8_t)(rx | 0x40);
            break;
        }
        /* Tx's high bits mean skip/reset, not a command with side effects. */
        if (!(type & 0xc0)) {
            const uint8_t *in = p + off + 2;
            uint8_t *out = p + off + 2 + tx;
            bool ok =
                channel < 4 ? joybus_controller(s, channel, tx, rx, in, out) : joybus_eeprom(rt, s, tx, rx, in, out);
            p[off + 1] = (uint8_t)(rx | (ok ? 0 : 0x80));
        }
        off += 2 + tx + rx;
        channel++;
    }
}

// Start a 64-byte Joybus packet transfer between guest RAM and the serial interface.
void recomp_os_si_raw_start_dma(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    RecompIO *s = io(rt);
    unsigned direction = mips_reg_a0(ctx);
    if (si_busy(s) || direction > 1) {
        mips_reg_v0(ctx) = mips_s32(-1);
        return;
    }
    uint32_t addr = mips_reg_a1(ctx) & ~7u;
    uint32_t physical = direction ? recomp_ram_address(rt, addr, JOYBUS_PACKET_SIZE)
                                  : recomp_ram_address_write_slow(rt, addr, JOYBUS_PACKET_SIZE);
    s->raw_si_address = physical | UINT32_C(0x80000000);
    if (direction)
        for (unsigned n = 0; n < JOYBUS_PACKET_SIZE; n++)
            s->raw_packet[n] = (uint8_t)recomp_load8(rt, s->raw_si_address + n);
    start_si(rt, s, addr);
    s->raw_si = direction ? SI_WRITE_PACKET : SI_READ_PACKET;
    mips_reg_v0(ctx) = 0;
}

// Report whether a serial interface transfer is in progress.
void recomp_os_si_device_busy(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_v0(ctx) = mips_s32(si_busy(io(rt)));
}

static bool pak_filesystem_valid(const uint8_t *bytes) {
    const uint8_t *inode = bytes + 256;
    unsigned sum = 0;
    for (unsigned n = 10; n < 256; n++)
        sum += inode[n];
    if ((sum & 255) != inode[1] || memcmp(inode, bytes + 512, 256))
        return false;
    bool used[128] = {false};
    for (unsigned slot = 0; slot < 16; slot++) {
        const uint8_t *note = bytes + 768 + slot * 32;
        bool game = note[0] || note[1] || note[2] || note[3];
        bool company = note[4] || note[5];
        if (!game && !company)
            continue;
        if (!game || !company)
            return false;
        unsigned page = pak_u16(note + 6);
        do {
            if (page < 5 || page >= 128 || used[page])
                return false;
            used[page] = true;
            page = pak_u16(inode + page * 2);
        } while (page != 1);
    }
    for (unsigned page = 5; page < 128; page++)
        if (!used[page] && pak_u16(inode + page * 2) != 3)
            return false;
    return true;
}

static void poll_io(Runtime *rt) {
    RecompIO *s = io(rt);
    if (!si_busy(s))
        return;
    if (s->si_transfer_ticks && recomp_count64(rt) < s->si_deadline)
        return;
    if (!s->published) {
        if (s->raw_si == SI_WRITE_PACKET) {
            memcpy(s->joybus_packet, s->raw_packet, sizeof(s->joybus_packet));
            /* CIC/firmware commands are outside this SDK fallback. */
            s->joybus_configured = s->joybus_packet[63] == 1;
            if (s->joybus_configured)
                s->joybus_packet[63] = 0;
        } else if (s->raw_si == SI_READ_PACKET) {
            if (s->joybus_configured)
                joybus_run(rt, s);
            recomp_copy_to_ram(rt, s->raw_si_address, s->joybus_packet, sizeof(s->joybus_packet));
        } else
            memcpy(s->stats.query_pending ? s->query_result : s->result, s->pending, sizeof(s->result));
        s->published = true;
        if (s->stats.read_pending)
            s->stats.reads_completed++;
        else if (s->stats.query_pending)
            s->stats.queries_completed++;
    }
    if (recomp_event_post(rt, 5)) {
        s->stats.si_events++;
        s->stats.read_pending = false;
        s->stats.query_pending = false;
        s->raw_si = SI_IDLE;
    }
}

bool recomp_io_init(Runtime *rt, const RecompIOConfig *config) {
    if (rt->io || !rt->scheduler || !config || config->connected_mask > 15 || config->pak_mask > 15 ||
        (config->eeprom_size != 0 && config->eeprom_size != 512 && config->eeprom_size != 2048) ||
        (config->eeprom_path && (!config->eeprom_size || !*config->eeprom_path)) ||
        (config->cont_init_queue == 0 && (config->cont_init_messages || config->cont_init_queue_capacity)) ||
        (config->cont_init_queue != 0 && (!config->cont_init_messages || config->cont_init_queue_capacity <= 0)))
        return false;
    for (unsigned n = 0; n < 4; n++) {
        if (!config->pak_paths[n])
            continue;
        if (!(config->pak_mask & (1u << n)) || !*config->pak_paths[n] ||
            (config->eeprom_path && !strcmp(config->pak_paths[n], config->eeprom_path)))
            return false;
        for (unsigned j = 0; j < n; j++)
            if (config->pak_paths[j] && !strcmp(config->pak_paths[n], config->pak_paths[j]))
                return false;
    }
    RecompIO *s = calloc(1, sizeof(*s));
    if (!s)
        return false;
    s->max_channels = 4;
    s->si_transfer_ticks = config->si_transfer_ticks;
    s->cont_init_queue = config->cont_init_queue;
    s->cont_init_messages = config->cont_init_messages;
    s->cont_init_queue_capacity = config->cont_init_queue_capacity;
    s->eeprom_size = config->eeprom_size;
    memset(s->eeprom, 0xff, sizeof(s->eeprom));
    for (unsigned n = 0; n < 4; n++)
        s->live[n].connected = (config->connected_mask & (1u << n)) != 0;
    if (config->eeprom_path) {
        s->path = strdup(config->eeprom_path);
        if (!s->path) {
            free(s);
            return false;
        }
        FILE *file = fopen(s->path, "rb");
        if (file) {
            bool valid =
                fread(s->eeprom, 1, s->eeprom_size, file) == s->eeprom_size && fgetc(file) == EOF && !ferror(file);
            if (fclose(file))
                valid = false;
            RECOMP_LOG("save", "EEPROM load path=%s bytes=%" PRIu32 " result=%s", s->path, s->eeprom_size,
                       valid ? "ok" : "invalid image/read failure");
            if (!valid) {
                free(s->path);
                free(s);
                return false;
            }
        } else if (errno != ENOENT) {
            RECOMP_LOG("save", "EEPROM load path=%s failed: %s", s->path, strerror(errno));
            free(s->path);
            free(s);
            return false;
        } else
            RECOMP_LOG("save", "EEPROM new image path=%s bytes=%" PRIu32 " initial=0xff", s->path, s->eeprom_size);
    }
    RECOMP_LOG("input", "controller mask=0x%x EEPROM bytes=%" PRIu32 " storage=%s SI delay=%" PRIu64 " ticks",
               config->connected_mask, s->eeprom_size, s->path ? s->path : "memory", s->si_transfer_ticks);
    rt->io = s;
    rt->destroy_io = recomp_io_destroy;
    rt->poll_io = poll_io;
    for (unsigned n = 0; n < 4; n++) {
        if (!(config->pak_mask & (1u << n)))
            continue;
        ControllerPak *pak = s->paks[n] = calloc(1, sizeof(*pak));
        if (!pak) {
            recomp_io_destroy(rt);
            return false;
        }
        pak_format(pak, n);
        if (!config->pak_paths[n])
            continue;
        pak->path = strdup(config->pak_paths[n]);
        if (!pak->path) {
            recomp_io_destroy(rt);
            return false;
        }
        FILE *file = fopen(pak->path, "rb");
        bool valid;
        if (file) {
            valid = fread(pak->bytes, 1, PAK_SIZE, file) == PAK_SIZE && fgetc(file) == EOF && !ferror(file);
            if (fclose(file))
                valid = false;
        } else {
            valid = errno == ENOENT && recomp_save_image(pak->path, pak->bytes, PAK_SIZE);
        }
        RECOMP_LOG("save", "Controller Pak port=%u path=%s result=%s", n, pak->path,
                   valid ? "ok" : "load/create failed");
        if (!valid) {
            recomp_io_destroy(rt);
            return false;
        }
    }
    return true;
}

void recomp_io_destroy(Runtime *rt) {
    if (!rt->io)
        return;
    for (unsigned n = 0; n < 4; n++) {
        if (!rt->io->paks[n])
            continue;
        free(rt->io->paks[n]->path);
        free(rt->io->paks[n]);
    }
    free(rt->io->path);
    free(rt->io);
    rt->io = NULL;
    rt->destroy_io = NULL;
    rt->poll_io = NULL;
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
    io(rt)->live[port] = *pad;
    return true;
}

RecompIOStats recomp_io_stats(Runtime *rt) {
    return io(rt)->stats;
}

// Validate the Controller Pak ID and filesystem, then populate the guest filesystem handle.
void recomp_os_pfs_init_pak(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    RecompIO *s = io(rt);
    uint32_t pfs = mips_reg_a1(ctx), port = mips_reg_a2(ctx);
    if (port >= 4) {
        mips_reg_v0(ctx) = mips_s32(PFS_ERR_INVALID);
        return;
    }
    if (!pak_present(s, port)) {
        mips_reg_v0(ctx) = mips_s32(PFS_ERR_NOPACK);
        return;
    }
    recomp_ram_address(rt, mips_reg_a0(ctx), RECOMP_QUEUE_BYTES);
    recomp_ram_address(rt, pfs, 0x68);
    recomp_store(rt, pfs, 0, 4);
    recomp_store(rt, pfs + 4, mips_reg_a0(ctx), 4);
    recomp_store(rt, pfs + 8, port, 4);
    ControllerPak *pak = s->paks[port];
    const uint8_t *id = pak->bytes + 32;
    uint16_t sum, inverse;
    pak_id_checksum(id, &sum, &inverse);
    if (sum != pak_u16(id + 28) || inverse != pak_u16(id + 30)) {
        recomp_store(rt, pfs, 4, 4); /* PFS_ID_BROKEN; preserve the on-disk image. */
        mips_reg_v0(ctx) = mips_s32(PFS_ERR_ID_FATAL);
        return;
    }
    if (!(pak_u16(id + 24) & 1) || id[26] != 1) {
        mips_reg_v0(ctx) = mips_s32(PFS_ERR_DEVICE);
        return;
    }
    /* Report damaged filesystems without silently repairing or discarding saves. */
    if (!pak_filesystem_valid(pak->bytes)) {
        mips_reg_v0(ctx) = mips_s32(PFS_ERR_INCONSISTENT);
        return;
    }
    recomp_copy_to_ram(rt, pfs + 12, id, 32);
    recomp_copy_to_ram(rt, pfs + 44, pak->bytes + 224, 32);
    recomp_store(rt, pfs + 0x4c, id[27], 4);
    recomp_store(rt, pfs + 0x50, 16, 4);
    recomp_store(rt, pfs + 0x54, 8, 4);
    recomp_store(rt, pfs + 0x58, 16, 4);
    recomp_store(rt, pfs + 0x5c, 24, 4);
    recomp_store(rt, pfs + 0x60, 5, 4);
    recomp_store(rt, pfs + 0x64, 1, 1);
    recomp_store(rt, pfs + 0x65, 0, 1);
    pak->bank = 0;
    recomp_store(rt, pfs, 1, 4); /* PFS_INITIALIZED */
    RECOMP_LOG("save", "Controller Pak init port=%" PRIu32 " result=ok storage=%s", port,
               pak->path ? pak->path : "memory");
    mips_reg_v0(ctx) = 0;
}

// Write a bitmask identifying controller ports with a Controller Pak attached.
void recomp_os_pfs_is_plug(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    RecompIO *s = io(rt);
    uint8_t mask = 0;
    for (unsigned n = 0; n < 4; n++)
        if (pak_present(s, n))
            mask |= (uint8_t)(1u << n);
    recomp_store(rt, mips_reg_a1(ctx), mask, 1);
    mips_reg_v0(ctx) = 0;
}

// Return the Controller Pak presence or error status for one port.
void recomp_os_pfs_get_status(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    unsigned port = mips_reg_a1(ctx);
    mips_reg_v0(ctx) = mips_s32(port >= 4 ? PFS_ERR_INVALID : pak_present(io(rt), port) ? 0 : PFS_ERR_NOPACK);
}

// Return the 16-bit sum of the bytes in a guest buffer.
void recomp_os_sumcalc(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t address = mips_reg_a0(ctx);
    int32_t length = (int32_t)mips_i32(mips_reg_a1(ctx));
    uint16_t sum = 0;
    for (int32_t i = 0; i < length; i++)
        sum += recomp_load8(rt, address++);
    mips_reg_v0(ctx) = mips_s32(sum);
}

// Compute the two Pak ID checksums by summing its words and their bitwise complements.
void recomp_os_id_checksum(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t id = mips_reg_a0(ctx), sum = mips_reg_a1(ctx), inverse = mips_reg_a2(ctx);
    /* The SDK updates both guest halfwords on each iteration. The caller can
     * place them in the same buffer as the input. */
    recomp_store16(rt, inverse, 0);
    recomp_store16(rt, sum, 0);
    for (unsigned i = 0; i < 28; i += 2) {
        uint16_t word = recomp_load16(rt, id + i);
        recomp_store16(rt, sum, recomp_load16(rt, sum) + word);
        recomp_store16(rt, inverse, recomp_load16(rt, inverse) + (uint16_t)~word);
    }
    mips_reg_v0(ctx) = 0;
}

static int32_t pak_transfer_status(Runtime *rt, uint32_t queue, unsigned port) {
    if (port >= 4)
        return PFS_ERR_INVALID;
    if (!pak_present(io(rt), port))
        return PFS_ERR_NOPACK;
    recomp_ram_address(rt, queue, RECOMP_QUEUE_BYTES);
    return 0;
}

static int32_t select_pak_bank(Runtime *rt, uint32_t pfs, uint8_t bank) {
    uint32_t queue = recomp_load32(rt, pfs + 4);
    unsigned port = recomp_load32(rt, pfs + 8);
    int32_t status = pak_transfer_status(rt, queue, port);
    if (status == 0)
        io(rt)->paks[port]->bank = bank;
    return status;
}

// Select the Controller Pak bank recorded in the guest filesystem handle.
void recomp_os_pfs_select_current_bank(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t pfs = mips_reg_a0(ctx);
    mips_reg_v0(ctx) = mips_s32(select_pak_bank(rt, pfs, recomp_load8(rt, pfs + 0x65)));
}

// Select the requested Controller Pak bank and record it in the guest handle on success.
void recomp_os_pfs_select_bank(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t pfs = mips_reg_a0(ctx);
    uint8_t bank = (uint8_t)mips_reg_a1(ctx);
    int32_t status = select_pak_bank(rt, pfs, bank);
    if (status == 0)
        recomp_store8(rt, pfs + 0x65, bank);
    mips_reg_v0(ctx) = mips_s32(status);
}

static int32_t pak_block_status(Runtime *rt, uint32_t queue, unsigned port, unsigned block, uint32_t address) {
    int32_t status = pak_transfer_status(rt, queue, port);
    if (status)
        return status;
    if (block > PAK_SIZE / PAK_BLOCK_SIZE)
        return PFS_ERR_INVALID;
    recomp_ram_address(rt, address, PAK_BLOCK_SIZE);
    if (block < PAK_SIZE / PAK_BLOCK_SIZE && io(rt)->paks[port]->bank)
        return PFS_ERR_DEVICE;
    return 0;
}

static int32_t read_pak_block(Runtime *rt, uint32_t queue, unsigned port, unsigned block, uint32_t address) {
    int32_t status = pak_block_status(rt, queue, port, block, address);
    if (status)
        return status;
    RecompIO *s = io(rt);
    ControllerPak *pak = s->paks[port];
    if (block == PAK_SIZE / PAK_BLOCK_SIZE) {
        for (unsigned n = 0; n < PAK_BLOCK_SIZE; n++)
            recomp_store8(rt, address + n, pak->bank);
    } else {
        recomp_copy_to_ram(rt, address, pak->bytes + block * PAK_BLOCK_SIZE, PAK_BLOCK_SIZE);
        s->stats.pak_reads++;
    }
    return 0;
}

// Read a Controller Pak block or its bank register into guest memory.
void recomp_os_cont_ram_read(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_v0(ctx) =
        mips_s32(read_pak_block(rt, mips_reg_a0(ctx), mips_reg_a1(ctx), (uint16_t)mips_reg_a2(ctx), mips_reg_a3(ctx)));
}

// Write a Controller Pak block or bank register, honoring the force flag for protected blocks.
void recomp_os_cont_ram_write(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    unsigned port = mips_reg_a1(ctx), block = (uint16_t)mips_reg_a2(ctx);
    uint32_t address = mips_reg_a3(ctx);
    int32_t status = pak_block_status(rt, mips_reg_a0(ctx), port, block, address);
    if (status) {
        mips_reg_v0(ctx) = mips_s32(status);
        return;
    }
    RecompIO *s = io(rt);
    ControllerPak *pak = s->paks[port];
    if (block == PAK_SIZE / PAK_BLOCK_SIZE) {
        pak->bank = recomp_load8(rt, address);
    } else {
        int force = (int32_t)recomp_load32(rt, (uint32_t)mips_reg_sp(ctx) + 16);
        if (force == 1 || block == 0 || block >= 7) {
            uint8_t data[PAK_BLOCK_SIZE];
            for (unsigned n = 0; n < PAK_BLOCK_SIZE; n++)
                data[n] = recomp_load8(rt, address + n);
            if (!save_pak_block(s, pak, block * PAK_BLOCK_SIZE, data))
                status = PFS_ERR_CONTRFAIL;
        }
    }
    mips_reg_v0(ctx) = mips_s32(status);
}

static int32_t check_pak_id(Runtime *rt, uint32_t pfs, uint32_t scratch) {
    if (recomp_load8(rt, pfs + 0x65)) {
        /* These SDKs clear activebank even when selecting bank zero fails. */
        recomp_store8(rt, pfs + 0x65, 0);
        int32_t status = select_pak_bank(rt, pfs, 0);
        if (status)
            return status;
    }
    uint32_t queue = recomp_load32(rt, pfs + 4), port = recomp_load32(rt, pfs + 8);
    int32_t status = read_pak_block(rt, queue, port, 1, scratch);
    if (status == PFS_ERR_NEW_PACK)
        status = read_pak_block(rt, queue, port, 1, scratch);
    if (status)
        return status;
    for (unsigned n = 0; n < PAK_BLOCK_SIZE; n++)
        if (recomp_load8(rt, pfs + 12 + n) != recomp_load8(rt, scratch + n))
            return PFS_ERR_NEW_PACK;
    return 0;
}

void recomp_os_check_id(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_v0(ctx) = mips_s32(check_pak_id(rt, mips_reg_a0(ctx), (uint32_t)mips_reg_sp(ctx) - 0x28));
}

void recomp_os_check_id_unoptimized(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t pfs = mips_reg_a0(ctx), stack = (uint32_t)mips_reg_sp(ctx);
    recomp_store32(rt, stack, pfs);
    mips_reg_v0(ctx) = mips_s32(check_pak_id(rt, pfs, stack - 0x24));
}

// Set the number of controller channels to poll, capped at four.
void recomp_os_cont_set_ch(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    unsigned channels = (uint8_t)mips_reg_a0(ctx);
    io(rt)->max_channels = channels > 4 ? 4 : (uint8_t)channels;
    mips_reg_v0(ctx) = 0;
}

// Set up the guest motor handle and report the accessory error for a system without Rumble Pak support.
void recomp_os_motor_init(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    (void)io(rt);
    uint32_t pfs = mips_reg_a1(ctx), channel = mips_reg_a2(ctx);
    if (channel >= 4) {
        mips_reg_v0(ctx) = 5;
        return;
    } /* PFS_ERR_INVALID */
    recomp_ram_address(rt, pfs, 0x68);
    recomp_store(rt, pfs, 0, 4);
    recomp_store(rt, pfs + 4, mips_reg_a0(ctx), 4);
    recomp_store(rt, pfs + 8, channel, 4);
    recomp_store(rt, pfs + 0x65, 0x80, 1);
    mips_reg_v0(ctx) = mips_s32(pak_present(io(rt), channel) ? PFS_ERR_DEVICE : PFS_ERR_NOPACK);
}

// Return PFS_ERR_INVALID because the runtime cannot initialize a Rumble Pak motor.
void recomp_os_motor_start(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    (void)io(rt);
    mips_reg_v0(ctx) = 5; /* PFS_ERR_INVALID: osMotorInit could not initialize a Pak. */
}

// Return PFS_ERR_INVALID for a stop request on the uninitialized Rumble Pak motor.
void recomp_os_motor_stop(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    (void)io(rt);
    mips_reg_v0(ctx) = 5;
}

// On first use, initialize controller polling and report connected ports and accessory status.
void recomp_os_cont_init(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    RecompIO *s = io(rt);
    if (s->initialized) {
        mips_reg_v0(ctx) = 0;
        return;
    }
    uint32_t pattern = mips_reg_a1(ctx), status = mips_reg_a2(ctx);
    uint8_t mask = 0;
    recomp_ram_address(rt, mips_reg_a0(ctx), RECOMP_QUEUE_BYTES);
    recomp_ram_address(rt, pattern, 1);
    recomp_ram_address(rt, status, 16);
    for (unsigned n = 0; n < 4; n++) {
        bool connected = s->live[n].connected;
        if (connected)
            mask |= (uint8_t)(1u << n);
        recomp_store(rt, status + n * 4, connected ? 5 : 0, 2);
        recomp_store(rt, status + n * 4 + 2, pak_present(s, n) ? 1 : 0, 1);
        recomp_store(rt, status + n * 4 + 3, connected ? 0 : 8, 1);
    }
    recomp_store(rt, pattern, mask, 1);
    s->initialized = true;
    if (s->cont_init_queue)
        recomp_queue_create(rt, s->cont_init_queue, s->cont_init_messages, s->cont_init_queue_capacity);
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
        recomp_ram_address(rt, status, s->max_channels * 4);
    for (unsigned n = 0; n < s->max_channels; n++) {
        bool connected = s->live[n].connected;
        recomp_store(rt, status + n * 4 + 3, connected ? 0 : 8, 1);
        if (connected) {
            recomp_store(rt, status + n * 4, 5, 2);
            recomp_store(rt, status + n * 4 + 2, pak_present(s, n) ? 1 : 0, 1);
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
    start_si(rt, s, ctx->pc);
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
        recomp_ram_address(rt, pads, s->max_channels * 6);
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
    start_si(rt, s, ctx->pc);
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
        recomp_ram_address(rt, status, s->max_channels * 4);
    const RecompPad *pads = s->stats.queries_completed ? s->query_result : s->live;
    for (unsigned n = 0; n < s->max_channels; n++) {
        recomp_store(rt, status + n * 4, pads[n].connected ? 5 : 0, 2);
        recomp_store(rt, status + n * 4 + 2, pads[n].connected && s->paks[n] ? 1 : 0, 1);
        recomp_store(rt, status + n * 4 + 3, pads[n].connected ? 0 : 8, 1);
    }
}

// Return the EEPROM type code for the configured 4-Kbit or 16-Kbit device, or zero if absent.
void recomp_os_eeprom_probe(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    RecompIO *s = io(rt);
    recomp_ram_address(rt, mips_reg_a0(ctx), RECOMP_QUEUE_BYTES);
    mips_reg_v0(ctx) = mips_s32(s->eeprom_size == 2048 ? 2 : s->eeprom_size == 512 ? 1 : 0);
    RECOMP_LOG("save", "EEPROM probe bytes=%" PRIu32 " result=%" PRId32, s->eeprom_size, (int32_t)mips_reg_v0(ctx));
}

bool recomp_save_image(const char *path, const uint8_t *bytes, size_t size) {
    if (!path)
        return true;
    size_t length = strlen(path) + 16;
    char *temp = malloc(length);
    if (!temp)
        return false;
    snprintf(temp, length, "%s.tmp.XXXXXX", path);
#ifdef _WIN32
    wchar_t *destination = recomp_wide_path(path);
    wchar_t *temporary = NULL;
    int fd = -1;
    /* Exclusive creation prevents concurrent saves from sharing a temporary. */
    static _Thread_local unsigned sequence;
    for (unsigned attempt = 0; attempt < 100; attempt++) {
        snprintf(temp, length, "%s.%08x.tmp", path, (unsigned)GetCurrentThreadId() ^ ++sequence);
        free(temporary);
        temporary = recomp_wide_path(temp);
        if (!temporary || !destination)
            break;
        if (!_wsopen_s(&fd, temporary, _O_WRONLY | _O_CREAT | _O_EXCL | _O_BINARY, _SH_DENYRW, _S_IREAD | _S_IWRITE))
            break;
        if (errno != EEXIST)
            break;
    }
    bool okay = fd >= 0;
    if (okay) {
        size_t written = 0;
        while (written < size) {
            int count = _write(fd, bytes + written, (unsigned)(size - written));
            if (count < 0 && errno == EINTR)
                continue;
            if (count <= 0) {
                okay = false;
                break;
            }
            written += (size_t)count;
        }
        if (okay && _commit(fd))
            okay = false;
        if (_close(fd))
            okay = false;
        if (okay && !MoveFileExW(temporary, destination, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
            okay = false;
    }
    if (!okay && fd >= 0)
        _wunlink(temporary);
    free(temporary);
    free(destination);
#else
    int fd = mkstemp(temp);
    bool okay = fd >= 0;
    if (okay) {
        size_t written = 0;
        while (written < size) {
            ssize_t count = write(fd, bytes + written, size - written);
            if (count < 0 && errno == EINTR)
                continue;
            if (count <= 0) {
                okay = false;
                break;
            }
            written += (size_t)count;
        }
        if (okay && fsync(fd))
            okay = false;
        if (close(fd))
            okay = false;
        if (okay && rename(temp, path))
            okay = false;
    }
    if (!okay && fd >= 0)
        unlink(temp);
#endif
    RECOMP_LOG("save", "save persist path=%s bytes=%zu result=%s", path, size, okay ? "ok" : "failed");
    free(temp);
    return okay;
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
    recomp_ram_address(rt, address, count);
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
