#include "pak_internal.h"

#include <string.h>

static int32_t read_pak_directory_entry(Runtime *rt, uint32_t pfs, uint32_t index, uint32_t entry) {
    uint16_t block = (uint16_t)(recomp_load32(rt, pfs + 0x5c) + index);
    return recomp_pak_read_block(rt, recomp_load32(rt, pfs + 4), recomp_load32(rt, pfs + 8), block, entry);
}

static int32_t read_pak_note(Runtime *rt, uint32_t pfs, int32_t index, uint32_t note, uint32_t scratch, bool later_sdk,
                             bool file_state) {
    if (index < 0 || index >= mips_i32(recomp_load32(rt, pfs + 0x50)) || !(recomp_load32(rt, pfs) & 1))
        return PFS_ERR_INVALID;
    if (index >= PAK_DIRECTORY_ENTRIES || recomp_load32(rt, pfs + 0x5c) != PAK_DIRECTORY_START)
        return PFS_ERR_INCONSISTENT;
    int32_t status =
        later_sdk ? recomp_pak_check_id_select_bank(rt, pfs, scratch) : recomp_pak_check_id(rt, pfs, scratch);
    if (status == PFS_ERR_NEW_PACK || (later_sdk && file_state && status))
        return status;
    status = recomp_pak_reset_file_bank(rt, pfs, later_sdk);
    return status ? status : read_pak_directory_entry(rt, pfs, (uint32_t)index, note);
}

static bool pak_note_occupied(Runtime *rt, uint32_t note) {
    return recomp_load16(rt, note + 4) && recomp_load32(rt, note);
}

static int32_t read_pak_inode(Runtime *rt, MipsContext *ctx, RecompFunction inode_reader, uint32_t pfs, uint32_t stack,
                              uint32_t inode) {
    /* Use the checked inode service linked by this ROM. */
    uint64_t saved_sp = mips_reg_sp(ctx);
    mips_reg_sp(ctx) = mips_s32(stack);
    mips_reg_a0(ctx) = mips_s32(pfs);
    mips_reg_a1(ctx) = mips_s32(inode);
    mips_reg_a2(ctx) = 0;
    mips_reg_a3(ctx) = 0;
    inode_reader(rt, ctx);
    mips_reg_sp(ctx) = saved_sp;
    return mips_i32(mips_reg_v0(ctx));
}

static bool pak_data_page(Runtime *rt, uint32_t pfs, unsigned page) {
    return recomp_load8(rt, pfs + 0x64) && page >= PAK_FIRST_DATA_PAGE && page < PAK_PAGE_COUNT &&
           page >= recomp_load32(rt, pfs + 0x60);
}

static int32_t write_pak_file_block(Runtime *rt, uint32_t pfs, unsigned block, uint32_t address) {
    unsigned port = recomp_load32(rt, pfs + 8);
    int32_t status = recomp_pak_block_status(rt, recomp_load32(rt, pfs + 4), port, block);
    return status ? status : recomp_pak_write_data(rt, port, block, address);
}

typedef enum { PAK_TRANSFER_LEGACY, PAK_TRANSFER_UNOPTIMIZED, PAK_TRANSFER_CHECK_STATUS } PakTransferSdk;

