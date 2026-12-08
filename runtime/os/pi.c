#include "platform_internal.h"

bool recomp_pi_rom_range(Runtime *rt, uint32_t *offset, uint32_t bytes) {
    /* libultra ORs the device offset with osRomBase and writes its physical
     * address to PI_CART_ADDR. Some linkers tag ROM offsets with KSEG0. */
    if (recomp_direct_address(*offset))
        *offset &= UINT32_C(0x1fffffff);
    if (*offset >= UINT32_C(0x10000000) && *offset < UINT32_C(0x20000000))
        *offset -= UINT32_C(0x10000000);
    return rt->rom && *offset <= rt->rom_size && bytes <= rt->rom_size - *offset;
}

/* A PI code load can target an RDRAM buffer mapped through the guest TLB.
 * Require contiguous backing for the whole image and a fresh DMA after a remap. */
void recomp_pi_refresh_code_mappings(Runtime *rt) {
    RecompPlatform *p = rt->platform;
    if (!p || !p->has_tlb_code)
        return;
    for (size_t i = 0; i < p->config.code_load_count; i++) {
        const RecompBootLoad *s = &p->config.code_loads[i];
        if (s->vram < 0xc0000000)
            continue;
        uint32_t base = recomp_probe_tlb(rt, s->vram);
        if ((uint64_t)base + s->size > rt->rdram_size)
            base = UINT32_MAX;
        for (uint32_t step = 0x1000 - (s->vram & 0xfff); base != UINT32_MAX && step < s->size; step += 0x1000) {
            if (recomp_probe_tlb(rt, s->vram + step) != base + step)
                base = UINT32_MAX;
        }
        if (base != p->code_load_state[i].physical) {
            p->code_load_state[i].physical = base;
            p->code_load_state[i].received = 0;
            rt->section_loaded[s->section] = false;
        }
    }
}

static void code_loaded(Runtime *rt, uint32_t physical, uint32_t offset, uint32_t size) {
    if (!rt->platform)
        return;
    RecompPlatform *p = platform(rt);
    for (size_t i = 0; i < p->config.code_load_count; i++) {
        const RecompBootLoad *s = &p->config.code_loads[i];
        uint32_t base = p->code_load_state[i].physical;
        if (base == UINT32_MAX)
            continue;
        uint64_t end = (uint64_t)physical + size, section_end = (uint64_t)base + s->size;
        if (physical >= section_end || base >= end)
            continue;
        uint32_t first = physical > base ? physical : base;
        uint32_t last = end < section_end ? (uint32_t)end : (uint32_t)section_end;
        rt->section_loaded[s->section] = false;
        if ((uint64_t)offset + first - physical != (uint64_t)s->rom_offset + first - base) {
            p->code_load_state[i].received = 0;
            continue;
        }
        if (first == base)
            p->code_load_state[i].received = 0;
        if (first - base == p->code_load_state[i].received)
            p->code_load_state[i].received += last - first;
        else
            p->code_load_state[i].received = 0;
        if (p->code_load_state[i].received == s->size)
            rt->section_loaded[s->section] = true;
        if (rt->section_loaded[s->section])
            RECOMP_LOG("game", "code section=%" PRIu32 " loaded ram=0x%08" PRIx32 " rom=0x%08" PRIx32 " bytes=%" PRIu32,
                       s->section, s->vram, s->rom_offset, s->size);
    }
}

/* No cartridge device drives domain 1 address 3. The low address halfword
 * remains on the PI bus until the next page address is selected. */
static bool read_unmapped_pi(Runtime *rt, uint32_t cart, uint32_t address, uint32_t size) {
    if (cart < 0x1fd00000 || cart > 0x1fffffff || !size || size > 0x20000000 - cart)
        return false;
    uint32_t ram = recomp_dma_address(rt, address, size, true);
    uint32_t page_mask = (4u << rt->pi_timing[0][2]) - 1;
    uint16_t latch = (uint16_t)(cart & ~1u);
    for (uint32_t i = 0; i < size; i++) {
        if (!((cart + i) & page_mask))
            latch = (uint16_t)(cart + i);
        recomp_ram_store8(rt->rdram, ram + i, (uint8_t)(i & 1 ? latch : latch >> 8));
    }
    return true;
}

