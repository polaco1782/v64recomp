#include "acclaim_pager.h"
#include "game_config.h"

/* VM_Initialize loads the executable bank before wiring slot zero. Validate
 * the cartridge bytes on every installation, including a remap from an alias. */
void acclaim_check_executable_mapping(Runtime *rt, unsigned index) {
    const RecompPageMapping *m = &rt->page_mappings[index];
    if (index == 0)
        rt->section_loaded[BOOT_VIRTUAL_SECTION] = false;
    if (!m->installed || m->virtual_base != BOOT_VIRTUAL_ADDRESS ||
        (!m->global && m->asid != (uint8_t)rt->tlb_entry_hi) || m->physical[0] == UINT32_MAX)
        return;
    if (index != 0 || m->page_size != BOOT_VIRTUAL_PAGE_SIZE ||
        m->physical[0] != (BOOT_VIRTUAL_LOAD_ADDRESS & 0x1fffffff) || m->physical[1] != BOOT_VIRTUAL_ODD_PHYSICAL)
        recomp_fail("Acclaim executable bank mapping mismatch", m->virtual_base);
    for (uint32_t i = 0; i < BOOT_VIRTUAL_LOAD_SIZE; i++)
        if (recomp_load8(rt, BOOT_VIRTUAL_LOAD_ADDRESS + i) != rt->rom[BOOT_VIRTUAL_ROM_OFFSET + i])
            recomp_fail("Acclaim executable bank differs from ROM", BOOT_VIRTUAL_ADDRESS + i);
    rt->section_loaded[BOOT_VIRTUAL_SECTION] = true;
}

/* The Acclaim VM reserves 4 KiB pages for assets. Deliver a miss through
 * the guest's OS_EVENT_FAULT so its own reader, DMA and eviction code run. */
bool acclaim_resolve_address(Runtime *rt, uint32_t address, size_t bytes, bool write, uint32_t *physical) {
    (void)physical;
    if (address < BOOT_VM_ASSET_BASE || address >= 0x10000000 || recomp_probe_tlb(rt, address) != UINT32_MAX)
        return false;
    uint32_t page = address >> 12, region = BOOT_VM_REGION_LIST;
    bool owned = false;
    for (unsigned i = 0; region && i < 1024; i++) {
        uint32_t start = (uint32_t)recomp_load(rt, region + 4, 2);
        uint32_t count = (uint32_t)recomp_load(rt, region + 6, 2);
        if (page >= start && page - start < count) {
            owned = true;
            break;
        }
        region = (uint32_t)recomp_load(rt, region, 4);
    }
    if (!owned)
        recomp_fail("Acclaim address outside reserved virtual memory", address);
    if (bytes > 0x10000000u - address)
        recomp_fail("Acclaim virtual span overflows", address);
    RecompThreadSnapshot threads[32];
    size_t count = recomp_thread_snapshots(rt, threads, 32);
    uint32_t object = 0;
    for (size_t i = 0; i < count && i < 32; i++)
        if (threads[i].current)
            object = threads[i].object;
    if (!object)
        recomp_fail("Acclaim virtual miss outside a guest thread", address);
    recomp_store(rt, BOOT_VM_FAULTED_THREAD, object, 4);
    recomp_store(rt, object + 0x120, write ? 12 : 8, 4);
    recomp_store(rt, object + 0x124, address, 4);
    recomp_store(rt, object + 0x12, 2, 2);
    if (!recomp_event_post(rt, 12))
        recomp_fail("Acclaim fault event FIFO full", address);
    recomp_thread_stop(rt, object);
    if (recomp_probe_tlb(rt, address) == UINT32_MAX)
        recomp_fail("Acclaim pager resumed without mapping the faulting address", address);
    /* Let the shared runtime translate the address using the new mapping. */
    return false;
}