static int32_t transfer_pak_file(Runtime *rt, MipsContext *ctx, RecompFunction inode_reader, PakTransferSdk sdk) {
    uint32_t sp = mips_reg_sp(ctx), pfs = mips_reg_a0(ctx), frame = sp - 0x160;
    uint32_t note = frame + 0x18, inode = frame + 0x38;
    int32_t index = mips_i32(mips_reg_a1(ctx)), offset = mips_i32(mips_reg_a3(ctx));
    int32_t size = mips_i32(recomp_load32(rt, sp + 16));
    unsigned flag = (uint8_t)mips_reg_a2(ctx);
    if (offset < 0 || size <= 0 || offset % PAK_BLOCK_SIZE || size % PAK_BLOCK_SIZE)
        return PFS_ERR_INVALID;
    bool later_sdk = sdk == PAK_TRANSFER_CHECK_STATUS;
    int32_t status = read_pak_note(rt, pfs, index, note, frame - 0x28, later_sdk, false);
    if (status)
        return status;
    if (sdk != PAK_TRANSFER_UNOPTIMIZED && !pak_note_occupied(rt, note))
        return PFS_ERR_INVALID;
    unsigned page = recomp_load16(rt, note + 6);
    if (!pak_data_page(rt, pfs, page))
        return page == PAK_END_OF_CHAIN ? PFS_ERR_INVALID : PFS_ERR_INCONSISTENT;
    if (!flag && !(recomp_load8(rt, note + 8) & PAK_NOTE_WRITTEN))
        return PFS_ERR_BAD_DATA;

    unsigned skip = (unsigned)offset / PAK_PAGE_SIZE;
    unsigned within_page = (unsigned)offset % PAK_PAGE_SIZE / PAK_BLOCK_SIZE;
    unsigned remaining = (unsigned)size / PAK_BLOCK_SIZE;
    uint32_t data = recomp_load32(rt, sp + 20);
    bool visited[PAK_PAGE_COUNT] = {false}, inode_loaded = false;
    while (remaining) {
        if (!pak_data_page(rt, pfs, page))
            return page == PAK_END_OF_CHAIN ? PFS_ERR_INVALID : PFS_ERR_INCONSISTENT;
        if (visited[page])
            return PFS_ERR_INCONSISTENT;
        visited[page] = true;
        if (skip)
            skip--;
        else {
            for (; within_page < PAK_PAGE_BLOCKS && remaining; within_page++, remaining--) {
                status = recomp_pak_reset_file_bank(rt, pfs, later_sdk);
                if (status)
                    return status;
                unsigned block = page * PAK_PAGE_BLOCKS + within_page;
                status = flag ? write_pak_file_block(rt, pfs, block, data)
                              : recomp_pak_read_block(rt, recomp_load32(rt, pfs + 4), recomp_load32(rt, pfs + 8), block,
                                                      data);
                if (status)
                    return status;
                data += PAK_BLOCK_SIZE;
            }
            within_page = 0;
        }
        if (remaining) {
            if (!inode_loaded) {
                status = read_pak_inode(rt, ctx, inode_reader, pfs, frame, inode);
                if (status)
                    return status;
                inode_loaded = true;
            }
            page = recomp_load16(rt, inode + page * 2);
        }
    }
    /* The verified SDK sets the written bit only for PFS_WRITE (1). */
    if (flag == 1 && !(recomp_load8(rt, note + 8) & PAK_NOTE_WRITTEN)) {
        recomp_store8(rt, note + 8, recomp_load8(rt, note + 8) | PAK_NOTE_WRITTEN);
        if (later_sdk)
            status = recomp_pak_reset_file_bank(rt, pfs, true);
        else {
            recomp_store8(rt, pfs + 0x65, 0);
            status = recomp_pak_select_bank(rt, pfs, 0);
        }
        if (status)
            return status;
        status = write_pak_file_block(rt, pfs, PAK_DIRECTORY_START + (unsigned)index, note);
        if (status)
            return status;
    }
    return later_sdk ? recomp_pak_status(rt, recomp_load32(rt, pfs + 8)) : 0;
}

// Transfer a note in 32-byte blocks, following the inode across page boundaries.
void recomp_os_pfs_read_write_file(Runtime *rt, MipsContext *ctx, RecompFunction inode_reader) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_v0(ctx) = mips_s32(transfer_pak_file(rt, ctx, inode_reader, PAK_TRANSFER_LEGACY));
}

// Transfer a note using the unoptimized SDK's first-page validation.
void recomp_os_pfs_read_write_file_unoptimized(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_v0(ctx) = mips_s32(transfer_pak_file(rt, ctx, recomp_os_pfs_rw_inode, PAK_TRANSFER_UNOPTIMIZED));
}

// Transfer a note and report the final Controller Pak accessory status.
void recomp_os_pfs_read_write_file_status(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_v0(ctx) =
        mips_s32(transfer_pak_file(rt, ctx, recomp_os_pfs_rw_inode_cached_sdk, PAK_TRANSFER_CHECK_STATUS));
}

static int32_t pak_file_state(Runtime *rt, MipsContext *ctx, RecompFunction inode_reader, bool later_sdk) {
    uint32_t frame = (uint32_t)mips_reg_sp(ctx) - 0x158, pfs = mips_reg_a0(ctx), result = mips_reg_a2(ctx);
    uint32_t note = frame + 0x110, inode = frame + 0x10;
    int32_t status = read_pak_note(rt, pfs, mips_i32(mips_reg_a1(ctx)), note, frame - 0x28, later_sdk, true);
    if (status)
        return status;
    if (!pak_note_occupied(rt, note))
        return PFS_ERR_INVALID;
    unsigned page = recomp_load16(rt, note + 6);
    unsigned pages = 0;
    if (page != PAK_END_OF_CHAIN || !later_sdk) {
        if (!pak_data_page(rt, pfs, page))
            return PFS_ERR_INCONSISTENT;
        status = read_pak_inode(rt, ctx, inode_reader, pfs, frame, inode);
        if (status)
            return status;
        do {
            if (!pak_data_page(rt, pfs, page) || ++pages > PAK_PAGE_COUNT - PAK_FIRST_DATA_PAGE)
                return PFS_ERR_INCONSISTENT;
            page = recomp_load16(rt, inode + page * 2);
        } while (page != PAK_END_OF_CHAIN);
    }
    recomp_store32(rt, result, pages * PAK_PAGE_SIZE);
    recomp_store16(rt, result + 8, recomp_load16(rt, note + 4));
    recomp_store32(rt, result + 4, recomp_load32(rt, note));
    for (unsigned i = 0; i < 16; i++)
        recomp_store8(rt, result + 14 + i, recomp_load8(rt, note + 16 + i));
    for (unsigned i = 0; i < 4; i++)
        recomp_store8(rt, result + 10 + i, recomp_load8(rt, note + 12 + i));
    return later_sdk ? recomp_pak_status(rt, recomp_load32(rt, pfs + 8)) : 0;
}

// Report the note's allocated byte count, codes, name and extension.
void recomp_os_pfs_file_state(Runtime *rt, MipsContext *ctx, RecompFunction inode_reader) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_v0(ctx) = mips_s32(pak_file_state(rt, ctx, inode_reader, false));
}