static void persist_sram(RecompPlatform *p, uint32_t offset) {
    if (!p->config.sram_path)
        return;
    if (!recomp_save_image(p->config.sram_path, p->sram, p->config.sram_size)) {
        RECOMP_LOG("save", "SRAM persist path=%s failed", p->config.sram_path);
        recomp_fail("cannot persist SRAM save", offset);
    }
    RECOMP_LOG("save", "SRAM persist path=%s bytes=%" PRIu32 " result=ok", p->config.sram_path, p->config.sram_size);
}

static void transfer_sram(Runtime *rt, uint32_t physical, uint32_t offset, uint32_t size, bool write) {
    RecompPlatform *p = platform(rt);
    if (!size || offset > p->config.sram_size || size > p->config.sram_size - offset)
        recomp_fail("SRAM DMA outside cartridge save", offset);
    RECOMP_LOG("save", "SRAM %s offset=0x%08" PRIx32 " ram=0x%08" PRIx32 " bytes=%" PRIu32 " path=%s",
               write ? "write" : "read", offset, physical, size, p->config.sram_path ? p->config.sram_path : "memory");
    if (!write)
        recomp_copy_to_physical(rt, physical, p->sram + offset, size);
    else {
        recomp_copy_from_physical(rt, p->sram + offset, physical, size);
        persist_sram(p, offset);
    }
    RECOMP_LOG("save", "SRAM transfer complete");
}

void recomp_pi_service(Runtime *rt) {
    RecompPlatform *p = platform(rt);
    if (p->pi_created) {
        /* The native PI service replaces the privileged manager thread. */
        for (unsigned i = 0; i < 256; i++) {
            /* The manager receives a command before waiting for the bus token.
             * A later high-priority jam cannot overtake that pending request. */
            if (!p->pi_request_pending) {
                if (recomp_queue_peek(rt, p->pi_queue, &p->pi_request))
                    break;
                recomp_queue_recv(rt, p->pi_queue, 0, RECOMP_MESG_NOBLOCK);
                p->pi_request_pending = true;
            }
            if (recomp_queue_recv(rt, p->pi_access_queue, 0, RECOMP_MESG_NOBLOCK))
                break;
            uint32_t mb = p->pi_request;
            p->pi_request_pending = false;
            recomp_ram_address(rt, mb, 20);
            uint32_t address = (uint32_t)recomp_load(rt, mb + 8, 4);
            uint32_t offset = (uint32_t)recomp_load(rt, mb + 12, 4);
            uint32_t size = (uint32_t)recomp_load(rt, mb + 16, 4);
            uint32_t queue = (uint32_t)recomp_load(rt, mb + 4, 4);
            uint32_t type = (uint32_t)recomp_load(rt, mb, 2);
            uint32_t handle = type == 15 || type == 16 ? (uint32_t)recomp_load(rt, mb + 20, 4) : 0;
            uint32_t base = handle ? (uint32_t)recomp_load(rt, handle + 12, 4) : UINT32_C(0xb0000000);
            uint32_t cart = (base | offset) & 0x1fffffff;
            if ((type == 15 || type == 11) && read_unmapped_pi(rt, cart, address, size)) {
                /* Normal queue completion below also applies to an undriven read. */
            } else if (recomp_flash_matches_handle(p, handle, base)) {
                recomp_flash_dma(rt, address, offset, size, type == 16);
            } else if ((base & UINT32_C(0x1fff0000)) == UINT32_C(0x08000000) && p->sram) {
                offset = ((base | offset) & UINT32_C(0x1fffffff)) - UINT32_C(0x08000000);
                if (type != 15 && type != 16)
                    recomp_fail("unsupported SRAM DMA direction", mb);
                transfer_sram(rt, recomp_dma_address(rt, address, size, type == 15), offset, size, type == 16);
            } else {
                if ((type != 11 && type != 15) || base != UINT32_C(0xb0000000) || !size ||
                    !recomp_pi_rom_range(rt, &offset, size))
                    recomp_fail("unsupported/corrupt queued PI transfer", mb);
                uint32_t physical = recomp_dma_address(rt, address, size, true);
                recomp_copy_to_physical(rt, physical, rt->rom + offset, size);
                code_loaded(rt, physical, offset, size);
                RECOMP_LOG_SAMPLED("dma",
                                   "ROM read offset=0x%08" PRIx32 " ram=0x%08" PRIx32 " bytes=%" PRIu32
                                   " completion_queue=0x%08" PRIx32,
                                   offset, address, size, queue);
            }
            RECOMP_STAT_ADD(rt, pi_transfers, 1);
            RECOMP_STAT_ADD(rt, pi_bytes, size);
            if (queue)
                (void)recomp_queue_send(rt, queue, mb, RECOMP_MESG_NOBLOCK, false);
            (void)recomp_queue_send(rt, p->pi_access_queue, 0, RECOMP_MESG_NOBLOCK, false);
        }
    }
}

