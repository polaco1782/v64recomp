#include "pak_internal.h"

#include <string.h>

static const uint8_t pak_id_blocks[] = {1, 3, 4, 6};

static void pak_id_checksum(const uint8_t *id, uint16_t *sum, uint16_t *inverse) {
    *sum = *inverse = 0;
    for (unsigned i = 0; i < 28; i += 2) {
        unsigned word = pak_u16(id + i);
        *sum += word;
        *inverse += (uint16_t)~word;
    }
}

static bool pak_id_valid(const uint8_t *id) {
    uint16_t sum, inverse;
    pak_id_checksum(id, &sum, &inverse);
    return sum == pak_u16(id + 28) && inverse == pak_u16(id + 30);
}

void recomp_pak_format(ControllerPak *pak, unsigned port) {
    uint8_t *id = pak->bytes + 32;
    /* A stable identity per port; the checksummed ID is mirrored four times. */
    id[7] = (uint8_t)(port + 1);
    pak_set_u16(id + 24, 1);
    id[26] = 1;
    uint16_t sum, inverse;
    pak_id_checksum(id, &sum, &inverse);
    pak_set_u16(id + 28, sum);
    pak_set_u16(id + 30, inverse);
    for (unsigned i = 1; i < sizeof(pak_id_blocks); i++)
        memcpy(pak->bytes + pak_id_blocks[i] * PAK_BLOCK_SIZE, id, PAK_BLOCK_SIZE);
    for (unsigned page = 5; page < 128; page++)
        pak_set_u16(pak->bytes + 256 + page * 2, 3);
    pak->bytes[257] = (123 * 3) & 255;
    memcpy(pak->bytes + 512, pak->bytes + 256, 256);
}

bool recomp_pak_commit_image(RecompIO *s, ControllerPak *pak, const uint8_t *next, unsigned blocks) {
    if (!recomp_save_image(pak->path, next, PAK_SIZE)) {
        s->stats.persistence_failures++;
        return false;
    }
    memcpy(pak->bytes, next, PAK_SIZE);
    s->stats.pak_writes += blocks;
    return true;
}

bool recomp_pak_save_blocks(RecompIO *s, ControllerPak *pak, unsigned offset, const uint8_t *data, unsigned blocks) {
    uint8_t next[PAK_SIZE];
    memcpy(next, pak->bytes, sizeof(next));
    memcpy(next + offset, data, blocks * PAK_BLOCK_SIZE);
    return recomp_pak_commit_image(s, pak, next, blocks);
}

static void copy_pak_id_block(Runtime *rt, const ControllerPak *pak, unsigned copy, uint8_t *id) {
    memcpy(id, pak->bytes + pak_id_blocks[copy] * PAK_BLOCK_SIZE, PAK_BLOCK_SIZE);
    io(rt)->stats.pak_reads++;
}

static int32_t save_pak_id(Runtime *rt, ControllerPak *pak, const uint8_t *id, unsigned source, bool rebuilt) {
    uint8_t image[PAK_SIZE];
    memcpy(image, pak->bytes, sizeof(image));
    unsigned blocks = 0;
    if (rebuilt) {
        /* On one bank, probe writes to bank one alias bank zero and leave this marker. */
        image[0] = 0x81;
        blocks++;
    }
    for (unsigned i = 0; i < sizeof(pak_id_blocks); i++) {
        if (i == source)
            continue;
        memcpy(image + pak_id_blocks[i] * PAK_BLOCK_SIZE, id, PAK_BLOCK_SIZE);
        blocks++;
    }
    return recomp_pak_commit_image(io(rt), pak, image, blocks) ? 0 : PFS_ERR_CONTRFAIL;
}

static unsigned read_pak_id_backup(Runtime *rt, const ControllerPak *pak, uint8_t *id, uint32_t output) {
    for (unsigned i = 1; i < sizeof(pak_id_blocks); i++) {
        copy_pak_id_block(rt, pak, i, id);
        if (output)
            recomp_copy_to_ram(rt, output, id, PAK_BLOCK_SIZE);
        if (pak_id_valid(id))
            return i;
    }
    return sizeof(pak_id_blocks);
}

bool recomp_pak_directory_valid(const uint8_t *bytes, const uint8_t *inode) {
    bool used[PAK_PAGE_COUNT] = {false};
    for (unsigned slot = 0; slot < PAK_DIRECTORY_ENTRIES; slot++) {
        const uint8_t *note = bytes + (PAK_DIRECTORY_START + slot) * PAK_BLOCK_SIZE;
        bool game = note[0] || note[1] || note[2] || note[3];
        bool company = note[4] || note[5];
        if (!game && !company)
            continue;
        if (!game || !company)
            return false;
        unsigned page = pak_u16(note + 6);
        do {
            if (page < PAK_FIRST_DATA_PAGE || page >= PAK_PAGE_COUNT || used[page])
                return false;
            used[page] = true;
            page = pak_u16(inode + page * 2);
        } while (page != PAK_END_OF_CHAIN);
    }
    for (unsigned page = PAK_FIRST_DATA_PAGE; page < PAK_PAGE_COUNT; page++)
        if (!used[page] && pak_u16(inode + page * 2) != PAK_FREE_PAGE)
            return false;
    return true;
}