// Report the note's state and return the final Controller Pak accessory status.
void recomp_os_pfs_file_state_status(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_v0(ctx) = mips_s32(pak_file_state(rt, ctx, recomp_os_pfs_rw_inode_cached_sdk, true));
}

static void count_pak_free_bytes(Runtime *rt, MipsContext *ctx, RecompFunction inode_reader, bool check_id_status) {
    uint32_t pfs = mips_reg_a0(ctx), result = mips_reg_a1(ctx), frame = (uint32_t)mips_reg_sp(ctx) - 0x130;
    int32_t status = PFS_ERR_INVALID;
    if (!(recomp_load32(rt, pfs) & 1)) {
        mips_reg_v0(ctx) = mips_s32(status);
        return;
    }
    status = check_id_status ? recomp_pak_check_id_select_bank(rt, pfs, frame - 0x28)
                             : recomp_pak_check_id(rt, pfs, frame - 0x28);
    if (status == PFS_ERR_NEW_PACK || (check_id_status && status)) {
        mips_reg_v0(ctx) = mips_s32(status);
        return;
    }
    unsigned banks = recomp_load8(rt, pfs + 0x64), first = recomp_load32(rt, pfs + 0x60), bytes = 0;
    status = 0;
    if (banks > 1 || first < PAK_FIRST_DATA_PAGE || first > PAK_PAGE_COUNT)
        status = PFS_ERR_INCONSISTENT;
    else if (banks) {
        uint32_t inode = frame + 0x10;
        status = read_pak_inode(rt, ctx, inode_reader, pfs, frame, inode);
        if (!status)
            for (unsigned i = first; i < PAK_PAGE_COUNT; i++)
                if (recomp_load16(rt, inode + i * 2) == PAK_FREE_PAGE)
                    bytes += PAK_PAGE_SIZE;
    }
    if (!status)
        recomp_store32(rt, result, bytes);
    mips_reg_v0(ctx) = mips_s32(status);
}

// Report the number of bytes available in the Controller Pak's free pages.
void recomp_os_pfs_free_blocks(Runtime *rt, MipsContext *ctx, RecompFunction inode_reader) {
    RECOMP_TRACE_OS(rt, ctx);
    count_pak_free_bytes(rt, ctx, inode_reader, false);
}

// Count free bytes after a successful Pak ID check.
void recomp_os_pfs_free_blocks_checked(Runtime *rt, MipsContext *ctx, RecompFunction inode_reader) {
    RECOMP_TRACE_OS(rt, ctx);
    count_pak_free_bytes(rt, ctx, inode_reader, true);
}

typedef struct PakNoteKey {
    uint8_t game[4], company[2], extension[4], name[16];
    bool match_extension, match_name;
} PakNoteKey;

static void read_pak_note_key(Runtime *rt, MipsContext *ctx, PakNoteKey *key) {
    uint32_t game = mips_reg_a2(ctx), name = mips_reg_a3(ctx);
    uint32_t extension = recomp_load32(rt, (uint32_t)mips_reg_sp(ctx) + 16);
    pak_set_u16(key->game, game >> 16);
    pak_set_u16(key->game + 2, game);
    pak_set_u16(key->company, mips_reg_a1(ctx));
    key->match_name = name != 0;
    key->match_extension = extension != 0;
    if (key->match_name)
        for (unsigned i = 0; i < sizeof(key->name); i++)
            key->name[i] = recomp_load8(rt, name + i);
    if (key->match_extension)
        for (unsigned i = 0; i < sizeof(key->extension); i++)
            key->extension[i] = recomp_load8(rt, extension + i);
}

static uint8_t *pak_note_slot(uint8_t *image, unsigned slot) {
    return image + (PAK_DIRECTORY_START + slot) * PAK_BLOCK_SIZE;
}

static int find_pak_note_slot(uint8_t *image, const PakNoteKey *key) {
    for (unsigned slot = 0; slot < PAK_DIRECTORY_ENTRIES; slot++) {
        const uint8_t *note = pak_note_slot(image, slot);
        if (!memcmp(note, key->game, sizeof(key->game)) && !memcmp(note + 4, key->company, sizeof(key->company)) &&
            (!key->match_extension || !memcmp(note + 12, key->extension, sizeof(key->extension))) &&
            (!key->match_name || !memcmp(note + 16, key->name, sizeof(key->name))))
            return (int)slot;
    }
    return -1;
}