typedef struct PiSubmission {
    uint32_t message;
    int32_t result;
} PiSubmission;

static void submit_pi_on_host(Runtime *rt, void *opaque) {
    PiSubmission *submission = opaque;
    uint32_t mb = submission->message;
    submission->result =
        recomp_queue_send(rt, platform(rt)->pi_queue, mb, RECOMP_MESG_NOBLOCK, recomp_load(rt, mb + 2, 1) == 1);
    /* The native service replaces the high-priority PI manager. Run it before
     * returning to guest code: waiting until a scheduler checkpoint can let an
     * SP task snapshot sample buffers whose ROM transfers are still queued.
     * Enqueue and service on the owner so queue wakeups cannot preempt between
     * them or reenter the service while it is updating a transfer. */
    if (!submission->result)
        recomp_pi_service(rt);
}

static int32_t submit_pi(Runtime *rt, uint32_t mb) {
    PiSubmission submission = {.message = mb};
    recomp_on_host(rt, submit_pi_on_host, &submission);
    return submission.result;
}

/* __createSpeedParam is private to osInitialize. At cartridge boot IPL2
 * has configured domain 1 from the ROM header. Domain 2 is at reset. */
void recomp_os_create_speed_param(Runtime *rt, MipsContext *ctx, uint32_t cart_type, uint32_t dom2_type) {
    RECOMP_TRACE_OS(rt, ctx);
    if (platform(rt)->initialized)
        recomp_fail("PI timing initialization after OS startup", ctx->pc);
    uint32_t types[] = {cart_type, dom2_type};
    for (unsigned domain = 0; domain < 2; domain++) {
        uint32_t type = types[domain];
        const uint8_t *timing = rt->pi_timing[domain];
        recomp_store8(rt, type, 7);
        recomp_store8(rt, type + 1, timing[0]);
        recomp_store8(rt, type + 2, timing[2]);
        recomp_store8(rt, type + 3, timing[3]);
        recomp_store8(rt, type + 4, timing[1]);
    }
}

void recomp_os_create_speed_param_handles(Runtime *rt, MipsContext *ctx, uint32_t cart, uint32_t dom2) {
    recomp_os_create_speed_param(rt, ctx, cart + 4, dom2 + 4);
}

static void rom_handle(Runtime *rt, MipsContext *ctx, uint32_t handle, bool drive) {
    if (!handle)
        recomp_fail("SDK ROM handle storage not configured", ctx->pc);
    if (!recomp_load(rt, handle + 12, 4)) {
        recomp_ram_address(rt, handle, 0x74);
        recomp_store(rt, handle + 4, drive ? 1 : 0, 1);
        recomp_store(rt, handle + 5, rt->rom[3], 1);
        recomp_store(rt, handle + 6, rt->rom[1] & 15, 1);
        recomp_store(rt, handle + 7, rt->rom[1] >> 4, 1);
        recomp_store(rt, handle + 8, rt->rom[2], 1);
        recomp_store(rt, handle + 12, drive ? 0xa6000000 : 0xb0000000, 4);
    }
    mips_reg_v0(ctx) = mips_s32(handle);
}