static bool pak_filesystem_valid(const uint8_t *bytes) {
    const uint8_t *inode = bytes + PAK_INODE_START * PAK_BLOCK_SIZE;
    return pak_inode_checksum(inode) == inode[1] &&
           !memcmp(inode, bytes + PAK_INODE_MIRROR * PAK_BLOCK_SIZE, PAK_PAGE_SIZE) &&
           recomp_pak_directory_valid(bytes, inode);
}

static void store_pak_id(Runtime *rt, uint32_t pfs, const uint8_t *id) {
    unsigned banks = id[26];
    recomp_copy_to_ram(rt, pfs + 12, id, PAK_BLOCK_SIZE);
    recomp_store32(rt, pfs + 0x4c, id[27]);
    recomp_store32(rt, pfs + 0x50, PAK_DIRECTORY_ENTRIES);
    recomp_store32(rt, pfs + 0x54, PAK_INODE_START);
    recomp_store32(rt, pfs + 0x58, (banks + 1) * PAK_PAGE_BLOCKS);
    recomp_store32(rt, pfs + 0x5c, (2 * banks + 1) * PAK_PAGE_BLOCKS);
    recomp_store32(rt, pfs + 0x60, 2 * banks + 3);
    recomp_store8(rt, pfs + 0x64, banks);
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
        mips_reg_v0(ctx) = mips_s32(rumble_present(s, port) ? PFS_ERR_DEVICE : PFS_ERR_NOPACK);
        return;
    }
    recomp_ram_address(rt, mips_reg_a0(ctx), RECOMP_QUEUE_BYTES);
    recomp_ram_address_write_slow(rt, pfs, 0x68);
    recomp_store(rt, pfs, 0, 4);
    recomp_store(rt, pfs + 4, mips_reg_a0(ctx), 4);
    recomp_store(rt, pfs + 8, port, 4);
    ControllerPak *pak = s->paks[port];
    const uint8_t *id = pak->bytes + PAK_BLOCK_SIZE;
    unsigned backup = 0;
    uint8_t recovered[PAK_BLOCK_SIZE];
    if (!pak_id_valid(id)) {
        backup = read_pak_id_backup(rt, pak, recovered, 0);
        if (backup == sizeof(pak_id_blocks)) {
            recomp_store32(rt, pfs, 4); /* PFS_ID_BROKEN */
            mips_reg_v0(ctx) = mips_s32(PFS_ERR_ID_FATAL);
            return;
        }
        id = recovered;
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
    if (backup) {
        int32_t status = save_pak_id(rt, pak, id, backup, false);
        if (status) {
            mips_reg_v0(ctx) = mips_s32(status);
            return;
        }
        RECOMP_LOG("save", "Controller Pak ID restored from block %u", (unsigned)pak_id_blocks[backup]);
    }
    store_pak_id(rt, pfs, id);
    recomp_copy_to_ram(rt, pfs + 44, pak->bytes + PAK_LABEL_BLOCK * PAK_BLOCK_SIZE, PAK_BLOCK_SIZE);
    recomp_store(rt, pfs + 0x65, 0, 1);
    pak->bank = 0;
    recomp_store(rt, pfs, 1, 4); /* PFS_INITIALIZED */
    RECOMP_LOG("save", "Controller Pak init port=%" PRIu32 " result=ok storage=%s", port,
               pak->path ? pak->path : "memory");
    mips_reg_v0(ctx) = 0;
}

// Write a bitmask identifying controller ports with an accessory attached.
void recomp_os_pfs_is_plug(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    RecompIO *s = io(rt);
    uint8_t mask = 0;
    for (unsigned n = 0; n < s->max_channels; n++)
        if (s->live[n].connected && accessory_present(s, n))
            mask |= (uint8_t)(1u << n);
    recomp_store(rt, mips_reg_a1(ctx), mask, 1);
    mips_reg_v0(ctx) = 0;
}

int32_t recomp_pak_status(Runtime *rt, unsigned port) {
    if (port >= 4)
        return PFS_ERR_INVALID;
    RecompIO *s = io(rt);
    if (pak_present(s, port))
        return 0;
    return rumble_present(s, port) ? PFS_ERR_DEVICE : PFS_ERR_NOPACK;
}