static int32_t stage_pak_edit(Runtime *rt, uint32_t pfs, uint32_t scratch, ControllerPak **pak, uint8_t *image,
                              bool older_sdk) {
    int32_t status =
        older_sdk ? recomp_pak_check_id(rt, pfs, scratch) : recomp_pak_check_id_select_bank(rt, pfs, scratch);
    if (status)
        return status;
    if (!recomp_pak_inode_layout(rt, pfs) || recomp_load32(rt, pfs + 0x50) != PAK_DIRECTORY_ENTRIES ||
        recomp_load32(rt, pfs + 0x5c) != PAK_DIRECTORY_START)
        return PFS_ERR_INCONSISTENT;
    unsigned port = recomp_load32(rt, pfs + 8);
    status = recomp_pak_block_status(rt, recomp_load32(rt, pfs + 4), port, PAK_INODE_START);
    if (status)
        return status;
    *pak = io(rt)->paks[port];
    memcpy(image, (*pak)->bytes, PAK_SIZE);
    uint8_t *inode = image + PAK_INODE_START * PAK_BLOCK_SIZE;
    const uint8_t *mirror = image + PAK_INODE_MIRROR * PAK_BLOCK_SIZE;
    uint8_t sum = pak_inode_checksum(inode);
    if (sum != inode[1]) {
        if ((older_sdk && sum != mirror[1]) || pak_inode_checksum(mirror) != mirror[1])
            return PFS_ERR_INCONSISTENT;
        memcpy(inode, mirror, PAK_PAGE_SIZE);
    }
    return recomp_pak_directory_valid(image, inode) ? 0 : PFS_ERR_INCONSISTENT;
}

static int32_t commit_pak_edit(Runtime *rt, ControllerPak *pak, uint8_t *image, unsigned data_pages,
                               unsigned directory_blocks) {
    uint8_t *inode = image + PAK_INODE_START * PAK_BLOCK_SIZE;
    inode[1] = pak_inode_checksum(inode);
    memcpy(image + PAK_INODE_MIRROR * PAK_BLOCK_SIZE, inode, PAK_PAGE_SIZE);
    unsigned blocks = (data_pages + 2) * PAK_PAGE_BLOCKS + directory_blocks;
    return recomp_pak_commit_image(io(rt), pak, image, blocks) ? 0 : PFS_ERR_CONTRFAIL;
}

static bool pak_page_in_range(unsigned page) {
    return page >= PAK_FIRST_DATA_PAGE && page < PAK_PAGE_COUNT;
}

static bool pak_chain_valid(const uint8_t *inode, const uint8_t *incoming, unsigned page) {
    /* A cycle either points back to the head or gives a later page two predecessors. */
    unsigned expected = 0;
    while (pak_page_in_range(page)) {
        if (incoming[page] != expected)
            return false;
        page = pak_u16(inode + 2 * page);
        expected = 1;
    }
    return page == PAK_END_OF_CHAIN;
}

static unsigned rebuild_pak_directory(uint8_t *image, uint8_t *inode, bool later_sdk) {
    uint8_t incoming[PAK_PAGE_COUNT] = {0};
    bool retained[PAK_PAGE_COUNT] = {false};
    for (unsigned page = PAK_FIRST_DATA_PAGE; page < PAK_PAGE_COUNT; page++) {
        unsigned next = pak_u16(inode + 2 * page);
        if (pak_page_in_range(next))
            incoming[next]++;
    }

    unsigned removed = 0;
    for (unsigned slot = 0; slot < PAK_DIRECTORY_ENTRIES; slot++) {
        uint8_t *note = pak_note_slot(image, slot);
        bool game = note[0] || note[1] || note[2] || note[3];
        bool company = pak_u16(note + 4) != 0;
        if (!game && !company)
            continue;
        unsigned page = pak_u16(note + 6);
        if (!game || !company || !pak_chain_valid(inode, incoming, page)) {
            /* The earlier SDK clears the metadata but retains the names and reserved byte. */
            if (later_sdk)
                memset(note, 0, PAK_BLOCK_SIZE);
            else {
                memset(note, 0, 9);
                note[10] = note[11] = 0;
            }
            removed++;
            continue;
        }
        while (page != PAK_END_OF_CHAIN && !retained[page]) {
            retained[page] = true;
            page = pak_u16(inode + 2 * page);
        }
    }
    for (unsigned page = PAK_FIRST_DATA_PAGE; page < PAK_PAGE_COUNT; page++)
        if (!retained[page])
            pak_set_u16(inode + 2 * page, PAK_FREE_PAGE);
    return removed;
}

static int32_t check_pak_filesystem(Runtime *rt, MipsContext *ctx, bool later_sdk) {
    uint32_t pfs = mips_reg_a0(ctx), scratch = (uint32_t)mips_reg_sp(ctx) - 0x50;
    int32_t status =
        later_sdk ? recomp_pak_check_id_select_bank(rt, pfs, scratch) : recomp_pak_check_id(rt, pfs, scratch);
    if (status == PFS_ERR_NEW_PACK)
        status = recomp_pak_get_id(rt, pfs, later_sdk);
    if (status)
        return status;
    if (!recomp_pak_inode_layout(rt, pfs) || recomp_load32(rt, pfs + 0x50) != PAK_DIRECTORY_ENTRIES ||
        recomp_load32(rt, pfs + 0x5c) != PAK_DIRECTORY_START)
        return PFS_ERR_INCONSISTENT;
    status = recomp_pak_reset_file_bank(rt, pfs, later_sdk);
    if (status)
        return status;
    unsigned port = recomp_load32(rt, pfs + 8);
    status = recomp_pak_block_status(rt, recomp_load32(rt, pfs + 4), port, PAK_INODE_START);
    if (status)
        return status;

    ControllerPak *pak = io(rt)->paks[port];
    uint8_t image[PAK_SIZE];
    memcpy(image, pak->bytes, sizeof(image));
    uint8_t *inode = image + PAK_INODE_START * PAK_BLOCK_SIZE;
    /* The checker uses the returned backup even if the inode reader reports a bad checksum. */
    if (pak_inode_checksum(inode) != inode[1])
        memcpy(inode, image + PAK_INODE_MIRROR * PAK_BLOCK_SIZE, PAK_PAGE_SIZE);
    unsigned removed = rebuild_pak_directory(image, inode, later_sdk);
    status = commit_pak_edit(rt, pak, image, 0, removed);
    if (!status) {
        uint32_t flags = recomp_load32(rt, pfs) & ~UINT32_C(2);
        recomp_store32(rt, pfs, flags | (removed ? 2 : 0));
    }
    return status;
}

