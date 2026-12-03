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
    memcpy(s->pending, s->live, sizeof(s->pending));
}

/* Formatting selects the frame start for each channel. Later reads fetch the
 * counts and payload from those locations, even after individual CPU writes. */
static void configure_joybus(RecompIO *s) {
    const uint8_t *p = s->joybus_packet;
    unsigned end = JOYBUS_PACKET_SIZE - 1;
    memset(s->channel_offset, 0, sizeof(s->channel_offset));
    for (unsigned off = 0, channel = 0; off < end && channel < 5;) {
        unsigned type = p[off];
        if (type == 0xfe)
            break;
        if (type == 0xff || type == 0xfd || !type) {
            channel += type != 0xff;
            off++;
            continue;
        }
        if (end - off < 2)
            break;
        s->channel_offset[channel++] = (uint8_t)(off + 1);
        unsigned tx = type & 63, rx = p[off + 1] & 63;
        if (!tx || !rx || tx + rx > end - off - 2)
            break;
        off += 2 + tx + rx;
    }
}

static void joybus_run(Runtime *rt, RecompIO *s) {
    uint8_t *p = s->joybus_packet;
    for (unsigned channel = 0; channel < 5; channel++) {
        if (!s->channel_offset[channel])
            continue;
        unsigned off = s->channel_offset[channel] - 1;
        if (p[off] & 0xc0)
            continue;
        unsigned tx = p[off] & 63, rx = p[off + 1] & 63;
        if (!tx || !rx || tx + rx > JOYBUS_PACKET_SIZE - 1 - off - 2) {
            p[off + 1] = (uint8_t)(rx | 0x40);
            continue;
        }
        const uint8_t *in = p + off + 2;
        uint8_t *out = p + off + 2 + tx;
        bool ok = channel < 4 ? recomp_joybus_controller(rt, s, channel, tx, rx, in, out)
                              : recomp_joybus_eeprom(rt, s, tx, rx, in, out);
        p[off + 1] = (uint8_t)(rx | (ok ? 0 : 0x80));
    }
}

void recomp_si_end_boot(Runtime *rt) {
    if (rt->io && !rt->io->pif_boot_complete) {
        rt->io->joybus_packet[JOYBUS_PACKET_SIZE - 1] = 0;
        rt->io->pif_boot_complete = true;
    }
}

static void process_pif_write(Runtime *rt, RecompIO *s) {
    uint8_t *command = &s->joybus_packet[JOYBUS_PACKET_SIZE - 1];
    if (*command & 1) {
        configure_joybus(s);
        *command &= ~1u;
    }
    if (*command & 8)
        recomp_si_end_boot(rt);
}

static void complete_si(Runtime *rt, RecompIO *s) {
    if (!si_busy(s) || (s->si_transfer_ticks && recomp_count64(rt) < s->si_deadline))
        return;
    switch (s->raw_si) {
        case SI_WRITE_PACKET:
            memcpy(s->joybus_packet, s->raw_packet, sizeof(s->joybus_packet));
            process_pif_write(rt, s);
            break;
        case SI_WRITE_WORD:
            process_pif_write(rt, s);
            break;
        case SI_READ_PACKET:
            /* A CIC challenge uses the packet area independently of Joybus. */
            if (!(s->joybus_packet[JOYBUS_PACKET_SIZE - 1] & 2))
                joybus_run(rt, s);
            recomp_copy_to_physical(rt, s->raw_si_address, s->joybus_packet, sizeof(s->joybus_packet));
            break;
        case SI_IDLE:
            memcpy(s->stats.query_pending ? s->query_result : s->result, s->pending, sizeof(s->result));
            s->stats.reads_completed += s->stats.read_pending;
            s->stats.queries_completed += s->stats.query_pending;
            break;
    }
    s->stats.read_pending = false;
    s->stats.query_pending = false;
    s->raw_si = SI_IDLE;
    s->si_interrupt = true;
}

static void start_packet(Runtime *rt, RecompIO *s, RawSITransfer transfer) {
    s->raw_si_address = recomp_physical_address(rt, s->si_dram, JOYBUS_PACKET_SIZE);
    if (transfer == SI_WRITE_PACKET)
        recomp_copy_from_physical(rt, s->raw_packet, s->raw_si_address, JOYBUS_PACKET_SIZE);
    recomp_si_begin(rt, s, s->si_dram);
    s->raw_si = transfer;
}