// Initialize the cartridge ROM's PI handle on first use and return its guest address.
void recomp_os_cart_rom_init(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    rom_handle(rt, ctx, platform(rt)->config.cart_handle, false);
}

// Initialize the disk drive ROM's PI handle on first use and return its guest address.
void recomp_os_drive_rom_init(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    rom_handle(rt, ctx, platform(rt)->config.drive_handle, true);
}

static void init_linked_rom_handle(Runtime *rt, MipsContext *ctx, uint32_t handle, uint32_t table_head, bool drive,
                                   bool clear_speed) {
    uint32_t base = drive ? UINT32_C(0xa6000000) : UINT32_C(0xb0000000);
    if (recomp_load32(rt, handle + 12) != base) {
        /* The drive's fixed timings use the cartridge header's byte layout. */
        static const uint8_t drive_timing[] = {0, 0x27, 7, 0x40};
        const uint8_t *timing = drive ? drive_timing : rt->rom;
        recomp_ram_address_write_slow(rt, handle, 0x74);
        recomp_store8(rt, handle + 4, drive ? 1 : 0);
        recomp_store8(rt, handle + 5, timing[3]);
        recomp_store8(rt, handle + 6, timing[1] & 15);
        recomp_store8(rt, handle + 7, timing[1] >> 4);
        recomp_store8(rt, handle + 8, timing[2]);
        recomp_store8(rt, handle + 9, 0);
        recomp_store32(rt, handle + 12, base);
        if (clear_speed)
            recomp_store32(rt, handle + 16, 0);
        recomp_fill_ram(rt, handle + 20, 0, 0x60);

        recomp_os_disable_int(rt, ctx);
        uint64_t enabled = mips_reg_v0(ctx);
        link_pi_handle(rt, handle, table_head);
        mips_reg_a0(ctx) = enabled;
        recomp_os_restore_int(rt, ctx);
    }
    mips_reg_v0(ctx) = mips_s32(handle);
}

// Initialize the cartridge ROM handle and link it into the SDK's PI handle list.
void recomp_os_cart_rom_init_linked(Runtime *rt, MipsContext *ctx, uint32_t handle, uint32_t table_head) {
    RECOMP_TRACE_OS(rt, ctx);
    init_linked_rom_handle(rt, ctx, handle, table_head, false, true);
}

// Link the cartridge ROM handle for SDKs that leave its speed field untouched.
void recomp_os_cart_rom_init_linked_legacy(Runtime *rt, MipsContext *ctx, uint32_t handle, uint32_t table_head) {
    RECOMP_TRACE_OS(rt, ctx);
    init_linked_rom_handle(rt, ctx, handle, table_head, false, false);
}

// Initialize and link the disk drive ROM handle using the SDK's fixed timings.
void recomp_os_drive_rom_init_linked(Runtime *rt, MipsContext *ctx, uint32_t handle, uint32_t table_head) {
    RECOMP_TRACE_OS(rt, ctx);
    init_linked_rom_handle(rt, ctx, handle, table_head, true, true);
}

// Insert a device handle at the head of the SDK's PI handle list.
void recomp_os_epi_link_handle(Runtime *rt, MipsContext *ctx, uint32_t table_head) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t handle = mips_reg_a0(ctx);
    recomp_os_disable_int(rt, ctx);
    uint64_t enabled = mips_reg_v0(ctx);
    link_pi_handle(rt, handle, table_head);
    mips_reg_a0(ctx) = enabled;
    recomp_os_restore_int(rt, ctx);
    mips_reg_v0(ctx) = 0;
}