// Return accessory presence or the SDK error status for one port.
void recomp_os_pfs_get_status(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    unsigned port = mips_reg_a1(ctx);
    mips_reg_v0(ctx) = mips_s32(rumble_present(io(rt), port) ? 0 : recomp_pak_status(rt, port));
}

static uint16_t sum_guest_bytes(Runtime *rt, uint32_t address, int32_t length) {
    uint16_t sum = 0;
    for (int32_t i = 0; i < length; i++)
        sum += recomp_load8(rt, address++);
    return sum;
}

// Return the 16-bit sum of the bytes in a guest buffer.
void recomp_os_sumcalc(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_v0(ctx) = mips_s32(sum_guest_bytes(rt, mips_reg_a0(ctx), mips_i32(mips_reg_a1(ctx))));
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
    int32_t status = recomp_pak_status(rt, port);
    if (status)
        return status;
    recomp_ram_address(rt, queue, RECOMP_QUEUE_BYTES);
    return 0;
}

int32_t recomp_pak_select_bank(Runtime *rt, uint32_t pfs, uint8_t bank) {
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
    mips_reg_v0(ctx) = mips_s32(recomp_pak_select_bank(rt, pfs, recomp_load8(rt, pfs + 0x65)));
}

static int32_t change_pak_bank(Runtime *rt, uint32_t pfs, uint8_t bank) {
    int32_t status = recomp_pak_select_bank(rt, pfs, bank);
    if (status == 0)
        recomp_store8(rt, pfs + 0x65, bank);
    return status;
}

// Select the requested Controller Pak bank and record it in the guest handle on success.
void recomp_os_pfs_select_bank(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_v0(ctx) = mips_s32(change_pak_bank(rt, mips_reg_a0(ctx), (uint8_t)mips_reg_a1(ctx)));
}

int32_t recomp_pak_block_status(Runtime *rt, uint32_t queue, unsigned port, unsigned block) {
    int32_t status = pak_transfer_status(rt, queue, port);
    if (status)
        return status;
    if (block > PAK_SIZE / PAK_BLOCK_SIZE)
        return PFS_ERR_INVALID;
    if (block < PAK_SIZE / PAK_BLOCK_SIZE && !pak_memory_selected(io(rt)->paks[port]))
        return PFS_ERR_DEVICE;
    return 0;
}