// Rebuild a single-bank Pak filesystem with the earlier SDK's directory cleanup.
void recomp_os_pfs_checker(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_v0(ctx) = mips_s32(check_pak_filesystem(rt, ctx, false));
}

// Rebuild a single-bank Pak filesystem and zero each removed directory entry.
void recomp_os_pfs_checker_clear_entry(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_v0(ctx) = mips_s32(check_pak_filesystem(rt, ctx, true));
}

typedef enum { PAK_EDIT_LINK_PAGES, PAK_EDIT_CLEAR_PAGES, PAK_EDIT_UNOPTIMIZED } PakEditStyle;

static int32_t allocate_pak_file(Runtime *rt, MipsContext *ctx, uint32_t status_offset, PakEditStyle style) {
    uint32_t pfs = mips_reg_a0(ctx), sp = mips_reg_sp(ctx);
    if (!(uint16_t)mips_reg_a1(ctx) || !(uint32_t)mips_reg_a2(ctx) || !(recomp_load32(rt, pfs) & 1))
        return PFS_ERR_INVALID;
    PakNoteKey key;
    read_pak_note_key(rt, ctx, &key);
    int32_t size = mips_i32(recomp_load32(rt, sp + 20));
    uint32_t result = recomp_load32(rt, sp + 24);
    /* This SDK copies these two bytes from its directory-entry stack slot. */
    uint16_t status_bytes = recomp_load16(rt, sp - status_offset);
    uint32_t result_physical = recomp_ram_address_write_slow(rt, result, 4);
    if (result_physical & 3)
        recomp_fail("unaligned Controller Pak file number", result);

    uint8_t image[PAK_SIZE];
    ControllerPak *pak;
    bool clear_pages = style != PAK_EDIT_LINK_PAGES;
    uint32_t id_scratch = sp - (style == PAK_EDIT_UNOPTIMIZED ? 0x29c : 0x2d0);
    int32_t status = stage_pak_edit(rt, pfs, id_scratch, &pak, image, clear_pages);
    if (status)
        return status;
    int slot = find_pak_note_slot(image, &key);
    recomp_ram_store32(rt->rdram, result_physical, (uint32_t)slot);
    if (slot >= 0)
        return PFS_ERR_EXIST;
    if (!key.match_extension || !key.match_name ||
        (size <= 0 && (style != PAK_EDIT_UNOPTIMIZED || (size + PAK_PAGE_SIZE - 1) / PAK_PAGE_SIZE == 0)))
        return PFS_ERR_INVALID;

    /* The unoptimized SDK selects one initial free page for a negative page count. */
    unsigned pages = size > 0 ? ((unsigned)size + PAK_PAGE_SIZE - 1) / PAK_PAGE_SIZE : 1;
    unsigned remaining = pages;
    uint8_t *inode = image + PAK_INODE_START * PAK_BLOCK_SIZE;
    unsigned first = 0, last = 0;
    for (unsigned page = PAK_FIRST_DATA_PAGE; page < PAK_PAGE_COUNT && remaining; page++) {
        if (pak_u16(inode + 2 * page) != PAK_FREE_PAGE)
            continue;
        if (last)
            pak_set_u16(inode + 2 * last, page);
        else
            first = page;
        if (clear_pages)
            memset(image + page * PAK_PAGE_SIZE, 0, PAK_PAGE_SIZE);
        last = page;
        remaining--;
    }
    if (remaining)
        return PFS_DATA_FULL;
    pak_set_u16(inode + 2 * last, PAK_END_OF_CHAIN);

    PakNoteKey empty = {0};
    slot = find_pak_note_slot(image, &empty);
    if (slot < 0)
        return PFS_DIR_FULL;
    if (style == PAK_EDIT_UNOPTIMIZED)
        recomp_ram_store32(rt->rdram, result_physical, (uint32_t)slot);
    uint8_t *note = pak_note_slot(image, (unsigned)slot);
    memcpy(note, key.game, sizeof(key.game));
    memcpy(note + 4, key.company, sizeof(key.company));
    pak_set_u16(note + 6, first);
    pak_set_u16(note + 8, status_bytes);
    pak_set_u16(note + 10, 0);
    memcpy(note + 12, key.extension, sizeof(key.extension));
    memcpy(note + 16, key.name, sizeof(key.name));
    status = commit_pak_edit(rt, pak, image, clear_pages ? pages : 0, 1);
    if (!status && style != PAK_EDIT_UNOPTIMIZED)
        recomp_ram_store32(rt->rdram, result_physical, (uint32_t)slot);
    return status;
}