// Hold the SDK's PI access token around a synchronous programmed word transfer.
void recomp_os_pi_programmed_io(Runtime *rt, MipsContext *ctx, RecompFunction acquire, RecompFunction transfer,
                                RecompFunction release) {
    RECOMP_TRACE_OS(rt, ctx);
    uint64_t a0 = mips_reg_a0(ctx), a1 = mips_reg_a1(ctx), a2 = mips_reg_a2(ctx);
    uint64_t sp = mips_reg_sp(ctx);
    mips_reg_sp(ctx) = mips_s32((uint32_t)sp - 0x20);
    acquire(rt, ctx);
    mips_reg_a0(ctx) = a0;
    mips_reg_a1(ctx) = a1;
    mips_reg_a2(ctx) = a2;
    transfer(rt, ctx);
    uint64_t result = mips_reg_v0(ctx);
    release(rt, ctx);
    mips_reg_sp(ctx) = sp;
    mips_reg_v0(ctx) = result;
}

// Read an aligned cartridge ROM word through a PI handle into guest memory.
void recomp_os_epi_read_io(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t handle = mips_reg_a0(ctx), offset = mips_reg_a1(ctx);
    uint32_t base = recomp_load32(rt, handle + 12);
    uint32_t value = 0;
    if (!(offset & 3) && rt->platform && recomp_flash_matches_handle(platform(rt), handle, base)) {
        value = recomp_flash_read_word(rt, (offset | base) - base);
    } else if (base == UINT32_C(0xb0000000) && !(offset & 3) &&
               recomp_is_viewer_unmapped(rt, (offset | base) & UINT32_C(0x1fffffff))) {
        value = 0;
    } else if (base == UINT32_C(0xb0000000) && !(offset & 3) && recomp_pi_rom_range(rt, &offset, 4)) {
        for (unsigned i = 0; i < 4; i++)
            value = (value << 8) | rt->rom[offset + i];
    } else {
        mips_reg_v0(ctx) = mips_s32(-1);
        return;
    }
    recomp_store(rt, mips_reg_a2(ctx), value, 4);
    mips_reg_v0(ctx) = 0;
}

// Submit a ROM or SRAM DMA request to the PI manager using the supplied device handle.
void recomp_os_epi_start_dma(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    RecompPlatform *p = platform(rt);
    uint32_t handle = mips_reg_a0(ctx), mb = mips_reg_a1(ctx);
    uint32_t base = (uint32_t)recomp_load(rt, handle + 12, 4), direction = mips_reg_a2(ctx);
    bool sram = (base & UINT32_C(0x1fff0000)) == UINT32_C(0x08000000) && p->sram;
    bool flash = recomp_flash_matches_handle(p, handle, base);
    if (!p->pi_created || direction > 1 || (!sram && !flash && (direction || base != UINT32_C(0xb0000000)))) {
        mips_reg_v0(ctx) = mips_s32(-1);
        return;
    }
    recomp_ram_address(rt, mb, 24);
    recomp_store(rt, mb, 15 + direction, 2);
    recomp_store(rt, mb + 20, handle, 4);
    mips_reg_v0(ctx) = mips_s32(submit_pi(rt, mb));
}

// Set up the command queue and seed the SDK token used by programmed I/O.
void recomp_os_create_pi_manager(Runtime *rt, MipsContext *ctx, uint32_t access_initialized, uint32_t access_queue,
                                 RecompFunction create_access) {
    RECOMP_TRACE_OS(rt, ctx);
    RecompPlatform *p = platform(rt);
    if (p->pi_created)
        return;
    uint32_t command_queue = (uint32_t)mips_reg_a1(ctx);
    recomp_queue_create(rt, command_queue, mips_reg_a2(ctx), (int32_t)mips_i32(mips_reg_a3(ctx)));
    if (!recomp_load32(rt, access_initialized))
        create_access(rt, ctx);
    p->pi_queue = command_queue;
    p->pi_access_queue = access_queue;
    p->pi_created = true;
}

// Return the PI manager's guest command queue address, or zero before initialization.
void recomp_os_pi_get_cmd_queue(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    RecompPlatform *p = platform(rt);
    mips_reg_v0(ctx) = mips_s32(p->pi_created ? p->pi_queue : 0);
}