int32_t recomp_pak_read_block(Runtime *rt, uint32_t queue, unsigned port, unsigned block, uint32_t address) {
    int32_t status = recomp_pak_block_status(rt, queue, port, block);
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

int32_t recomp_pak_sum_page(Runtime *rt, uint32_t pfs, uint8_t page, uint32_t result, uint8_t bank, uint32_t scratch) {
    unsigned block = page * PAK_PAGE_BLOCKS;
    recomp_store8(rt, pfs + 0x65, bank);
    int32_t status = recomp_pak_select_bank(rt, pfs, bank);
    if (status)
        return status;

    for (unsigned i = 0; i < PAK_PAGE_BLOCKS; ++i) {
        status = recomp_pak_read_block(rt, recomp_load32(rt, pfs + 4), recomp_load32(rt, pfs + 8), block + i, scratch);
        if (status)
            break;
        uint16_t sum = sum_guest_bytes(rt, scratch, PAK_BLOCK_SIZE);
        recomp_store16(rt, result, recomp_load16(rt, result) + sum);
    }

    recomp_store8(rt, pfs + 0x65, 0);
    int32_t reset_status = recomp_pak_select_bank(rt, pfs, 0);
    return status ? status : reset_status;
}

// Accumulate a Pak page checksum and restore bank zero after the reads.
void recomp_os_pfs_block_sum(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_v0(ctx) = mips_s32(recomp_pak_sum_page(rt, mips_reg_a0(ctx), (uint8_t)mips_reg_a1(ctx), mips_reg_a2(ctx),
                                                    (uint8_t)mips_reg_a3(ctx), (uint32_t)mips_reg_sp(ctx) - 0x38));
}

// Accumulate a Pak page checksum using the unoptimized SDK's stack buffer.
void recomp_os_pfs_block_sum_unoptimized(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_v0(ctx) = mips_s32(recomp_pak_sum_page(rt, mips_reg_a0(ctx), (uint8_t)mips_reg_a1(ctx), mips_reg_a2(ctx),
                                                    (uint8_t)mips_reg_a3(ctx), (uint32_t)mips_reg_sp(ctx) - 0x28));
}

int32_t recomp_pak_write_data(Runtime *rt, unsigned port, unsigned block, uint32_t address) {
    RecompIO *s = io(rt);
    uint8_t data[PAK_BLOCK_SIZE];
    for (unsigned n = 0; n < PAK_BLOCK_SIZE; n++)
        data[n] = recomp_load8(rt, address + n);
    return recomp_pak_save_blocks(s, s->paks[port], block * PAK_BLOCK_SIZE, data, 1) ? 0 : PFS_ERR_CONTRFAIL;
}

static int32_t read_controller_block(Runtime *rt, uint32_t queue, unsigned port, uint16_t block, uint32_t address) {
    if (rumble_present(io(rt), port)) {
        uint8_t data[PAK_BLOCK_SIZE];
        recomp_ram_address(rt, queue, RECOMP_QUEUE_BYTES);
        if (!recomp_rumble_block(rt, &io(rt)->rumble[port], block * PAK_BLOCK_SIZE, NULL, data))
            return PFS_ERR_DEVICE;
        recomp_copy_to_ram(rt, address, data, sizeof(data));
        return 0;
    }
    return recomp_pak_read_block(rt, queue, port, block, address);
}

// Read a Controller Pak block or its bank register into guest memory.
void recomp_os_cont_ram_read(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_v0(ctx) = mips_s32(
        read_controller_block(rt, mips_reg_a0(ctx), mips_reg_a1(ctx), (uint16_t)mips_reg_a2(ctx), mips_reg_a3(ctx)));
}

static int32_t write_pak_block(Runtime *rt, uint32_t queue, unsigned port, uint16_t block, uint32_t address,
                               bool force) {
    if (block > 0 && block < 7 && !force)
        return 0;
    if (rumble_present(io(rt), port)) {
        uint8_t data[PAK_BLOCK_SIZE];
        recomp_ram_address(rt, queue, RECOMP_QUEUE_BYTES);
        for (unsigned n = 0; n < sizeof(data); n++)
            data[n] = recomp_load8(rt, address + n);
        return recomp_rumble_block(rt, &io(rt)->rumble[port], block * PAK_BLOCK_SIZE, data, NULL) ? 0 : PFS_ERR_DEVICE;
    }
    int32_t status = recomp_pak_block_status(rt, queue, port, block);
    if (!status) {
        if (block == PAK_SIZE / PAK_BLOCK_SIZE)
            io(rt)->paks[port]->bank = recomp_load8(rt, address);
        else
            status = recomp_pak_write_data(rt, port, block, address);
    }
    return status;
}

// Write a Controller Pak block or bank register, honoring the force flag for protected blocks.
void recomp_os_cont_ram_write(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    uint16_t block = (uint16_t)mips_reg_a2(ctx);
    bool force = block > 0 && block < 7 && recomp_load32(rt, (uint32_t)mips_reg_sp(ctx) + 16) == 1;
    mips_reg_v0(ctx) =
        mips_s32(write_pak_block(rt, mips_reg_a0(ctx), mips_reg_a1(ctx), block, mips_reg_a3(ctx), force));
}

int32_t recomp_pak_clear_page(Runtime *rt, uint32_t pfs, uint32_t page, uint32_t fill, uint8_t bank) {
    recomp_store8(rt, pfs + 0x65, bank);
    int32_t status = recomp_pak_select_bank(rt, pfs, bank);
    if (status)
        return status;

    for (unsigned i = 0; i < PAK_PAGE_BLOCKS; ++i) {
        uint16_t block = (uint16_t)(page * PAK_PAGE_BLOCKS + i);
        if (write_pak_block(rt, recomp_load32(rt, pfs + 4), recomp_load32(rt, pfs + 8), block, fill, false))
            break;
    }
    /* The SDK returns the reset status even when a block write stops the loop. */
    recomp_store8(rt, pfs + 0x65, 0);
    return recomp_pak_select_bank(rt, pfs, 0);
}

// Fill each block of a Pak page with the same 32 bytes, then select bank zero.
void recomp_os_pfs_clear_page(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_v0(ctx) = mips_s32(
        recomp_pak_clear_page(rt, mips_reg_a0(ctx), mips_reg_a1(ctx), mips_reg_a2(ctx), (uint8_t)mips_reg_a3(ctx)));
}

int32_t recomp_pak_reset_bank(Runtime *rt, uint32_t pfs) {
    if (!recomp_load8(rt, pfs + 0x65))
        return 0;
    /* These SDKs clear activebank even when selecting bank zero fails. */
    recomp_store8(rt, pfs + 0x65, 0);
    return recomp_pak_select_bank(rt, pfs, 0);
}

int32_t recomp_pak_reset_file_bank(Runtime *rt, uint32_t pfs, bool later_sdk) {
    if (!later_sdk)
        return recomp_pak_reset_bank(rt, pfs);
    return recomp_load8(rt, pfs + 0x65) ? change_pak_bank(rt, pfs, 0) : 0;
}

static int32_t pak_id_device(Runtime *rt, uint32_t pfs, ControllerPak **pak) {
    unsigned port = recomp_load32(rt, pfs + 8);
    int32_t status = recomp_pak_block_status(rt, recomp_load32(rt, pfs + 4), port, pak_id_blocks[0]);
    if (!status)
        *pak = io(rt)->paks[port];
    return status;
}

static int32_t recover_pak_id(Runtime *rt, uint32_t pfs, uint8_t *id, uint32_t output) {
    ControllerPak *pak;
    int32_t status = pak_id_device(rt, pfs, &pak);
    if (status)
        return status;
    unsigned source = read_pak_id_backup(rt, pak, id, output);
    return source < sizeof(pak_id_blocks) ? save_pak_id(rt, pak, id, source, false) : PFS_ERR_ID_FATAL;
}

static int32_t rebuild_pak_id(Runtime *rt, uint32_t pfs, uint8_t *id, uint32_t output, bool later_sdk) {
    int32_t status = 0;
    if (!later_sdk) {
        status = recomp_pak_reset_bank(rt, pfs);
        if (status)
            return status;
    }
    uint32_t count = recomp_cpu_count_at(rt, recomp_count64(rt));
    memset(id, 0xff, 4);
    pak_set_u16(id + 4, count >> 16);
    pak_set_u16(id + 6, count);
    if (output)
        recomp_copy_to_ram(rt, output, id, 24);
    /* The SDK selects bank zero for its first probe even when the handle already records zero. */
    status = later_sdk ? change_pak_bank(rt, pfs, 0) : recomp_pak_select_bank(rt, pfs, 0);
    if (status)
        return status;
    ControllerPak *pak = io(rt)->paks[recomp_load32(rt, pfs + 8)];
    /* A configured Controller Pak has one bank. Preserve the serial suffix and version. */
    id[25] |= 1;
    id[26] = 1;
    uint16_t sum, inverse;
    pak_id_checksum(id, &sum, &inverse);
    pak_set_u16(id + 28, sum);
    pak_set_u16(id + 30, inverse);
    if (output)
        recomp_copy_to_ram(rt, output + 24, id + 24, PAK_BLOCK_SIZE - 24);
    return save_pak_id(rt, pak, id, sizeof(pak_id_blocks), true);
}

static int32_t load_pak_id(Runtime *rt, uint32_t pfs, bool later_sdk, bool rebuild_bad_checksum) {
    int32_t status = recomp_pak_reset_file_bank(rt, pfs, later_sdk);
    if (status)
        return status;
    ControllerPak *pak;
    status = pak_id_device(rt, pfs, &pak);
    if (status)
        return status;
    uint8_t id[PAK_BLOCK_SIZE];
    copy_pak_id_block(rt, pak, 0, id);
    if (!pak_id_valid(id))
        status = recover_pak_id(rt, pfs, id, 0);
    if ((status == PFS_ERR_ID_FATAL && rebuild_bad_checksum) || (!status && !(id[25] & 1)))
        status = rebuild_pak_id(rt, pfs, id, 0, later_sdk);
    if (status)
        return status;

    store_pak_id(rt, pfs, id);
    return recomp_pak_read_block(rt, recomp_load32(rt, pfs + 4), recomp_load32(rt, pfs + 8), PAK_LABEL_BLOCK, pfs + 44);
}

int32_t recomp_pak_get_id(Runtime *rt, uint32_t pfs, bool later_sdk) {
    return load_pak_id(rt, pfs, later_sdk, true);
}

// Initialize through the SDK's SI access queue and run its filesystem checker after reading the label.
void recomp_os_pfs_init_pak_with_checker(Runtime *rt, MipsContext *ctx, RecompFunction acquire,
                                         RecompFunction get_status, RecompFunction release, RecompFunction checker) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t queue = mips_reg_a0(ctx), pfs = mips_reg_a1(ctx), port = mips_reg_a2(ctx);
    uint64_t sp = mips_reg_sp(ctx);
    mips_reg_sp(ctx) = mips_s32((uint32_t)sp - 0x68);
    acquire(rt, ctx);
    mips_reg_a0(ctx) = mips_s32(queue);
    mips_reg_a1(ctx) = mips_s32(port);
    get_status(rt, ctx);
    int32_t status = mips_i32(mips_reg_v0(ctx));
    release(rt, ctx);
    if (!status) {
        recomp_store32(rt, pfs + 4, queue);
        recomp_store32(rt, pfs + 8, port);
        recomp_store32(rt, pfs, 0);
        recomp_store8(rt, pfs + 0x65, 0);
        status = recomp_pak_select_bank(rt, pfs, 0);
    }
    if (!status)
        status = load_pak_id(rt, pfs, false, false);
    if (!status) {
        mips_reg_a0(ctx) = mips_s32(pfs);
        checker(rt, ctx);
        status = mips_i32(mips_reg_v0(ctx));
        recomp_store32(rt, pfs, recomp_load32(rt, pfs) | 1);
    }
    mips_reg_sp(ctx) = sp;
    mips_reg_v0(ctx) = mips_s32(status);
}

