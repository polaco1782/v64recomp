#include "runtime.h"
#include "runtime_debug.h"

uint32_t recomp_virtual_to_physical(Runtime *rt, uint32_t address) {
    if (address >= UINT32_C(0x80000000) && address < UINT32_C(0xc0000000)) {
        return address & UINT32_C(0x1fffffff);
    }
    uint32_t physical;
    if (rt->resolve_address && rt->resolve_address(rt, address, 1, false, &physical)) {
        return recomp_physical_address(rt, physical, 1);
    }
    bool found = false;
    uint32_t translated = UINT32_MAX;
    for (unsigned i = 0; i < 32; i++) {
        const RecompPageMapping *m = &rt->page_mappings[i];
        if (m->installed && address >= m->virtual_base &&
            (uint64_t)address < (uint64_t)m->virtual_base + 2 * m->page_size) {
            if (found)
                recomp_fail("overlapping native page mappings", address);
            found = true;
            uint32_t offset = address - m->virtual_base;
            unsigned page = offset / m->page_size;
            if (m->physical[page] != UINT32_MAX)
                translated = m->physical[page] + offset % m->page_size;
        }
    }
    /* __osProbeTLB returns -1 for a probe miss or an invalid EntryLo half.
     * Translation does not dereference the result; actual RAM accesses retain
     * their normal bounds/validity checks. */
    return translated;
}

/* DMA translates the initial CPU address. The device advances on the physical bus. */
uint32_t recomp_dma_address(Runtime *rt, uint32_t address, size_t bytes, bool write) {
    uint32_t physical = write ? recomp_ram_address_write_slow(rt, address, 1) : recomp_ram_address(rt, address, 1);
    return recomp_physical_address(rt, physical, bytes);
}

// Return the physical address for a guest virtual address, or 0xffffffff for a translation miss.
void recomp_os_virtual_to_physical(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_v0(ctx) = mips_s32(recomp_virtual_to_physical(rt, mips_reg_a0(ctx)));
}

// Install the even and odd page mappings in the selected guest TLB slot.
void recomp_os_map_tlb(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t stack = (uint32_t)mips_reg_sp(ctx);
    if (recomp_load(rt, stack + 20, 4) != UINT32_MAX)
        recomp_fail("ASID page mapping unsupported", ctx->pc);
    recomp_map_pages(rt, (uint32_t)mips_reg_a0(ctx), (uint32_t)mips_reg_a1(ctx), (uint32_t)mips_reg_a2(ctx),
                     (uint32_t)mips_reg_a3(ctx), (uint32_t)recomp_load(rt, stack + 16, 4));
}

// Invalidate both halves of the selected guest TLB entry.
void recomp_os_unmap_tlb(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t index = (uint32_t)mips_reg_a0(ctx);
    recomp_unmap_page(rt, index);
}

// Clear all guest TLB mappings.
void recomp_os_unmap_tlb_all(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    (void)ctx;
    recomp_unmap_pages(rt);
}

// Treat a full data-cache writeback as complete because the CPU and backends share coherent RAM.
void recomp_os_writeback_dcache_all(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    /* CPU-generated code and native backends share coherent host RAM. */
    (void)rt;
    (void)ctx;
}

// Treat cache maintenance over a guest range as complete without accessing the addressed bytes.
void recomp_os_cache_range(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    /* Cache instructions operate on cache tags, without reading the addressed
     * RAM. SDK callers also pass ROM aliases and entire virtual ranges.
     * Native CPU and backend snapshots already provide coherent storage. */
    (void)rt;
    (void)ctx;
}

// Copy bytes forward between guest addresses and return the destination.
void recomp_os_memcpy(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t dest = (uint32_t)mips_reg_a0(ctx);
    recomp_copy_ram(rt, dest, (uint32_t)mips_reg_a1(ctx), (uint32_t)mips_reg_a2(ctx), false);
    mips_reg_v0(ctx) = mips_s32(dest);
}

// Copy guest bytes in an overlap-safe direction and return the original destination.
void recomp_os_bcopy(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t src = (uint32_t)mips_reg_a0(ctx), dest = (uint32_t)mips_reg_a1(ctx), bytes = (uint32_t)mips_reg_a2(ctx);
    /* Verified SDK variants return the original destination in v0, even though
     * the public bcopy interface is void. Their overlap check uses signed GPRs. */
    if (src != dest)
        recomp_copy_ram(rt, dest, src, bytes,
                        mips_i32(dest) >= mips_i32(src) && mips_i32(dest) < mips_i32(src) + bytes);
    mips_reg_v0(ctx) = mips_s32(dest);
}

// Fill a guest memory range with the low byte of the supplied value and return the destination.
void recomp_os_memset(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t dest = (uint32_t)mips_reg_a0(ctx);
    recomp_fill_ram(rt, dest, (uint8_t)mips_reg_a1(ctx), (uint32_t)mips_reg_a2(ctx));
    mips_reg_v0(ctx) = mips_s32(dest);
}

// Clear the requested number of bytes at the guest address.
void recomp_os_bzero(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    if (mips_i32(mips_reg_a1(ctx)) > 0)
        recomp_fill_ram(rt, (uint32_t)mips_reg_a0(ctx), 0, (uint32_t)mips_reg_a1(ctx));
}

// Compare two guest byte ranges and return 1 at the first mismatch or 0 if they match.
void recomp_os_bcmp(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t a = (uint32_t)mips_reg_a0(ctx), b = (uint32_t)mips_reg_a1(ctx);
    for (int64_t i = 0, bytes = mips_i32(mips_reg_a2(ctx)); i < bytes; i++) {
        uint64_t value = recomp_load(rt, a + (uint32_t)i, 1);
        if (value != recomp_load(rt, b + (uint32_t)i, 1)) {
            mips_reg_v0(ctx) = 1;
            return;
        }
    }
    mips_reg_v0(ctx) = 0;
}

// Count the bytes before the first null terminator in a guest string.
void recomp_os_strlen(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t start = (uint32_t)mips_reg_a0(ctx), address = start;
    while (recomp_load(rt, address, 1))
        address++;
    mips_reg_v0(ctx) = mips_s32(address - start);
}

// Return the guest address of the first matching byte in a string, or zero if absent.
void recomp_os_strchr(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t address = (uint32_t)mips_reg_a0(ctx);
    uint8_t wanted = (uint8_t)mips_reg_a1(ctx);
    for (;;) {
        uint8_t value = (uint8_t)recomp_load(rt, address, 1);
        if (value == wanted) {
            mips_reg_v0(ctx) = mips_s32(address);
            return;
        }
        if (!value) {
            mips_reg_v0(ctx) = 0;
            return;
        }
        address++;
    }
}