// Build and submit a cartridge ROM read request with the caller's completion queue.
void recomp_os_pi_start_dma(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    RecompPlatform *p = platform(rt);
    if (!p->pi_created || mips_reg_a2(ctx) != 0) {
        mips_reg_v0(ctx) = mips_s32(-1);
        return;
    }
    uint32_t sp = (uint32_t)mips_reg_sp(ctx), mb = mips_reg_a0(ctx), offset = mips_reg_a3(ctx);
    uint32_t address = (uint32_t)recomp_load(rt, sp + 16, 4), size = (uint32_t)recomp_load(rt, sp + 20, 4);
    uint32_t queue = (uint32_t)recomp_load(rt, sp + 24, 4);
    if (!size || !recomp_pi_rom_range(rt, &offset, size)) {
        mips_reg_v0(ctx) = mips_s32(-1);
        return;
    }
    recomp_ram_address(rt, mb, 20);
    recomp_store(rt, mb, 11, 2);
    recomp_store(rt, mb + 2, (uint8_t)mips_reg_a1(ctx), 1);
    recomp_store(rt, mb + 4, queue, 4);
    recomp_store(rt, mb + 8, address, 4);
    recomp_store(rt, mb + 12, mips_reg_a3(ctx), 4);
    recomp_store(rt, mb + 16, size, 4);
    mips_reg_v0(ctx) = mips_s32(submit_pi(rt, mb));
}

// Read an aligned cartridge ROM word directly into the caller's guest buffer.
void recomp_os_pi_raw_read_io(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t offset = mips_reg_a0(ctx);
    if (offset % 4 || !recomp_pi_rom_range(rt, &offset, 4)) {
        mips_reg_v0(ctx) = mips_s32(-1);
        return;
    }
    uint32_t value = 0;
    for (unsigned i = 0; i < 4; i++)
        value = (value << 8) | rt->rom[offset + i];
    recomp_store(rt, mips_reg_a1(ctx), value, 4);
    mips_reg_v0(ctx) = 0;
}

static int32_t raw_pi_dma(Runtime *rt, uint32_t cart, uint32_t address, uint32_t size, uint32_t direction) {
    if (direction > 1 || !size)
        return -1;
    cart &= UINT32_C(0x1fffffff);
    bool sram = (cart & UINT32_C(0x1fff0000)) == UINT32_C(0x08000000) && rt->platform && platform(rt)->sram;
    uint32_t offset = cart - (sram ? UINT32_C(0x08000000) : UINT32_C(0x10000000));
    bool flash =
        rt->platform && platform(rt)->flash && cart >= FLASH_CART_BASE && cart < FLASH_CART_BASE + FLASH_COMMAND_OFFSET;
    bool undriven = direction == 0 && read_unmapped_pi(rt, cart, address, size);
    if (!sram && !flash && !undriven) {
        if (cart < UINT32_C(0x10000000) || cart >= UINT32_C(0x1fc00000))
            return -1;
        if (direction == 1)
            recomp_fail("raw PI writes require a supported writable cartridge device", cart);
        if (!rt->rom || offset > rt->rom_size || size > rt->rom_size - offset)
            return -1;
    }
    /* The SDK translates the first DRAM address. PI then advances physically. */
    if (flash) {
        recomp_flash_dma(rt, address, cart - FLASH_CART_BASE, size, direction == 1);
    } else if (!undriven) {
        uint32_t physical = recomp_dma_address(rt, address, size, direction == 0);
        if (sram)
            transfer_sram(rt, physical, offset, size, direction == 1);
        else {
            recomp_copy_to_physical(rt, physical, rt->rom + offset, size);
            code_loaded(rt, physical, offset, size);
        }
    }
    RECOMP_STAT_ADD(rt, pi_transfers, 1);
    RECOMP_STAT_ADD(rt, pi_bytes, size);
    if (rt->scheduler && !recomp_event_post(rt, 8))
        recomp_fail("raw PI completion queue exhausted", address);
    return 0;
}