static void check_pak_id_copies(Runtime *rt, MipsContext *ctx, bool later_sdk) {
    uint32_t pfs = mips_reg_a0(ctx);
    uint8_t id[PAK_BLOCK_SIZE];
    int32_t status = recomp_pak_reset_file_bank(rt, pfs, later_sdk);
    if (!status)
        status = recover_pak_id(rt, pfs, id, mips_reg_a1(ctx));
    mips_reg_v0(ctx) = mips_s32(status);
}

// Restore the primary ID and its mirrors from the first valid backup.
void recomp_os_pfs_check_pack_id(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    check_pak_id_copies(rt, ctx, false);
}

// Restore the ID backups using the later SDK's bank-selection semantics.
void recomp_os_pfs_check_pack_id_select_bank(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    check_pak_id_copies(rt, ctx, true);
}

static void repair_pak_id_block(Runtime *rt, MipsContext *ctx, bool later_sdk) {
    uint8_t id[PAK_BLOCK_SIZE];
    uint32_t source = mips_reg_a1(ctx);
    for (unsigned i = 0; i < sizeof(id); i++)
        id[i] = recomp_load8(rt, source + i);
    mips_reg_v0(ctx) = mips_s32(rebuild_pak_id(rt, mips_reg_a0(ctx), id, mips_reg_a2(ctx), later_sdk));
}

