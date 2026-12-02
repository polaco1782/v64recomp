#define _POSIX_C_SOURCE 200809L
#include "pak_internal.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void recomp_si_begin(Runtime *rt, RecompIO *s, uint32_t address) {
    if (s->si_transfer_ticks) {
        uint64_t now = recomp_count64(rt);
        if (s->si_transfer_ticks > UINT64_MAX - now)
            recomp_fail("SI schedule exhausted", address);
        s->si_deadline = now + s->si_transfer_ticks;
    }
    s->published = false;
    memcpy(s->pending, s->live, sizeof(s->pending));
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
            bool ok = channel < 4 ? recomp_joybus_controller(rt, s, channel, tx, rx, in, out)
                                  : recomp_joybus_eeprom(rt, s, tx, rx, in, out);
            p[off + 1] = (uint8_t)(rx | (ok ? 0 : 0x80));
        }
        off += 2 + tx + rx;
        channel++;
    }
}

static void joybus_run_eeprom(Runtime *rt, RecompIO *s) {
    uint8_t *p = s->joybus_packet;
    unsigned offset = p[4] == 0xff ? 5 : 4;
    unsigned tx = p[offset], rx = p[offset + 1] & 63;
    unsigned command = p[offset + 2];
    bool known_status = offset == 5 && command == 0 && tx == 1 && rx == 3;
    bool known_read = offset == 4 && command == 4 && tx == 2 && rx == 8;
    bool known_write = offset == 4 && command == 5 && tx == 10 && rx == 1;
    if (p[0] || p[1] || p[2] || p[3] || !(known_status || known_read || known_write)) {
        joybus_run(rt, s);
        return;
    }
    bool ok = recomp_joybus_eeprom(rt, s, tx, rx, p + offset + 2, p + offset + 2 + tx);
    p[offset + 1] = (uint8_t)(rx | (ok ? 0 : 0x80));
}

int32_t recomp_si_start_packet(Runtime *rt, uint32_t addr, RawSITransfer transfer) {
    RecompIO *s = io(rt);
    if (si_busy(s))
        return -1;
    bool write = transfer == SI_WRITE_PACKET;
    uint32_t physical = recomp_dma_address(rt, addr, 1, !write) & ~7u;
    s->raw_si_address = recomp_physical_address(rt, physical, JOYBUS_PACKET_SIZE);
    if (write)
        recomp_copy_from_physical(rt, s->raw_packet, s->raw_si_address, JOYBUS_PACKET_SIZE);
    recomp_si_begin(rt, s, addr);
    s->raw_si = transfer;
    return 0;
}

// Start a 64-byte Joybus packet transfer between guest RAM and the serial interface.
void recomp_os_si_raw_start_dma(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    unsigned direction = mips_reg_a0(ctx);
    int32_t status =
        direction > 1 ? -1 : recomp_si_start_packet(rt, mips_reg_a1(ctx), direction ? SI_WRITE_PACKET : SI_READ_PACKET);
    mips_reg_v0(ctx) = mips_s32(status);
}

// Report whether a serial interface transfer is in progress.
void recomp_os_si_device_busy(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_v0(ctx) = mips_s32(si_busy(io(rt)));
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
        } else if (s->raw_si != SI_IDLE) {
            if (s->joybus_configured) {
                if (s->raw_si == SI_READ_EEPROM)
                    joybus_run_eeprom(rt, s);
                else
                    joybus_run(rt, s);
            }
            recomp_copy_to_physical(rt, s->raw_si_address, s->joybus_packet, sizeof(s->joybus_packet));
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
        recomp_pak_format(pak, n);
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
        recomp_input_set_rumble(rt, n, NULL);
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

RecompIOStats recomp_io_stats(Runtime *rt) {
    return io(rt)->stats;
}
