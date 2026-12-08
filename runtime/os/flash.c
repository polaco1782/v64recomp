#include "platform_internal.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    FLASH_PAGE_SIZE = 128,
    FLASH_SECTOR_PAGES = 128,
    FLASH_PAGES = 1024,
    FLASH_SIZE = FLASH_PAGE_SIZE * FLASH_PAGES,
    FLASH_BANK_PAGES = 256,
    FLASH_READY = 0x40,
    FLASH_ERASE_BUSY = 2,
    FLASH_PROGRAM_BUSY = 1,
    FLASH_ERASE_OK = 0x08,
    FLASH_PROGRAM_OK = 0x04,
    FLASH_TYPE = 0x11118001,
    FLASH_VENDOR = 0x00c2001e,
};

typedef struct FlashRam {
    uint8_t image[FLASH_SIZE], buffer[FLASH_PAGE_SIZE];
    const char *path;

    enum { FLASH_ARRAY, FLASH_STATUS, FLASH_BUFFER, FLASH_ID } mode;

    uint32_t erase_offset, erase_size;
    uint8_t status, busy;
    uint64_t busy_since;
} FlashRam;

bool recomp_flash_open(Runtime *rt, const char *path) {
    RecompPlatform *p = platform(rt);
    if (p->flash)
        return false;
    FlashRam *flash = calloc(1, sizeof(*flash));
    if (!flash)
        return false;
    memset(flash->image, 0xff, FLASH_SIZE);
    memset(flash->buffer, 0xff, FLASH_PAGE_SIZE);
    flash->status = FLASH_READY | FLASH_ERASE_OK | FLASH_PROGRAM_OK;
    if (path) {
        FILE *file = fopen(path, "rb");
        bool valid = errno == ENOENT;
        if (file) {
            valid = fread(flash->image, 1, FLASH_SIZE, file) == FLASH_SIZE && fgetc(file) == EOF && !ferror(file);
            valid = fclose(file) == 0 && valid;
        }
        if (!valid) {
            free(flash);
            return false;
        }
    }
    flash->path = path;
    p->flash = flash;
    return true;
}

/* Each erase or program is a separate device command. Publish the new image
 * before reporting success to the SDK's status poll. */
static bool update_flash(FlashRam *flash, uint32_t offset, uint32_t size, bool erase) {
    uint8_t *pending = malloc(FLASH_SIZE);
    if (!pending)
        return false;
    memcpy(pending, flash->image, FLASH_SIZE);
    if (erase)
        memset(pending + offset, 0xff, size);
    else
        for (uint32_t i = 0; i < size; ++i)
            pending[offset + i] &= flash->buffer[i];
    bool saved = recomp_save_image(flash->path, pending, FLASH_SIZE);
    if (saved)
        memcpy(flash->image + offset, pending + offset, size);
    free(pending);
    return saved;
}

/* MX29L1100 erase and program latencies in the guest clock domain. */
static uint8_t flash_busy(Runtime *rt, const FlashRam *flash) {
    if (!flash->busy)
        return 0;
    uint32_t microseconds = flash->busy == FLASH_ERASE_BUSY ? 85000 : 3500;
    uint64_t duration = (recomp_clock_frequency(rt) * microseconds + 999999) / 1000000;
    return recomp_count64(rt) - flash->busy_since < duration ? flash->busy : 0;
}