static void poll_io(Runtime *rt) {
    RecompIO *s = io(rt);
    complete_si(rt, s);
    /* Acknowledge the SI line when the native SDK interrupt handler accepts it. */
    if (s->si_interrupt && recomp_scheduler_interrupt_enabled(rt, 0x00020400) && recomp_event_post(rt, 5)) {
        s->si_interrupt = false;
        s->stats.si_events++;
    }
}

uint32_t recomp_si_read_word(Runtime *rt, uint32_t bus) {
    RecompIO *s = io(rt);
    complete_si(rt, s);
    if (!(bus & 3) && bus >= RECOMP_PIF_RAM && bus < RECOMP_PIF_RAM + JOYBUS_PACKET_SIZE) {
        const uint8_t *word = s->joybus_packet + (bus - RECOMP_PIF_RAM);
        return (uint32_t)word[0] << 24 | (uint32_t)word[1] << 16 | (uint32_t)word[2] << 8 | word[3];
    }
    switch (bus) {
        case RECOMP_SI_DRAM_ADDR:
            return s->si_dram;
        case RECOMP_SI_PIF_RD64B:
            return s->si_pif_read;
        case RECOMP_SI_PIF_WR64B:
            return s->si_pif_write;
        case RECOMP_SI_STATUS:
            return (uint32_t)si_busy(s) | (s->raw_si == SI_WRITE_WORD ? 2u : 0) | (s->si_dma_error ? 8u : 0) |
                   (s->si_interrupt ? 0x1000u : 0);
        default:
            recomp_fail("unsupported SI word read", bus);
    }
}

void recomp_si_write_word(Runtime *rt, uint32_t bus, uint32_t value) {
    RecompIO *s = io(rt);
    complete_si(rt, s);
    if (!(bus & 3) && bus >= RECOMP_PIF_RAM && bus < RECOMP_PIF_RAM + JOYBUS_PACKET_SIZE) {
        if (!si_busy(s)) {
            uint8_t *word = s->joybus_packet + (bus - RECOMP_PIF_RAM);
            for (unsigned i = 0; i < 4; i++)
                word[i] = (uint8_t)(value >> (24 - 8 * i));
            recomp_si_begin(rt, s, bus);
            s->raw_si = SI_WRITE_WORD;
        }
        return;
    }
    switch (bus) {
        case RECOMP_SI_DRAM_ADDR:
            s->si_dram = value & 0x00fffff8;
            return;
        case RECOMP_SI_STATUS:
            s->si_interrupt = false;
            return;
        case RECOMP_SI_PIF_RD64B:
        case RECOMP_SI_PIF_WR64B: {
            bool read = bus == RECOMP_SI_PIF_RD64B;
            uint32_t address = value & ~1u;
            if (read)
                s->si_pif_read = address;
            else
                s->si_pif_write = address;
            if (si_busy(s)) {
                s->si_dma_error = true;
                return;
            }
            if ((address & 0x1fffffff) != RECOMP_PIF_RAM)
                recomp_fail("unsupported SI DMA PIF address", value);
            start_packet(rt, s, read ? SI_READ_PACKET : SI_WRITE_PACKET);
            return;
        }
        default:
            recomp_fail("unsupported SI word write", bus);
    }
}

static bool sdk_si_busy(Runtime *rt) {
    return (recomp_si_read_word(rt, RECOMP_SI_STATUS) & 3) != 0;
}

void recomp_os_si_device_busy(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_v0(ctx) = sdk_si_busy(rt);
}

void recomp_os_si_raw_start_dma(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    if (sdk_si_busy(rt)) {
        mips_reg_v0(ctx) = mips_s32(-1);
        return;
    }
    uint32_t address = recomp_virtual_to_physical(rt, mips_reg_a1(ctx));
    /* The SDK selects the PIF write register for every nonzero direction. */
    uint32_t trigger = (uint32_t)mips_reg_a0(ctx) ? RECOMP_SI_PIF_WR64B : RECOMP_SI_PIF_RD64B;
    recomp_si_write_word(rt, RECOMP_SI_DRAM_ADDR, address);
    recomp_si_write_word(rt, trigger, RECOMP_PIF_RAM);
    mips_reg_v0(ctx) = 0;
}

bool recomp_io_init(Runtime *rt, const RecompIOConfig *config) {
    if (rt->io || !rt->scheduler || !config || config->connected_mask > 15 || config->pak_mask > 15 ||
        (config->eeprom_size != 0 && config->eeprom_size != 512 && config->eeprom_size != 2048) ||
        (config->eeprom_path && (!config->eeprom_size || !*config->eeprom_path)))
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
    s->pif_boot_complete = rt->platform_initialized;
    s->si_transfer_ticks = config->si_transfer_ticks;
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
