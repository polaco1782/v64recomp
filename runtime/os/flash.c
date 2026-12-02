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
    FLASH_TYPE = 0x11118001,
    FLASH_VENDOR = 0x00c2001e,
};

bool recomp_flash_open(Runtime *rt, const char *path) {
    RecompPlatform *p = platform(rt);
    if (p->flash)
        return false;
    uint8_t *image = malloc(FLASH_SIZE);
    if (!image)
        return false;
    memset(image, 0xff, FLASH_SIZE);
    if (path) {
        FILE *file = fopen(path, "rb");
        bool valid = errno == ENOENT;
        if (file) {
            valid = fread(image, 1, FLASH_SIZE, file) == FLASH_SIZE && fgetc(file) == EOF && !ferror(file);
            valid = fclose(file) == 0 && valid;
        }
        if (!valid) {
            free(image);
            return false;
        }
    }
    p->flash_path = path;
    p->flash = image;
    return true;
}

bool recomp_flash_valid_range(uint32_t page, uint32_t pages) {
    return page < FLASH_PAGES && pages <= FLASH_PAGES - page;
}

bool recomp_flash_program_sector(Runtime *rt, uint32_t page, uint32_t address, uint32_t pages) {
    RecompPlatform *p = platform(rt);
    if (!p->flash || !recomp_flash_valid_range(page, pages) || page % FLASH_SECTOR_PAGES)
        return false;
    uint32_t bytes = pages * FLASH_PAGE_SIZE;
    if (bytes)
        recomp_ram_address(rt, address, bytes);
    uint8_t *pending = malloc(FLASH_SIZE);
    if (!pending)
        return false;
    memcpy(pending, p->flash, FLASH_SIZE);
    uint8_t *sector = pending + page * FLASH_PAGE_SIZE;
    memset(sector, 0xff, FLASH_SECTOR_PAGES * FLASH_PAGE_SIZE);
    for (uint32_t i = 0; i < bytes; i++)
        sector[i] &= recomp_load8(rt, address + i);
    /* Publish the erase and program together so a failed write keeps the current save. */
    bool saved = !p->flash_path || recomp_save_image(p->flash_path, pending, FLASH_SIZE);
    if (saved) {
        free(p->flash);
        p->flash = pending;
    } else {
        free(pending);
    }
    return saved;
}

static unsigned flash_address_shift(Runtime *rt, uint32_t version) {
    return recomp_load32(rt, version) ? 7 : 6;
}

void recomp_flash_dma_read(Runtime *rt, uint32_t address, uint32_t offset, uint32_t size) {
    const RecompPlatform *p = platform(rt);
    unsigned shift = flash_address_shift(rt, p->flash_version);
    uint32_t page = offset >> shift;
    if (!size || (page << shift) != offset || page >= FLASH_PAGES || size > (FLASH_PAGES - page) * FLASH_PAGE_SIZE)
        recomp_fail("FlashRAM DMA outside cartridge save", offset);
    uint32_t physical = recomp_dma_address(rt, address, size, true);
    recomp_copy_to_physical(rt, physical, p->flash + page * FLASH_PAGE_SIZE, size);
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
    p->flash_handle = handle;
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
    if (!pages || !recomp_flash_valid_range(page, pages) ||
        !recomp_flash_matches_handle(p, handle, recomp_load32(rt, handle + 12)))
        return;

    recomp_store8(rt, message + 2, priority);
    recomp_store32(rt, message + 4, queue);
    while (pages) {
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
    }
}