// Allocate a directory slot and commit both inode copies with the new entry.
void recomp_os_pfs_allocate_file(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_v0(ctx) = mips_s32(allocate_pak_file(rt, ctx, 0x80, PAK_EDIT_CLEAR_PAGES));
}

// Allocate and clear pages using the unoptimized SDK's directory stack slot.
void recomp_os_pfs_allocate_file_unoptimized(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_v0(ctx) = mips_s32(allocate_pak_file(rt, ctx, 0x234, PAK_EDIT_UNOPTIMIZED));
}

// Allocate and link pages while preserving their previous contents.
void recomp_os_pfs_allocate_file_link_pages(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_v0(ctx) = mips_s32(allocate_pak_file(rt, ctx, 0x70, PAK_EDIT_LINK_PAGES));
}

// Allocate linked pages using the SDK variant with the deeper directory-entry stack slot.
void recomp_os_pfs_allocate_file_link_pages_extended_frame(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_v0(ctx) = mips_s32(allocate_pak_file(rt, ctx, 0x230, PAK_EDIT_LINK_PAGES));
}

static int32_t delete_pak_file(Runtime *rt, MipsContext *ctx, bool older_sdk) {
    uint32_t pfs = mips_reg_a0(ctx), sp = mips_reg_sp(ctx);
    if (!(uint16_t)mips_reg_a1(ctx) || !(uint32_t)mips_reg_a2(ctx) || !(recomp_load32(rt, pfs) & 1))
        return PFS_ERR_INVALID;
    PakNoteKey key;
    read_pak_note_key(rt, ctx, &key);
    uint8_t image[PAK_SIZE];
    ControllerPak *pak;
    int32_t status = stage_pak_edit(rt, pfs, sp - 0x190, &pak, image, older_sdk);
    if (status)
        return status;
    int slot = find_pak_note_slot(image, &key);
    if (slot < 0)
        return PFS_ERR_INVALID;
    uint8_t *note = pak_note_slot(image, (unsigned)slot);
    uint8_t *inode = image + PAK_INODE_START * PAK_BLOCK_SIZE;
    for (unsigned page = pak_u16(note + 6); page != PAK_END_OF_CHAIN;) {
        unsigned next = pak_u16(inode + 2 * page);
        pak_set_u16(inode + 2 * page, PAK_FREE_PAGE);
        page = next;
    }
    uint8_t reserved = note[9];
    memset(note, 0, PAK_BLOCK_SIZE);
    if (older_sdk)
        note[9] = reserved;
    return commit_pak_edit(rt, pak, image, 0, 1);
}

// Free the note's page chain and atomically remove its directory entry.
void recomp_os_pfs_delete_file(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_v0(ctx) = mips_s32(delete_pak_file(rt, ctx, true));
}

// Release the note's pages and clear its complete directory entry.
void recomp_os_pfs_delete_file_clear_entry(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_v0(ctx) = mips_s32(delete_pak_file(rt, ctx, false));
}

static bool pak_name_matches(Runtime *rt, uint32_t field, uint32_t name, unsigned length) {
    if (!name)
        return true;
    for (unsigned i = 0; i < length; i++)
        if (recomp_load8(rt, field + i) != recomp_load8(rt, name + i))
            return false;
    return true;
}

typedef enum { PAK_DIRECTORY_LEGACY, PAK_DIRECTORY_CHECK_ID, PAK_DIRECTORY_CHECK_STATUS } PakDirectoryChecks;

static void find_pak_file(Runtime *rt, MipsContext *ctx, uint32_t entry, uint32_t id, PakDirectoryChecks checks) {
    uint32_t stack = mips_reg_sp(ctx), pfs = mips_reg_a0(ctx);
    uint32_t name = mips_reg_a3(ctx), extension = recomp_load32(rt, stack + 16), result = recomp_load32(rt, stack + 20);
    uint16_t company = (uint16_t)mips_reg_a1(ctx);
    uint32_t game = mips_reg_a2(ctx);
    if (checks != PAK_DIRECTORY_LEGACY && !(recomp_load32(rt, pfs) & 1)) {
        mips_reg_v0(ctx) = mips_s32(PFS_ERR_INVALID);
        return;
    }
    int32_t status = checks == PAK_DIRECTORY_LEGACY ? recomp_pak_check_id(rt, pfs, id)
                                                    : recomp_pak_check_id_select_bank(rt, pfs, id);
    if (status == PFS_ERR_NEW_PACK || (checks != PAK_DIRECTORY_LEGACY && status)) {
        mips_reg_v0(ctx) = mips_s32(status);
        return;
    }
    for (int32_t i = 0; i < (int32_t)recomp_load32(rt, pfs + 0x50); i++) {
        status = read_pak_directory_entry(rt, pfs, i, entry);
        if (!status && checks == PAK_DIRECTORY_CHECK_STATUS)
            status = recomp_pak_status(rt, recomp_load32(rt, pfs + 8));
        if (status) {
            mips_reg_v0(ctx) = mips_s32(status);
            return;
        }
        if (recomp_load16(rt, entry + 4) == company && recomp_load32(rt, entry) == game &&
            pak_name_matches(rt, entry + 16, name, 16) && pak_name_matches(rt, entry + 12, extension, 4)) {
            recomp_store32(rt, result, i);
            mips_reg_v0(ctx) = 0;
            return;
        }
    }
    recomp_store32(rt, result, UINT32_MAX);
    mips_reg_v0(ctx) = mips_s32(PFS_ERR_INVALID);
}