// Rebuild all four Pak IDs using the current counter and the verified single-bank layout.
void recomp_os_pfs_repair_pack_id(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    repair_pak_id_block(rt, ctx, false);
}

// Rebuild the Pak ID with the later SDK's bank-selection semantics.
void recomp_os_pfs_repair_pack_id_select_bank(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    repair_pak_id_block(rt, ctx, true);
}

// Read or repair the ID and populate the Pak handle's label and layout.
void recomp_os_pfs_get_id(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_v0(ctx) = mips_s32(recomp_pak_get_id(rt, mips_reg_a0(ctx), false));
}

// Read or repair the ID using the later SDK's bank-selection semantics.
void recomp_os_pfs_get_id_select_bank(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_v0(ctx) = mips_s32(recomp_pak_get_id(rt, mips_reg_a0(ctx), true));
}

// Refresh the Pak handle and clear its broken-ID flag on success.
void recomp_os_pfs_repair_id(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t pfs = mips_reg_a0(ctx);
    uint32_t flags = recomp_load32(rt, pfs);
    int32_t status = (flags & 5) ? recomp_pak_get_id(rt, pfs, true) : PFS_ERR_INVALID;
    if (!status)
        recomp_store32(rt, pfs, flags & ~UINT32_C(4));
    mips_reg_v0(ctx) = mips_s32(status);
}

static int32_t read_pak_id(Runtime *rt, uint32_t pfs, uint32_t scratch) {
    uint32_t queue = recomp_load32(rt, pfs + 4), port = recomp_load32(rt, pfs + 8);
    int32_t status = recomp_pak_read_block(rt, queue, port, 1, scratch);
    if (status == PFS_ERR_NEW_PACK)
        status = recomp_pak_read_block(rt, queue, port, 1, scratch);
    if (status)
        return status;
    for (unsigned n = 0; n < PAK_BLOCK_SIZE; n++)
        if (recomp_load8(rt, pfs + 12 + n) != recomp_load8(rt, scratch + n))
            return PFS_ERR_NEW_PACK;
    return 0;
}

int32_t recomp_pak_check_id(Runtime *rt, uint32_t pfs, uint32_t scratch) {
    int32_t status = recomp_pak_reset_bank(rt, pfs);
    return status ? status : read_pak_id(rt, pfs, scratch);
}

int32_t recomp_pak_check_id_select_bank(Runtime *rt, uint32_t pfs, uint32_t scratch) {
    if (recomp_load8(rt, pfs + 0x65)) {
        int32_t status = change_pak_bank(rt, pfs, 0);
        if (status == PFS_ERR_NEW_PACK)
            status = change_pak_bank(rt, pfs, 0);
        if (status)
            return status;
    }
    return read_pak_id(rt, pfs, scratch);
}

bool recomp_pak_inode_layout(Runtime *rt, uint32_t pfs) {
    return recomp_load32(rt, pfs + 0x54) == PAK_INODE_START && recomp_load32(rt, pfs + 0x58) == PAK_INODE_MIRROR &&
           recomp_load32(rt, pfs + 0x60) == PAK_FIRST_DATA_PAGE && recomp_load8(rt, pfs + 0x64) == 1;
}

