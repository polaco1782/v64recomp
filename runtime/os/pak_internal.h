#ifndef RECOMP_OS_PAK_INTERNAL_H
#define RECOMP_OS_PAK_INTERNAL_H

#include "io_internal.h"

enum {
    PAK_SIZE = 32768,
    PAK_BLOCK_SIZE = 32,
    PAK_PAGE_SIZE = 256,
    PAK_PAGE_COUNT = PAK_SIZE / PAK_PAGE_SIZE,
    PAK_PAGE_BLOCKS = PAK_PAGE_SIZE / PAK_BLOCK_SIZE,
    PAK_FIRST_DATA_PAGE = 5,
    PAK_LABEL_BLOCK = 7,
    PAK_INODE_START = 8,
    PAK_INODE_MIRROR = 16,
    PAK_DIRECTORY_START = 24,
    PAK_DIRECTORY_ENTRIES = 16,
    PAK_END_OF_CHAIN = 1,
    PAK_FREE_PAGE = 3,
    PAK_NOTE_WRITTEN = 2,
    PFS_ERR_NOPACK = 1,
    PFS_ERR_NEW_PACK = 2,
    PFS_ERR_INCONSISTENT = 3,
    PFS_ERR_CONTRFAIL = 4,
    PFS_ERR_INVALID = 5,
    PFS_ERR_BAD_DATA = 6,
    PFS_DATA_FULL = 7,
    PFS_DIR_FULL = 8,
    PFS_ERR_EXIST = 9,
    PFS_ERR_ID_FATAL = 10,
    PFS_ERR_DEVICE = 11
};

struct ControllerPak {
    uint8_t bytes[PAK_SIZE], bank;
    char *path;
};

/* The 32 KiB Controller Pak aliases every SRAM bank index to its only bank.
 * High-bit selector values are reserved for accessory identification. */
static inline bool pak_memory_selected(const ControllerPak *pak) {
    return !(pak->bank & 0x80);
}

static inline unsigned pak_u16(const uint8_t *p) {
    return (unsigned)p[0] * 256 + p[1];
}

static inline void pak_set_u16(uint8_t *p, unsigned value) {
    p[0] = (uint8_t)(value >> 8);
    p[1] = (uint8_t)value;
}

static inline bool pak_present(RecompIO *s, unsigned port) {
    return port < 4 && s->live[port].connected && s->paks[port] && !s->rumble[port].attached;
}

static inline uint8_t pak_inode_checksum(const uint8_t *inode) {
    unsigned sum = 0;
    for (unsigned n = 2 * PAK_FIRST_DATA_PAGE; n < PAK_PAGE_SIZE; n++)
        sum += inode[n];
    return (uint8_t)sum;
}

void recomp_pak_format(ControllerPak *pak, unsigned port);
bool recomp_pak_commit_image(RecompIO *s, ControllerPak *pak, const uint8_t *next, unsigned blocks);
bool recomp_pak_save_blocks(RecompIO *s, ControllerPak *pak, unsigned offset, const uint8_t *data, unsigned blocks);
bool recomp_pak_directory_valid(const uint8_t *bytes, const uint8_t *inode);
int32_t recomp_pak_status(Runtime *rt, unsigned port);
int32_t recomp_pak_select_bank(Runtime *rt, uint32_t pfs, uint8_t bank);
int32_t recomp_pak_block_status(Runtime *rt, uint32_t queue, unsigned port, unsigned block);
int32_t recomp_pak_read_block(Runtime *rt, uint32_t queue, unsigned port, unsigned block, uint32_t address);
int32_t recomp_pak_sum_page(Runtime *rt, uint32_t pfs, uint8_t page, uint32_t result, uint8_t bank, uint32_t scratch);
int32_t recomp_pak_write_data(Runtime *rt, unsigned port, unsigned block, uint32_t address);
int32_t recomp_pak_clear_page(Runtime *rt, uint32_t pfs, uint32_t page, uint32_t fill, uint8_t bank);
int32_t recomp_pak_reset_bank(Runtime *rt, uint32_t pfs);
int32_t recomp_pak_reset_file_bank(Runtime *rt, uint32_t pfs, bool later_sdk);
int32_t recomp_pak_get_id(Runtime *rt, uint32_t pfs, bool later_sdk);
int32_t recomp_pak_check_id(Runtime *rt, uint32_t pfs, uint32_t scratch);
int32_t recomp_pak_check_id_select_bank(Runtime *rt, uint32_t pfs, uint32_t scratch);
bool recomp_pak_inode_layout(Runtime *rt, uint32_t pfs);

#endif
