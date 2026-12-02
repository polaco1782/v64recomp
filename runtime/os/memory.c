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

// Probe installed guest mappings and return -1 for a miss or invalid page half.
void recomp_os_probe_tlb(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_v0(ctx) = mips_s32(recomp_probe_tlb(rt, (uint32_t)mips_reg_a0(ctx)));
}

// TLBR also leaves the selected EntryHi (and hence its ASID) active.
void recomp_os_get_tlb_hi(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    const RecompPageMapping *mapping = &rt->page_mappings[(uint32_t)mips_reg_a0(ctx) & 31];
    uint32_t hi = mapping->installed ? mapping->virtual_base | mapping->asid : UINT32_C(0x80000000);
    recomp_set_tlb_hi(rt, hi);
    mips_reg_v0(ctx) = mips_s32(hi);
}

enum MapTlbAbi { TLB_SDK_ASID, TLB_SN64_FLAGS, TLB_SN64_BOOT };

static void map_tlb(Runtime *rt, MipsContext *ctx, enum MapTlbAbi abi) {
    uint32_t stack = (uint32_t)mips_reg_sp(ctx), index = (uint32_t)mips_reg_a0(ctx) & 31;
    uint32_t even = (uint32_t)mips_reg_a3(ctx), odd = recomp_load32(rt, stack + 16);
    uint32_t arg = recomp_load32(rt, stack + 20);
    if (abi != TLB_SN64_BOOT && even == UINT32_MAX && odd == UINT32_MAX) {
        recomp_unmap_page(rt, index);
        return;
    }
    unsigned flags = RECOMP_TLB_VALID | RECOMP_TLB_DIRTY;
    uint32_t hi = (uint32_t)mips_reg_a2(ctx);
    if (abi != TLB_SDK_ASID)
        flags = even == UINT32_MAX && odd == UINT32_MAX ? RECOMP_TLB_GLOBAL : arg & 7;
    else if (arg == UINT32_MAX)
        flags |= RECOMP_TLB_GLOBAL;
    else
        hi |= arg;
    recomp_map_tlb_pages(rt, index, (uint32_t)mips_reg_a1(ctx), hi, even, odd, flags);
}

void recomp_os_map_tlb(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    map_tlb(rt, ctx, TLB_SDK_ASID);
}

void recomp_os_map_tlb_flags(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    map_tlb(rt, ctx, TLB_SN64_FLAGS);
}

/* The shorter boot mapper installs a tag even when both halves are invalid. */
void recomp_os_map_tlb_flags_boot(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    map_tlb(rt, ctx, TLB_SN64_BOOT);
}

/* The inline SN64 loop has no link register. Its branch delay slot
 * decrements a0 once more when the index reaches zero. */
void recomp_os_unmap_tlb_boot_loop(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t index = (uint32_t)mips_reg_a0(ctx);
    if (index >= 32)
        recomp_fail("invalid initial boot TLB index", index);
    do {
        recomp_unmap_page(rt, index);
    } while (index--);
    mips_reg_a0(ctx) = mips_s32(-1);
    mips_reg_t0(ctx) = mips_s32(rt->tlb_entry_hi);
    mips_reg_t1(ctx) = mips_s32(0x80000000);
}

// Invalidate both halves of the selected guest TLB entry.
void recomp_os_unmap_tlb(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    recomp_unmap_page(rt, (uint32_t)mips_reg_a0(ctx) & 31);
}

// Invalidate the inclusive range from a1 down to a0, including the final delay-slot decrement.
void recomp_os_unmap_tlb_range(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t first = (uint32_t)mips_reg_a0(ctx), last = (uint32_t)mips_reg_a1(ctx);
    if (first > last || last >= 32)
        recomp_fail("invalid TLB invalidation range", last);
    mips_reg_t0(ctx) = mips_s32(rt->tlb_entry_hi);
    mips_reg_t2(ctx) = mips_s32(0x80000000);
    do {
        recomp_unmap_page(rt, last);
    } while (last-- != first);
    mips_reg_a1(ctx) = mips_s32(first - 1);
}

// Clear all guest TLB mappings.
void recomp_os_unmap_tlb_all(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    (void)ctx;
    recomp_unmap_pages(rt);
}

// Clear the 31 game mappings while retaining the SDK's reserved RDB slot.
void recomp_os_unmap_tlb_except_rdb(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    (void)ctx;
    for (unsigned i = 0; i < 31; i++)
        recomp_unmap_page(rt, i);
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