static int32_t load_pak_inode(Runtime *rt, ControllerPak *pak, uint32_t address, bool verify, bool cached_sdk) {
    const unsigned primary_offset = PAK_INODE_START * PAK_BLOCK_SIZE;
    const unsigned mirror_offset = PAK_INODE_MIRROR * PAK_BLOCK_SIZE;
    const uint8_t *primary = pak->bytes + primary_offset;
    const uint8_t *mirror = pak->bytes + mirror_offset;
    const uint8_t *source = primary;
    unsigned repair_offset = mirror_offset;
    bool valid = true;
    RecompIO *s = io(rt);
    s->stats.pak_reads += PAK_PAGE_BLOCKS;
    if (verify) {
        uint8_t sum = pak_inode_checksum(primary);
        if (sum != primary[1]) {
            s->stats.pak_reads += PAK_PAGE_BLOCKS;
            source = mirror;
            repair_offset = primary_offset;
            /* The earlier SDK compares the mirror header to the primary data sum. */
            valid = (cached_sdk ? pak_inode_checksum(mirror) : sum) == mirror[1];
        }
        /* The SDK returns the table even if rebuilding its other copy fails. */
        if (valid && (!cached_sdk || source == mirror) && memcmp(primary, mirror, PAK_PAGE_SIZE))
            recomp_pak_save_blocks(s, pak, repair_offset, source, PAK_PAGE_BLOCKS);
    }
    uint8_t table[PAK_PAGE_SIZE];
    memcpy(table, source, sizeof(table));
    for (unsigned i = 0; i < sizeof(table); i += PAK_BLOCK_SIZE)
        recomp_copy_to_ram(rt, address + i, table + i, PAK_BLOCK_SIZE);
    return valid ? 0 : PFS_ERR_INCONSISTENT;
}

static int32_t store_pak_inode(Runtime *rt, ControllerPak *pak, const uint8_t *table) {
    uint8_t image[PAK_SIZE];
    memcpy(image, pak->bytes, sizeof(image));
    memcpy(image + PAK_INODE_START * PAK_BLOCK_SIZE, table, PAK_PAGE_SIZE);
    memcpy(image + PAK_INODE_MIRROR * PAK_BLOCK_SIZE, table, PAK_PAGE_SIZE);
    return recomp_pak_commit_image(io(rt), pak, image, 2 * PAK_PAGE_BLOCKS) ? 0 : PFS_ERR_CONTRFAIL;
}

static int32_t transfer_pak_inode(Runtime *rt, MipsContext *ctx, bool cached_sdk) {
    uint32_t pfs = mips_reg_a0(ctx), address = mips_reg_a1(ctx);
    uint8_t mode = mips_reg_a2(ctx), bank = mips_reg_a3(ctx);
    int32_t status = 0;
    if (recomp_load8(rt, pfs + 0x65))
        status = cached_sdk ? change_pak_bank(rt, pfs, 0) : recomp_pak_reset_bank(rt, pfs);
    if (status)
        return status;
    if (bank || !recomp_pak_inode_layout(rt, pfs))
        return PFS_ERR_INCONSISTENT;
    uint8_t table[PAK_PAGE_SIZE];
    if (mode == 1) {
        for (unsigned i = 0; i < sizeof(table); i++)
            table[i] = recomp_load8(rt, address + i);
        table[1] = pak_inode_checksum(table);
        recomp_store8(rt, address + 1, table[1]);
    }
    unsigned port = recomp_load32(rt, pfs + 8);
    status = recomp_pak_block_status(rt, recomp_load32(rt, pfs + 4), port, PAK_INODE_START);
    if (status)
        return status;
    ControllerPak *pak = io(rt)->paks[port];
    return mode == 1 ? store_pak_inode(rt, pak, table) : load_pak_inode(rt, pak, address, mode == 0, cached_sdk);
}

// Read, repair or write the Controller Pak inode table and its mirror.
void recomp_os_pfs_rw_inode(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_v0(ctx) = mips_s32(transfer_pak_inode(rt, ctx, false));
}

// Read the current Pak inode and validate its backup using the later SDK's checksum rule.
void recomp_os_pfs_rw_inode_cached_sdk(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_v0(ctx) = mips_s32(transfer_pak_inode(rt, ctx, true));
}

void recomp_os_check_id(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_v0(ctx) = mips_s32(recomp_pak_check_id(rt, mips_reg_a0(ctx), (uint32_t)mips_reg_sp(ctx) - 0x28));
}

void recomp_os_check_id_unoptimized(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t pfs = mips_reg_a0(ctx), stack = (uint32_t)mips_reg_sp(ctx);
    recomp_store32(rt, stack, pfs);
    mips_reg_v0(ctx) = mips_s32(recomp_pak_check_id(rt, pfs, stack - 0x24));
}

