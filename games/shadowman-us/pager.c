#include "pager.h"

/* ROM-derived ABI: func_00106ef0 walks this descriptor list; osGetFaultedThread
 * reads the SDK global below. Event 12 is bound by func_00107120. The translated
 * game allocates, loads, evicts and maps its own 4 KiB pages. */
enum { DESCRIPTORS = 0x8004ca1c, FAULTED_THREAD = 0x800285e4 };

bool shadowman_resolve_address(Runtime *rt, uint32_t address, size_t bytes, bool write, uint32_t *physical) {
    (void)physical;
    if (address < 0x00800000 || address >= 0x10000000)
        return false;
    /* Installed pairs remain owned by the shared, checked TLB alias service. */
    if (recomp_probe_tlb(rt, address) != UINT32_MAX)
        return false;
    uint32_t page = address >> 12, descriptor = DESCRIPTORS;
    bool owned = false;
    for (unsigned i = 0; descriptor && i < 1024; i++) {
        uint32_t start = (uint32_t)recomp_load(rt, descriptor + 4, 2);
        uint32_t count = (uint32_t)recomp_load(rt, descriptor + 6, 2);
        if (page >= start && page - start < count) {
            owned = true;
            break;
        }
        descriptor = (uint32_t)recomp_load(rt, descriptor, 4);
    }
    if (!owned)
        return false;
    if (bytes > 0x10000000u - address)
        recomp_fail("Shadow Man virtual span overflows", address);
    /* The ROM handler at 0x00106c5c accepts Mod and TLBL for these assets. */
    recomp_thread_fault(rt, FAULTED_THREAD, address, write ? 4 : 8);
    /* The original completion routine restarts this thread after osMapTLB.
     * Returning false now lets the shared resolver verify the installed pair. */
    return false;
}