// Transfer data by raw PI DMA using the cartridge base stored in guest memory.
void recomp_os_pi_raw_start_dma_at(Runtime *rt, MipsContext *ctx, uint32_t rom_base_address) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t base = recomp_load32(rt, rom_base_address);
    mips_reg_v0(ctx) =
        mips_s32(raw_pi_dma(rt, base | mips_reg_a1(ctx), mips_reg_a2(ctx), mips_reg_a3(ctx), mips_reg_a0(ctx)));
}

// Transfer data by raw PI DMA using the base address in the device handle.
void recomp_os_epi_raw_start_dma(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t base = recomp_load32(rt, mips_reg_a0(ctx) + 12);
    uint32_t size = recomp_load32(rt, (uint32_t)mips_reg_sp(ctx) + 16);
    mips_reg_v0(ctx) = mips_s32(raw_pi_dma(rt, base | mips_reg_a2(ctx), mips_reg_a3(ctx), size, mips_reg_a1(ctx)));
}

static uint32_t pi_domain_slot(Runtime *rt, uint32_t handle, uint32_t table) {
    uint32_t domain = recomp_load8(rt, handle + 9);
    if (domain > 1)
        recomp_fail("invalid extended PI domain", handle);
    return table + domain * 4;
}

static void apply_handle_timing(Runtime *rt, uint32_t current, uint32_t handle) {
    static const uint8_t fields[] = {5, 8, 6, 7}; /* LAT, PWD, PGS, RLS */
    uint32_t base = 0xa4600014 + 16u * recomp_load8(rt, handle + 9);
    for (unsigned i = 0; i < sizeof(fields); i++) {
        uint8_t value = recomp_load8(rt, handle + fields[i]);
        if (value != recomp_load8(rt, current + fields[i]))
            recomp_store32(rt, base + 4 * i, value);
    }
}

static void select_pi_handle(Runtime *rt, uint32_t handle, uint32_t table) {
    uint32_t slot = pi_domain_slot(rt, handle, table);
    uint32_t current = recomp_load32(rt, slot);
    if (current != handle) {
        apply_handle_timing(rt, current, handle);
        recomp_store32(rt, slot, handle);
    }
}

// Select the active handle for its PI domain, then perform the raw DMA transfer.
void recomp_os_epi_raw_start_dma_handle(Runtime *rt, MipsContext *ctx, uint32_t table) {
    select_pi_handle(rt, mips_reg_a0(ctx), table);
    recomp_os_epi_raw_start_dma(rt, ctx);
}

static void update_pi_timing(Runtime *rt, uint32_t handle, uint32_t table) {
    uint32_t current = recomp_load32(rt, pi_domain_slot(rt, handle, table));
    if (recomp_load8(rt, current + 4) != recomp_load8(rt, handle + 4)) {
        apply_handle_timing(rt, current, handle);
        for (unsigned i = 4; i <= 8; ++i)
            recomp_store8(rt, current + i, recomp_load8(rt, handle + i));
    }
}

// Refresh the domain timing for the device type, then perform the raw PI DMA transfer.
void recomp_os_epi_raw_start_dma_timing(Runtime *rt, MipsContext *ctx, uint32_t table) {
    update_pi_timing(rt, mips_reg_a0(ctx), table);
    recomp_os_epi_raw_start_dma(rt, ctx);
}