// Find the first directory entry matching the game, company and optional name fields.
void recomp_os_pfs_find_file(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t stack = mips_reg_sp(ctx);
    find_pak_file(rt, ctx, stack - 0x50, stack - 0x88, PAK_DIRECTORY_LEGACY);
}

// Find a Controller Pak note using the unoptimized SDK's stack layout.
void recomp_os_pfs_find_file_unoptimized(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t stack = mips_reg_sp(ctx);
    find_pak_file(rt, ctx, stack - 0x28, stack - 0x6c, PAK_DIRECTORY_LEGACY);
}

// Find a Pak note after validating the initialized handle and Pak ID.
void recomp_os_pfs_find_file_checked(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t stack = mips_reg_sp(ctx);
    find_pak_file(rt, ctx, stack - 0x50, stack - 0x88, PAK_DIRECTORY_CHECK_ID);
}

// Find a Pak note and check the accessory status after each directory read.
void recomp_os_pfs_find_file_status(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t stack = mips_reg_sp(ctx);
    find_pak_file(rt, ctx, stack - 0x28, stack - 0x88, PAK_DIRECTORY_CHECK_STATUS);
}

static void count_pak_files(Runtime *rt, MipsContext *ctx, uint32_t entry, uint32_t id, bool check_status) {
    uint32_t pfs = mips_reg_a0(ctx);
    if (!(recomp_load32(rt, pfs) & 1)) {
        mips_reg_v0(ctx) = mips_s32(PFS_ERR_INVALID);
        return;
    }
    int32_t status = check_status ? recomp_pak_check_id_select_bank(rt, pfs, id) : recomp_pak_check_id(rt, pfs, id);
    if (status == PFS_ERR_NEW_PACK || (check_status && status)) {
        mips_reg_v0(ctx) = mips_s32(status);
        return;
    }
    status = recomp_pak_reset_bank(rt, pfs);
    if (status) {
        mips_reg_v0(ctx) = mips_s32(status);
        return;
    }
    uint32_t occupied = 0;
    for (int32_t i = 0; i < (int32_t)recomp_load32(rt, pfs + 0x50); i++) {
        status = read_pak_directory_entry(rt, pfs, i, entry);
        if (status) {
            mips_reg_v0(ctx) = mips_s32(status);
            return;
        }
        if (recomp_load16(rt, entry + 4) && recomp_load32(rt, entry))
            occupied++;
    }
    recomp_store32(rt, mips_reg_a2(ctx), occupied);
    recomp_store32(rt, mips_reg_a1(ctx), recomp_load32(rt, pfs + 0x50));
    mips_reg_v0(ctx) = mips_s32(check_status ? recomp_pak_status(rt, recomp_load32(rt, pfs + 8)) : 0);
}

// Count occupied directory slots and return the guest handle's total slot count.
void recomp_os_pfs_num_files(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t stack = mips_reg_sp(ctx);
    count_pak_files(rt, ctx, stack - 0x40, stack - 0x78, false);
}

// Count Controller Pak notes using the unoptimized SDK's stack layout.
void recomp_os_pfs_num_files_unoptimized(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t stack = mips_reg_sp(ctx);
    count_pak_files(rt, ctx, stack - 0x28, stack - 0x6c, false);
}

// Count occupied directory slots and report the final accessory status.
void recomp_os_pfs_num_files_status(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t stack = mips_reg_sp(ctx);
    count_pak_files(rt, ctx, stack - 0x28, stack - 0x78, true);
}

static int32_t declare_pak_pages(Runtime *rt, MipsContext *ctx, bool clear_pages) {
    uint32_t pfs = mips_reg_a0(ctx), inode = mips_reg_a1(ctx), first_out = mips_reg_a3(ctx);
    uint32_t stack = mips_reg_sp(ctx);
    int32_t requested = (int32_t)mips_reg_a2(ctx);
    uint8_t bank = recomp_load8(rt, stack + 19);
    uint32_t page = bank ? 1 : recomp_load32(rt, pfs + 0x60);
    if (!bank && (page < 4 || page > PAK_PAGE_COUNT))
        return PFS_ERR_INCONSISTENT;
    while (page < 128 && recomp_load16(rt, inode + 2 * page) != 3)
        page++;
    if (page == 128) {
        recomp_store32(rt, first_out, UINT32_MAX);
        return 0;
    }
    uint32_t fill = stack - 0x2c;
    if (clear_pages)
        recomp_fill_ram(rt, fill, 0, PAK_BLOCK_SIZE);
    uint32_t first = page, last = page, count = recomp_load32(rt, stack + 20);
    recomp_store32(rt, count, 1);
    page++;
    while ((int32_t)recomp_load32(rt, count) < requested && page < 128) {
        if (recomp_load16(rt, inode + 2 * page) == 3) {
            recomp_store16(rt, inode + 2 * last, ((uint16_t)bank << 8) | (uint8_t)page);
            if (clear_pages) {
                int32_t status = recomp_pak_clear_page(rt, pfs, last, fill, bank);
                if (status)
                    return status;
            }
            last = page;
            recomp_store32(rt, count, recomp_load32(rt, count) + 1);
        }
        page++;
    }
    recomp_store32(rt, first_out, first);
    if (page == 128 && (int32_t)recomp_load32(rt, count) < requested) {
        recomp_store32(rt, recomp_load32(rt, stack + 24), last);
        return 0;
    }
    recomp_store16(rt, inode + 2 * last, 1);
    int32_t status = clear_pages ? recomp_pak_clear_page(rt, pfs, last, fill, bank) : 0;
    recomp_store32(rt, recomp_load32(rt, stack + 24), 0);
    return status;
}