void recomp_flash_write_word(Runtime *rt, uint32_t offset, uint32_t value) {
    FlashRam *flash = platform(rt)->flash;
    if (flash_busy(rt, flash))
        return;
    if (!offset && flash->mode == FLASH_STATUS && !value) {
        flash->status = FLASH_READY | FLASH_ERASE_OK | FLASH_PROGRAM_OK;
        return;
    }
    if (offset != FLASH_COMMAND_OFFSET)
        recomp_fail("invalid FlashRAM command register", offset);
    uint32_t page = value & (FLASH_PAGES - 1);
    switch (value >> 24) {
        case 0x3c: /* Set up chip erase. */
            flash->erase_offset = 0;
            flash->erase_size = FLASH_SIZE;
            break;
        case 0x4b: /* Set up sector erase using any page in the sector. */
            flash->erase_offset = (page & ~(FLASH_SECTOR_PAGES - 1u)) * FLASH_PAGE_SIZE;
            flash->erase_size = FLASH_SECTOR_PAGES * FLASH_PAGE_SIZE;
            break;
        case 0x78:
            if (flash->erase_size) {
                bool saved = update_flash(flash, flash->erase_offset, flash->erase_size, true);
                flash->status = FLASH_READY | (saved ? FLASH_ERASE_OK : 0);
                flash->busy = FLASH_ERASE_BUSY;
                flash->busy_since = recomp_count64(rt);
                flash->erase_size = 0;
                flash->mode = FLASH_STATUS;
            }
            break;
        case 0xb4:
            flash->mode = FLASH_BUFFER;
            break;
        case 0xa5: {
            bool saved = update_flash(flash, page * FLASH_PAGE_SIZE, FLASH_PAGE_SIZE, false);
            flash->status = FLASH_READY | (saved ? FLASH_PROGRAM_OK : 0);
            flash->busy = FLASH_PROGRAM_BUSY;
            flash->busy_since = recomp_count64(rt);
            memset(flash->buffer, 0xff, FLASH_PAGE_SIZE);
            flash->mode = FLASH_STATUS;
            break;
        }
        case 0xd2:
            flash->mode = FLASH_STATUS;
            break;
        case 0xe1:
            flash->mode = FLASH_ID;
            break;
        case 0xf0:
            flash->mode = FLASH_ARRAY;
            break;
        default:
            recomp_fail("unsupported FlashRAM command", value);
    }
}

uint32_t recomp_flash_read_word(Runtime *rt, uint32_t offset) {
    const FlashRam *flash = platform(rt)->flash;
    if (flash->mode == FLASH_STATUS) {
        uint8_t busy = flash_busy(rt, flash);
        return (busy ? busy : flash->status) * UINT32_C(0x10001);
    }
    if (flash->mode == FLASH_ID)
        return offset & 4 ? FLASH_VENDOR : FLASH_TYPE;
    /* The MX29L1100 uses word-indexed array addresses. */
    uint32_t start = offset * 2;
    if (offset > (FLASH_SIZE - 4) / 2 || flash->mode != FLASH_ARRAY)
        recomp_fail("invalid FlashRAM read", offset);
    const uint8_t *bytes = flash->image + start;
    return (uint32_t)bytes[0] << 24 | (uint32_t)bytes[1] << 16 | (uint32_t)bytes[2] << 8 | bytes[3];
}

static unsigned flash_address_shift(Runtime *rt, uint32_t version) {
    return recomp_load32(rt, version) ? 7 : 6;
}

bool recomp_flash_mapped_word(Runtime *rt, uint32_t bus, uint32_t *word, bool write) {
    if (bus < FLASH_CART_BASE || bus > FLASH_CART_BASE + FLASH_COMMAND_OFFSET || (bus & 3) || !rt->platform ||
        !rt->platform->flash)
        return false;
    if (write)
        recomp_flash_write_word(rt, bus - FLASH_CART_BASE, *word);
    else
        *word = recomp_flash_read_word(rt, bus - FLASH_CART_BASE);
    return true;
}

void recomp_flash_dma(Runtime *rt, uint32_t address, uint32_t offset, uint32_t size, bool write) {
    FlashRam *flash = platform(rt)->flash;
    /* An empty SDK read still completes its OSIoMesg. There is no DRAM access. */
    if (!size && !write && flash->mode == FLASH_ARRAY)
        return;
    uint32_t physical = recomp_dma_address(rt, address, size, !write);
    if (write) {
        if (flash->mode != FLASH_BUFFER || !size || offset >= FLASH_PAGE_SIZE || size > FLASH_PAGE_SIZE - offset)
            recomp_fail("invalid FlashRAM write-buffer DMA", offset);
        recomp_copy_from_physical(rt, flash->buffer + offset, physical, size);
    } else if (flash->mode == FLASH_ARRAY) {
        if (offset >= FLASH_SIZE / 2 || size > FLASH_SIZE - offset * 2)
            recomp_fail("FlashRAM DMA outside cartridge save", offset);
        recomp_copy_to_physical(rt, physical, flash->image + offset * 2, size);
    } else if (flash->mode == FLASH_ID && !offset && size == 8) {
        uint8_t id[8];
        for (unsigned i = 0; i < 8; ++i)
            id[i] = (i < 4 ? FLASH_TYPE : FLASH_VENDOR) >> (24 - 8 * (i % 4));
        recomp_copy_to_physical(rt, physical, id, size);
    } else {
        recomp_fail("invalid FlashRAM DMA read mode", offset);
    }
}