/* Programmed PI I/O completes synchronously. Only DMA posts OS_EVENT_PI. */
static void pi_raw_word(Runtime *rt, MipsContext *ctx, uint32_t device, uint32_t data, bool write) {
    uint32_t bus = UINT32_C(0xa0000000) | device;
    if (!recomp_direct_address(bus) || (bus & 3))
        recomp_fail("invalid raw PI word address", bus);
    uint32_t cart = bus & UINT32_C(0x1fffffff);
    uint32_t word = data;
    if (recomp_is_viewer_unmapped(rt, cart)) {
        word = 0;
    } else if (cart >= 0x05000000 && cart < 0x08000000) {
        /* Unpopulated 64DD register and IPL windows. A completed read
         * samples the undriven low address lines on both halfword beats. */
        word = (cart & 0xffff) * UINT32_C(0x10001);
    } else if (recomp_flash_mapped_word(rt, cart, &word, write)) {
        /* The cartridge handles this word through the same bus as CPU loads and stores. */
    } else if (cart >= 0x08000000 && cart < 0x08008000 && platform(rt)->sram) {
        RecompPlatform *p = platform(rt);
        uint32_t offset = cart - 0x08000000;
        if (write) {
            for (unsigned i = 0; i < 4; i++)
                p->sram[offset + i] = (uint8_t)(word >> (24 - 8 * i));
            persist_sram(p, offset);
        } else {
            word = 0;
            for (unsigned i = 0; i < 4; i++)
                word = (word << 8) | p->sram[offset + i];
        }
    } else if (!write && cart >= 0x10000000 && cart < 0x1fc00000 && rt->rom) {
        word = recomp_load32(rt, bus);
    } else {
        recomp_fail("unsupported raw PI word access", bus);
    }
    if (!write) {
        uint32_t output = data;
        if (output & 3)
            recomp_fail("unaligned raw PI word destination", output);
        recomp_store32(rt, output, word);
    }
    mips_reg_v0(ctx) = 0;
}

static void epi_raw_word(Runtime *rt, MipsContext *ctx, bool write) {
    pi_raw_word(rt, ctx, recomp_load32(rt, mips_reg_a0(ctx) + 12) | mips_reg_a1(ctx), mips_reg_a2(ctx), write);
}

// Write one PI word using the cartridge base stored in guest memory.
void recomp_os_pi_raw_write_io_at(Runtime *rt, MipsContext *ctx, uint32_t rom_base) {
    RECOMP_TRACE_OS(rt, ctx);
    pi_raw_word(rt, ctx, recomp_load32(rt, rom_base) | mips_reg_a0(ctx), mips_reg_a1(ctx), true);
}

// Read one PI word using the cartridge base stored in guest memory.
void recomp_os_pi_raw_read_io_at(Runtime *rt, MipsContext *ctx, uint32_t rom_base) {
    RECOMP_TRACE_OS(rt, ctx);
    pi_raw_word(rt, ctx, recomp_load32(rt, rom_base) | mips_reg_a0(ctx), mips_reg_a1(ctx), false);
}

// Write one PI word at the offset relative to the supplied device handle.
void recomp_os_epi_raw_write_io(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    epi_raw_word(rt, ctx, true);
}

// Select the active handle for its PI domain, then read one device word.
void recomp_os_epi_raw_read_io_handle(Runtime *rt, MipsContext *ctx, uint32_t table) {
    RECOMP_TRACE_OS(rt, ctx);
    select_pi_handle(rt, mips_reg_a0(ctx), table);
    epi_raw_word(rt, ctx, false);
}

// Select the active handle for its PI domain, then write one device word.
void recomp_os_epi_raw_write_io_handle(Runtime *rt, MipsContext *ctx, uint32_t table) {
    RECOMP_TRACE_OS(rt, ctx);
    select_pi_handle(rt, mips_reg_a0(ctx), table);
    epi_raw_word(rt, ctx, true);
}

// Refresh the domain timing for the device type, then read one PI word.
void recomp_os_epi_raw_read_io_timing(Runtime *rt, MipsContext *ctx, uint32_t table) {
    RECOMP_TRACE_OS(rt, ctx);
    update_pi_timing(rt, mips_reg_a0(ctx), table);
    epi_raw_word(rt, ctx, false);
}

// Refresh the domain timing for the device type, then write one PI word.
void recomp_os_epi_raw_write_io_timing(Runtime *rt, MipsContext *ctx, uint32_t table) {
    RECOMP_TRACE_OS(rt, ctx);
    update_pi_timing(rt, mips_reg_a0(ctx), table);
    epi_raw_word(rt, ctx, true);
}

// Return an idle PI status after synchronous cartridge transfers.
void recomp_os_pi_get_status(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_v0(ctx) = recomp_load32(rt, UINT32_C(0xa4600010));
}