// Link free pages in the guest inode. The SDK caller writes the inode and its mirror.
void recomp_os_pfs_declare_pages(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_v0(ctx) = mips_s32(declare_pak_pages(rt, ctx, false));
}

// Link free pages and clear the data of each page whose link is complete.
void recomp_os_pfs_declare_pages_clear(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_v0(ctx) = mips_s32(declare_pak_pages(rt, ctx, true));
}

// Release this bank's pages and return the terminating link or the next bank's first page.
void recomp_os_pfs_release_pages(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t pfs = mips_reg_a0(ctx), inode = mips_reg_a1(ctx), stack = mips_reg_sp(ctx);
    uint8_t bank = (uint8_t)mips_reg_a3(ctx);
    uint16_t next = ((uint16_t)bank << 8) | (uint8_t)mips_reg_a2(ctx);
    uint32_t first_data = recomp_load32(rt, pfs + 0x60);
    if (first_data < 4 || first_data > 128) {
        mips_reg_v0(ctx) = mips_s32(PFS_ERR_INCONSISTENT);
        return;
    }
    recomp_store32(rt, stack + 8, mips_reg_a2(ctx));
    recomp_store32(rt, stack + 12, mips_reg_a3(ctx));
    do {
        unsigned page = (uint8_t)next;
        if (page < (bank ? 1u : first_data) || page >= 128) {
            mips_reg_v0(ctx) = mips_s32(PFS_ERR_INCONSISTENT);
            return;
        }
        uint32_t slot = inode + 2 * page;
        next = recomp_load16(rt, slot);
        recomp_store16(rt, slot, 3);
    } while (next >= first_data && (next >> 8) == bank);
    recomp_store16(rt, recomp_load32(rt, stack + 16), next);
    mips_reg_v0(ctx) = 0;
}

static int32_t release_pak_pages_with_sum(Runtime *rt, MipsContext *ctx) {
    uint32_t pfs = mips_reg_a0(ctx), inode = mips_reg_a1(ctx), checksum = mips_reg_a3(ctx);
    uint32_t stack = mips_reg_sp(ctx), output = recomp_load32(rt, stack + 20);
    uint8_t page = (uint8_t)mips_reg_a2(ctx), bank = recomp_load8(rt, stack + 19);
    uint32_t first = recomp_load32(rt, pfs + 0x60);
    if (page >= PAK_PAGE_COUNT || first < 4 || first > PAK_PAGE_COUNT)
        return PFS_ERR_INCONSISTENT;
    uint16_t next = recomp_load16(rt, inode + 2 * page);
    if (next != PAK_END_OF_CHAIN && (uint8_t)next < (next >> 8 ? 1u : first))
        return PFS_ERR_INCONSISTENT;

    recomp_store16(rt, output, next);
    uint32_t scratch = stack - 0x50;
    if (recomp_load32(rt, stack + 24) == 1)
        recomp_store16(rt, inode + 2 * page, PAK_FREE_PAGE);
    int32_t status = recomp_pak_sum_page(rt, pfs, page, checksum, bank, scratch);
    if (status)
        return status;
    if (next == PAK_END_OF_CHAIN)
        return 0;

    if (next >= first) {
        do {
            page = (uint8_t)next;
            if (page >= PAK_PAGE_COUNT)
                return PFS_ERR_INCONSISTENT;
            uint32_t slot = inode + 2 * page;
            next = recomp_load16(rt, slot);
            recomp_store16(rt, slot, PAK_FREE_PAGE);
            status = recomp_pak_sum_page(rt, pfs, page, checksum, bank, scratch);
            if (status)
                return status;
        } while (next >> 8 == bank && next >= first);
    }
    if (next >= first) {
        page = (uint8_t)next;
        if (page >= PAK_PAGE_COUNT)
            return PFS_ERR_INCONSISTENT;
        recomp_store16(rt, inode + 2 * page, PAK_FREE_PAGE);
    }
    recomp_store16(rt, output, next);
    return 0;
}

// Release pages, accumulate their checksum and return the terminating link.
void recomp_os_pfs_release_pages_with_sum(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_v0(ctx) = mips_s32(release_pak_pages_with_sum(rt, ctx));
}