// Return the type and vendor IDs of the configured cartridge FlashRAM.
void recomp_os_flash_read_id(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    bool present = platform(rt)->flash != NULL;
    recomp_store32(rt, mips_reg_a0(ctx), present ? FLASH_TYPE : 0);
    recomp_store32(rt, mips_reg_a1(ctx), present ? FLASH_VENDOR : 0);
    mips_reg_v0(ctx) = 0;
}

// Initialize the linked FlashRAM completion queue and register its cartridge handle.
void recomp_os_flash_init(Runtime *rt, MipsContext *ctx, uint32_t queue, uint32_t messages, uint32_t handle,
                          uint32_t version, RecompFunction link_handle) {
    RECOMP_TRACE_OS(rt, ctx);
    RecompPlatform *p = platform(rt);
    recomp_queue_create(rt, queue, messages, 1);
    p->flash_version = version;
    if (recomp_load32(rt, handle + 12) != UINT32_C(0xa8000000)) {
        recomp_store8(rt, handle + 4, 8);
        recomp_store32(rt, handle + 12, UINT32_C(0xa8000000));
        recomp_store8(rt, handle + 5, 5);
        recomp_store8(rt, handle + 8, 12);
        recomp_store8(rt, handle + 6, 15);
        recomp_store8(rt, handle + 7, 2);
        recomp_store8(rt, handle + 9, 1);
        recomp_store32(rt, handle + 16, 0);
        recomp_fill_ram(rt, handle + 20, 0, 0x60);
        uint64_t sp = mips_reg_sp(ctx);
        mips_reg_sp(ctx) = mips_s32((uint32_t)sp - 0x20);
        mips_reg_a0(ctx) = mips_s32(handle);
        link_handle(rt, ctx);
        mips_reg_sp(ctx) = sp;
        recomp_store32(rt, version, p->flash ? 0 : 1);
    }
    mips_reg_v0(ctx) = mips_s32(handle);
}

// Convert a FlashRAM page index to the SDK's version-specific device offset.
void recomp_os_flash_get_addr(Runtime *rt, MipsContext *ctx, uint32_t version) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_v0(ctx) = mips_s32((uint32_t)mips_reg_a0(ctx) << flash_address_shift(rt, version));
}

// Read FlashRAM pages in bank-sized PI transfers, waiting for intermediate completions.
void recomp_os_flash_read_array(Runtime *rt, MipsContext *ctx, uint32_t handle) {
    RECOMP_TRACE_OS(rt, ctx);
    RecompPlatform *p = platform(rt);
    uint32_t message = mips_reg_a0(ctx), page = mips_reg_a2(ctx), address = mips_reg_a3(ctx);
    uint8_t priority = mips_reg_a1(ctx);
    uint32_t sp = mips_reg_sp(ctx);
    uint32_t pages = recomp_load32(rt, sp + 16), queue = recomp_load32(rt, sp + 20);
    mips_reg_v0(ctx) = mips_s32(-1);
    if (page >= FLASH_PAGES || pages > FLASH_PAGES - page ||
        !recomp_flash_matches_handle(p, handle, recomp_load32(rt, handle + 12)))
        return;

    if (flash_busy(rt, p->flash))
        return;
    p->flash->mode = FLASH_ARRAY;
    recomp_store8(rt, message + 2, priority);
    recomp_store32(rt, message + 4, queue);
    do {
        uint32_t chunk = FLASH_BANK_PAGES - (page % FLASH_BANK_PAGES);
        if (chunk > pages)
            chunk = pages;
        uint32_t bytes = chunk * FLASH_PAGE_SIZE;
        recomp_store32(rt, message + 8, address);
        recomp_store32(rt, message + 12, page << flash_address_shift(rt, p->flash_version));
        recomp_store32(rt, message + 16, bytes);
        mips_reg_a0(ctx) = mips_s32(handle);
        mips_reg_a1(ctx) = mips_s32(message);
        mips_reg_a2(ctx) = 0;
        recomp_os_epi_start_dma(rt, ctx);
        pages -= chunk;
        if (mips_reg_v0(ctx) || !pages)
            return;
        (void)recomp_queue_recv(rt, queue, 0, RECOMP_MESG_BLOCK);
        page += chunk;
        address += bytes;
    } while (pages);
}

