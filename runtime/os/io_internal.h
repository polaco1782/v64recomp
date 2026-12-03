#ifndef RECOMP_OS_IO_INTERNAL_H
#define RECOMP_OS_IO_INTERNAL_H

#include "runtime.h"
#include "runtime_debug.h"

enum { JOYBUS_PACKET_SIZE = 64 };

typedef enum { SI_IDLE, SI_READ_PACKET, SI_WRITE_PACKET, SI_WRITE_WORD } RawSITransfer;

typedef struct ControllerPak ControllerPak;

typedef struct RumblePak {
    RecompRumbleOutput output;
    uint8_t detect_bank;
    bool initialized, enabled, attached, manual;
    uint64_t started_ns;
} RumblePak;

struct RecompIO {
    RecompPad live[4], pending[4], result[4], query_result[4];
    bool initialized;
    uint8_t max_channels;
    uint32_t eeprom_size;
    uint64_t si_transfer_ticks, si_deadline;
    uint64_t raw_eeprom_deadline;
    RawSITransfer raw_si;
    uint32_t si_dram, si_pif_read, si_pif_write, raw_si_address;
    bool si_interrupt, si_dma_error, pif_boot_complete;
    uint8_t raw_packet[JOYBUS_PACKET_SIZE], joybus_packet[JOYBUS_PACKET_SIZE];
    uint8_t channel_offset[5]; /* Offset plus one, zero for an unconfigured channel. */
    uint8_t eeprom[2048];
    char *path;
    ControllerPak *paks[4];
    RumblePak rumble[4];
    RecompIOStats stats;
};

static inline RecompIO *io(Runtime *rt) {
    if (!rt->io)
        recomp_fail("native controller/EEPROM services not initialized", 0);
    return rt->io;
}

static inline bool rumble_present(const RecompIO *s, unsigned port) {
    return port < 4 && s->live[port].connected && s->rumble[port].attached;
}

static inline bool accessory_present(const RecompIO *s, unsigned port) {
    return s->paks[port] || s->rumble[port].attached;
}

static inline bool si_busy(const RecompIO *s) {
    return s->raw_si != SI_IDLE || s->stats.read_pending || s->stats.query_pending;
}

/* Joybus uses polynomial division over an aligned address (5 bits) or
 * a 32-byte block followed by a zero byte (8 bits). */
static inline unsigned pak_address_crc(unsigned address) {
    unsigned crc = 0;
    for (unsigned bit = 0x8000; bit; bit >>= 1)
        crc = ((crc << 1) | !!(address & bit)) ^ (crc & 0x10 ? 0x15 : 0);
    return crc & 31;
}

static inline uint8_t joybus_crc_byte(uint8_t crc, uint8_t value) {
    for (unsigned bit = 0x80; bit; bit >>= 1)
        crc = (uint8_t)(((crc << 1) | !!(value & bit)) ^ (crc & 0x80 ? 0x85 : 0));
    return crc;
}

void recomp_si_begin(Runtime *rt, RecompIO *s, uint32_t address);

/* Invoke the caller's ROM-linked __osSiRawStartDma using the libultra ABI. */
static inline int32_t sdk_si_dma(Runtime *rt, MipsContext *ctx, RecompFunction dma, uint32_t pif,
                                 RawSITransfer transfer) {
    mips_reg_a0(ctx) = transfer == SI_WRITE_PACKET;
    mips_reg_a1(ctx) = mips_s32(pif);
    dma(rt, ctx);
    return mips_i32(mips_reg_v0(ctx));
}

bool recomp_rumble_block(Runtime *rt, RumblePak *pak, unsigned address, const uint8_t *write, uint8_t *read);
bool recomp_joybus_controller(Runtime *rt, RecompIO *s, unsigned port, unsigned tx, unsigned rx, const uint8_t *in,
                              uint8_t *out);
bool recomp_joybus_eeprom(Runtime *rt, RecompIO *s, unsigned tx, unsigned rx, const uint8_t *in, uint8_t *out);

#endif
