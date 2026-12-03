#include "runtime.h"
#include "runtime_debug.h"

uint32_t recomp_virtual_to_physical(Runtime *rt, uint32_t address) {
    if (recomp_direct_address(address))
        return address & UINT32_C(0x1fffffff);
    uint32_t physical;
    if (rt->resolve_address && rt->resolve_address(rt, address, 1, false, &physical))
        return recomp_physical_address(rt, physical, 1);
    return recomp_probe_tlb(rt, address);
}

// Return the physical address for a guest virtual address, or 0xffffffff for a translation miss.
void recomp_os_virtual_to_physical(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_v0(ctx) = mips_s32(recomp_virtual_to_physical(rt, mips_reg_a0(ctx)));
}

void recomp_os_get_tlb_hi(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    rt->tlb_index = (uint32_t)mips_reg_a0(ctx) & UINT32_C(0x8000003f);
    recomp_tlb_read_indexed(rt);
    mips_reg_v0(ctx) = mips_s32(rt->tlb_entry_hi);
}

void recomp_os_probe_tlb(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t address = (uint32_t)mips_reg_a0(ctx), saved_hi = rt->tlb_entry_hi;
    uint32_t physical = UINT32_MAX;
    recomp_set_tlb_hi(rt, (address & UINT32_C(0xffffe000)) | (saved_hi & 0xff));
    recomp_tlb_probe_index(rt);
    if (!(rt->tlb_index & UINT32_C(0x80000000))) {
        recomp_tlb_read_indexed(rt);
        uint32_t page_size = (rt->tlb_page_mask + 0x2000) >> 1;
        uint32_t lo = rt->tlb_entry_lo[(address & page_size) != 0];
        if (lo & RECOMP_TLB_VALID) {
            uint32_t base = (lo & UINT32_C(0x3fffffc0)) << 6;
            physical = (uint32_t)mips_add32(base, address & (page_size - 1));
        }
    }
    recomp_set_tlb_hi(rt, saved_hi);
    mips_reg_v0(ctx) = mips_s32(physical);
}

static void stage_tlb_slot(Runtime *rt, const MipsContext *ctx) {
    rt->tlb_index = (uint32_t)mips_reg_a0(ctx) & UINT32_C(0x8000003f);
    rt->tlb_page_mask = (uint32_t)mips_reg_a1(ctx) & UINT32_C(0x01ffe000);
}

static uint32_t tlb_entry_lo(uint64_t physical, uint32_t flags) {
    return physical == UINT64_MAX ? RECOMP_TLB_GLOBAL : ((uint32_t)physical >> 6) | flags;
}

void recomp_os_map_tlb(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t saved_hi = rt->tlb_entry_hi, sp = (uint32_t)mips_reg_sp(ctx);
    stage_tlb_slot(rt, ctx);
    uint32_t asid = recomp_load32(rt, sp + 20);
    uint32_t flags = 0x1e;
    if (asid == UINT32_MAX)
        flags |= RECOMP_TLB_GLOBAL;
    else
        mips_reg_a2(ctx) |= mips_s32(asid);
    recomp_set_tlb_hi(rt, (uint32_t)mips_reg_a2(ctx));
    rt->tlb_entry_lo[0] = tlb_entry_lo(mips_reg_a3(ctx), flags);
    /* The SDK reads the odd page from the stack with the new ASID active. */
    uint64_t odd = mips_s32(recomp_load32(rt, sp + 16));
    rt->tlb_entry_lo[1] = tlb_entry_lo(odd, flags);
    if (mips_reg_a3(ctx) == UINT64_MAX && odd == UINT64_MAX)
        recomp_set_tlb_hi(rt, UINT32_C(0x80000000));
    recomp_tlb_write_indexed(rt);
    recomp_set_tlb_hi(rt, saved_hi);
}

static void stage_invalid_tlb_entry(Runtime *rt) {
    recomp_set_tlb_hi(rt, UINT32_C(0x80000000));
    rt->tlb_entry_lo[0] = 0;
    rt->tlb_entry_lo[1] = 0;
}

static void unmap_tlb_slot(Runtime *rt, uint32_t index) {
    uint32_t saved_hi = rt->tlb_entry_hi;
    rt->tlb_index = index & UINT32_C(0x8000003f);
    stage_invalid_tlb_entry(rt);
    recomp_tlb_write_indexed(rt);
    recomp_set_tlb_hi(rt, saved_hi);
}

void recomp_os_unmap_tlb(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    unmap_tlb_slot(rt, (uint32_t)mips_reg_a0(ctx));
}

static void map_sn64_tlb(Runtime *rt, MipsContext *ctx, bool unmap_empty) {
    uint32_t sp = (uint32_t)mips_reg_sp(ctx);
    uint64_t even = mips_reg_a3(ctx), odd = mips_s32(recomp_load32(rt, sp + 16));
    uint32_t flags = 0x18 | (recomp_load32(rt, sp + 20) & 7);
    /* Only the full mapper branches into its osUnmapTLB suffix for an empty pair. */
    if (unmap_empty && even == UINT64_MAX && odd == UINT64_MAX) {
        unmap_tlb_slot(rt, (uint32_t)mips_reg_a0(ctx));
        return;
    }
    uint32_t saved_hi = rt->tlb_entry_hi;
    stage_tlb_slot(rt, ctx);
    recomp_set_tlb_hi(rt, (uint32_t)mips_reg_a2(ctx));
    rt->tlb_entry_lo[0] = tlb_entry_lo(even, flags);
    rt->tlb_entry_lo[1] = tlb_entry_lo(odd, flags);
    recomp_tlb_write_indexed(rt);
    recomp_set_tlb_hi(rt, saved_hi);
}

void recomp_os_map_tlb_flags_boot(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    map_sn64_tlb(rt, ctx, false);
}

void recomp_os_map_tlb_flags(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    map_sn64_tlb(rt, ctx, true);
}

static void unmap_tlb_slots(Runtime *rt, MipsContext *ctx, int highest, int lowest) {
    mips_reg_t0(ctx) = mips_s32(rt->tlb_entry_hi);
    mips_reg_t1(ctx) = (uint32_t)highest;
    mips_reg_t2(ctx) = mips_s32(UINT32_C(0x80000000));
    stage_invalid_tlb_entry(rt);
    for (;;) {
        rt->tlb_index = (uint32_t)mips_reg_t1(ctx) & UINT32_C(0x8000003f);
        recomp_tlb_write_indexed(rt);
        mips_reg_t1(ctx) = mips_s32(mips_reg_t1(ctx) - 1);
        if (mips_i32(mips_reg_t1(ctx)) < lowest)
            break;
        recomp_checkpoint(rt);
    }
    recomp_set_tlb_hi(rt, (uint32_t)mips_reg_t0(ctx));
}

void recomp_os_unmap_tlb_except_first(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    unmap_tlb_slots(rt, ctx, 31, 1);
}

void recomp_os_unmap_tlb_except_rdb(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    unmap_tlb_slots(rt, ctx, 30, 0);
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