// The checked SDK bodies take the PI access token on each programmed write.
// Their handle's base is also the SDK's current chip address.
static void sdk_flash_write(Runtime *rt, MipsContext *ctx, uint32_t handle, RecompFunction write_io, uint32_t offset,
                            uint32_t value) {
    mips_reg_a0(ctx) = mips_s32(handle);
    mips_reg_a1(ctx) = mips_s32(recomp_load32(rt, handle + 12) | offset);
    mips_reg_a2(ctx) = mips_s32(value);
    write_io(rt, ctx);
}

static void sdk_flash_read_word(Runtime *rt, MipsContext *ctx, uint32_t handle, uint32_t dest) {
    mips_reg_a0(ctx) = mips_s32(handle);
    mips_reg_a1(ctx) = mips_s32(recomp_load32(rt, handle + 12));
    mips_reg_a2(ctx) = mips_s32(dest);
    recomp_os_epi_read_io(rt, ctx);
}

// The Macronix SDK selects status and samples the register twice.
void recomp_os_flash_read_status(Runtime *rt, MipsContext *ctx, uint32_t handle, RecompFunction write_io) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t dest = mips_reg_a0(ctx);
    uint64_t sp = mips_reg_sp(ctx);
    mips_reg_sp(ctx) = mips_s32((uint32_t)sp - 0x20);
    uint32_t sample = (uint32_t)sp - 4;
    for (unsigned i = 0; i < 2; i++) {
        sdk_flash_write(rt, ctx, handle, write_io, FLASH_COMMAND_OFFSET, 0xd2000000);
        sdk_flash_read_word(rt, ctx, handle, sample);
    }
    recomp_store8(rt, dest, recomp_load32(rt, sample));
    mips_reg_sp(ctx) = sp;
}

void recomp_os_flash_clear_status(Runtime *rt, MipsContext *ctx, uint32_t handle, RecompFunction write_io) {
    RECOMP_TRACE_OS(rt, ctx);
    uint64_t sp = mips_reg_sp(ctx);
    mips_reg_sp(ctx) = mips_s32((uint32_t)sp - 0x18);
    sdk_flash_write(rt, ctx, handle, write_io, FLASH_COMMAND_OFFSET, 0xd2000000);
    sdk_flash_write(rt, ctx, handle, write_io, 0, 0);
    mips_reg_sp(ctx) = sp;
}

void recomp_os_flash_check_erase_end(Runtime *rt, MipsContext *ctx, RecompFunction read_status,
                                     RecompFunction clear_status) {
    RECOMP_TRACE_OS(rt, ctx);
    uint64_t sp = mips_reg_sp(ctx);
    mips_reg_sp(ctx) = mips_s32((uint32_t)sp - 0x20);
    uint32_t sample = (uint32_t)sp - 1;
    mips_reg_a0(ctx) = mips_s32(sample);
    read_status(rt, ctx);
    if (recomp_load8(rt, sample) & FLASH_ERASE_BUSY) {
        mips_reg_v0(ctx) = FLASH_ERASE_BUSY;
    } else {
        mips_reg_a0(ctx) = mips_s32(sample);
        read_status(rt, ctx);
        clear_status(rt, ctx);
        mips_reg_v0(ctx) = mips_s32(recomp_load8(rt, sample) & FLASH_ERASE_OK ? 0 : -1);
    }
    mips_reg_sp(ctx) = sp;
}

// Match the blocking SDK's stack-resident timer, mailbox and poll interval.
static void sdk_flash_wait(Runtime *rt, MipsContext *ctx, uint32_t handle, RecompFunction write_io, uint32_t ticks,
                           uint8_t busy, uint8_t success) {
    uint32_t frame = mips_reg_sp(ctx);
    uint32_t queue = frame + 0x30, message = frame + 0x2c, sample = frame + 0x6c;
    recomp_queue_create(rt, queue, message, 1);
    do {
        recomp_timer_set(rt, frame + 0x48, ticks, 0, queue, message);
        recomp_queue_recv(rt, queue, message, RECOMP_MESG_BLOCK);
        sdk_flash_read_word(rt, ctx, handle, sample);
    } while (recomp_load32(rt, sample) & busy);
    sdk_flash_read_word(rt, ctx, handle, sample);
    recomp_os_flash_clear_status(rt, ctx, handle, write_io);
    mips_reg_v0(ctx) = mips_s32(recomp_load32(rt, sample) & success ? 0 : -1);
}