// Check the Pak ID using a bank change that updates the handle on success.
void recomp_os_check_id_select_bank(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_v0(ctx) =
        mips_s32(recomp_pak_check_id_select_bank(rt, mips_reg_a0(ctx), (uint32_t)mips_reg_sp(ctx) - 0x20));
}

static int32_t probe_transfer_pak(Runtime *rt, unsigned port) {
    int32_t status = recomp_pak_status(rt, port);
    return status ? status : PFS_ERR_DEVICE;
}

static int32_t initialize_transfer_pak(Runtime *rt, uint32_t pfs, unsigned port) {
    recomp_store32(rt, pfs, 0);
    return probe_transfer_pak(rt, port);
}

// Probe for a Transfer Pak using the configured accessory type.
void recomp_os_gbpak_init(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_v0(ctx) = mips_s32(initialize_transfer_pak(rt, mips_reg_a1(ctx), mips_reg_a2(ctx)));
}

// Recheck the accessory without changing the caller's status byte on probe failure.
void recomp_os_gbpak_get_status(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t pfs = mips_reg_a0(ctx);
    unsigned port = recomp_load32(rt, pfs + 8);
    int32_t status = probe_transfer_pak(rt, port);
    if (status == PFS_ERR_DEVICE && pak_present(io(rt), port) && io(rt)->paks[port]->bank == 0x84) {
        /* The SDK would skip the probe and read the out-of-range Transfer Pak status block. */
        status = PFS_ERR_INVALID;
    } else {
        recomp_store32(rt, pfs, 0);
    }
    mips_reg_v0(ctx) = mips_s32(status);
}

static int32_t set_transfer_pak_bank(Runtime *rt, uint32_t pfs, uint8_t bank, uint32_t stack) {
    if (bank >= 3)
        return PFS_ERR_INVALID;
    uint32_t data = stack - 0x28;
    recomp_fill_ram(rt, data, bank, PAK_BLOCK_SIZE);
    int32_t status = write_pak_block(rt, recomp_load32(rt, pfs + 4), recomp_load32(rt, pfs + 8), 0x500, data, false);
    if (status == PFS_ERR_NEW_PACK) {
        status = initialize_transfer_pak(rt, pfs, recomp_load32(rt, pfs + 8));
        if (!status) {
            status = write_pak_block(rt, recomp_load32(rt, pfs + 4), recomp_load32(rt, pfs + 8), 0x500, data, false);
            if (status == PFS_ERR_NEW_PACK)
                status = PFS_ERR_CONTRFAIL;
        }
    }
    if (!status)
        recomp_store8(rt, pfs + 0x64, bank);
    return status;
}

// Select a Transfer Pak bank through the controller block service.
void recomp_os_gbpak_set_bank(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_v0(ctx) =
        mips_s32(set_transfer_pak_bank(rt, mips_reg_a0(ctx), (uint8_t)mips_reg_a1(ctx), mips_reg_sp(ctx)));
}

static int32_t transfer_pak_blocks(Runtime *rt, MipsContext *ctx) {
    uint32_t pfs = mips_reg_a0(ctx), stack = mips_reg_sp(ctx), data = mips_reg_a3(ctx);
    uint16_t address = mips_reg_a2(ctx);
    bool write = (uint16_t)mips_reg_a1(ctx) == 1;
    uint8_t bank = address >> 14;
    int32_t status;
    if (recomp_load8(rt, pfs + 0x64) != bank) {
        status = set_transfer_pak_bank(rt, pfs, bank, stack - 0x40);
        recomp_store32(rt, stack - 8, (uint32_t)status);
        if (status)
            return status;
    } else {
        /* With the bank already selected, a short request returns the SDK's saved status word. */
        status = mips_i32(recomp_load32(rt, stack - 8));
    }

    unsigned blocks = recomp_load16(rt, stack + 18) / PAK_BLOCK_SIZE;
    uint16_t block = (address | 0xc000u) / PAK_BLOCK_SIZE;
    for (unsigned i = 0; i < blocks; i++, data += PAK_BLOCK_SIZE) {
        uint32_t queue = recomp_load32(rt, pfs + 4);
        unsigned port = recomp_load32(rt, pfs + 8);
        status = write ? write_pak_block(rt, queue, port, block, data, false)
                       : read_controller_block(rt, queue, port, block, data);
        if (status)
            break;
        if (++block == 0x800 && i + 1 < blocks) {
            status = set_transfer_pak_bank(rt, pfs, ++bank, stack - 0x40);
            if (status)
                break;
            block = 0x600;
        }
    }
    return status == PFS_ERR_NEW_PACK ? PFS_ERR_CONTRFAIL : status;
}

// Read or write Transfer Pak blocks through the native controller block service.
void recomp_os_gbpak_read_write(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_v0(ctx) = mips_s32(transfer_pak_blocks(rt, ctx));
}