static void sdk_flash_erase(Runtime *rt, MipsContext *ctx, uint32_t handle, RecompFunction write_io, bool chip,
                            bool wait) {
    uint64_t sp = mips_reg_sp(ctx);
    mips_reg_sp(ctx) = mips_s32((uint32_t)sp - (wait ? 0x70 : 0x18));
    uint32_t setup = chip ? 0x3c000000 : (0x4b000000 | (uint32_t)mips_reg_a0(ctx));
    sdk_flash_write(rt, ctx, handle, write_io, FLASH_COMMAND_OFFSET, setup);
    sdk_flash_write(rt, ctx, handle, write_io, FLASH_COMMAND_OFFSET, 0x78000000);
    if (wait)
        sdk_flash_wait(rt, ctx, handle, write_io, chip ? 0xaba95 : 0x8f0d1, FLASH_ERASE_BUSY, FLASH_ERASE_OK);
    mips_reg_sp(ctx) = sp;
}

void recomp_os_flash_all_erase(Runtime *rt, MipsContext *ctx, uint32_t handle, RecompFunction write_io) {
    RECOMP_TRACE_OS(rt, ctx);
    sdk_flash_erase(rt, ctx, handle, write_io, true, true);
}

void recomp_os_flash_all_erase_through(Runtime *rt, MipsContext *ctx, uint32_t handle, RecompFunction write_io) {
    RECOMP_TRACE_OS(rt, ctx);
    sdk_flash_erase(rt, ctx, handle, write_io, true, false);
}

void recomp_os_flash_sector_erase(Runtime *rt, MipsContext *ctx, uint32_t handle, RecompFunction write_io) {
    RECOMP_TRACE_OS(rt, ctx);
    sdk_flash_erase(rt, ctx, handle, write_io, false, true);
}

void recomp_os_flash_sector_erase_through(Runtime *rt, MipsContext *ctx, uint32_t handle, RecompFunction write_io) {
    RECOMP_TRACE_OS(rt, ctx);
    sdk_flash_erase(rt, ctx, handle, write_io, false, false);
}

// Submit a single page to the PI manager. The caller consumes its completion.
void recomp_os_flash_write_buffer(Runtime *rt, MipsContext *ctx, uint32_t handle, RecompFunction write_io) {
    RECOMP_TRACE_OS(rt, ctx);
    uint64_t sp = mips_reg_sp(ctx);
    uint32_t message = mips_reg_a0(ctx), address = mips_reg_a2(ctx), queue = mips_reg_a3(ctx);
    uint8_t priority = mips_reg_a1(ctx);
    mips_reg_sp(ctx) = mips_s32((uint32_t)sp - 0x20);
    sdk_flash_write(rt, ctx, handle, write_io, FLASH_COMMAND_OFFSET, 0xb4000000);
    recomp_store8(rt, message + 2, priority);
    recomp_store32(rt, message + 4, queue);
    recomp_store32(rt, message + 8, address);
    recomp_store32(rt, message + 12, 0);
    recomp_store32(rt, message + 16, FLASH_PAGE_SIZE);
    mips_reg_a0(ctx) = mips_s32(handle);
    mips_reg_a1(ctx) = mips_s32(message);
    mips_reg_a2(ctx) = 1;
    recomp_os_epi_start_dma(rt, ctx);
    mips_reg_sp(ctx) = sp;
}

void recomp_os_flash_write_array(Runtime *rt, MipsContext *ctx, uint32_t handle, uint32_t version,
                                 RecompFunction write_io) {
    RECOMP_TRACE_OS(rt, ctx);
    uint64_t sp = mips_reg_sp(ctx);
    uint32_t page = mips_reg_a0(ctx);
    mips_reg_sp(ctx) = mips_s32((uint32_t)sp - 0x70);
    if (recomp_load32(rt, version) == 1)
        sdk_flash_write(rt, ctx, handle, write_io, FLASH_COMMAND_OFFSET, 0xb4000000);
    sdk_flash_write(rt, ctx, handle, write_io, FLASH_COMMAND_OFFSET, 0xa5000000 | page);
    sdk_flash_wait(rt, ctx, handle, write_io, 0x249f, FLASH_PROGRAM_BUSY, FLASH_PROGRAM_OK);
    mips_reg_sp(ctx) = sp;
}
