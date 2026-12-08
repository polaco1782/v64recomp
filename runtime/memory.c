#define _GNU_SOURCE
#include "runtime.h"
#include "runtime_debug.h"
#include "timing.h"

#ifdef _WIN32
#include <windows.h>
#ifdef RECOMP_DEBUG
#include <dbghelp.h>
#endif
#elif defined(__EMSCRIPTEN__)
#include <emscripten.h>
#else
#include <execinfo.h>
#include <unwind.h>
#if defined(RECOMP_DEBUG) && defined(__linux__)
#include <dlfcn.h>
#include <fcntl.h>
#include <link.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char **environ;
#endif
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static _Thread_local RecompFailureHandler failure_handler;
static _Thread_local void *failure_userdata;
static _Thread_local bool reporting_failure, failed_ram_range;
static _Thread_local size_t failed_bytes;

typedef struct RecompWarningSite {
    uint32_t address;
    uint64_t message_hash;
} RecompWarningSite;

static _Thread_local RecompWarningSite warning_sites[32];
static _Thread_local unsigned warning_site_count;
static _Thread_local bool warning_limit_reported;
#if !defined(_WIN32) && !defined(__EMSCRIPTEN__)
static _Thread_local uintptr_t trace_ceiling;
#endif
void recomp_set_trace_ceiling(uintptr_t ceiling) {
#if !defined(_WIN32) && !defined(__EMSCRIPTEN__)
    trace_ceiling = ceiling;
#else
    (void)ceiling;
#endif
}
#if !defined(_WIN32) && !defined(__EMSCRIPTEN__)
static _Unwind_Reason_Code trace_frame(struct _Unwind_Context *context, void *opaque) {
    RecompFailureInfo *info = opaque;
    /* An optional stack boundary can limit diagnostic unwinding. */
    if (info->native_frame_count == 64 || (trace_ceiling && _Unwind_GetCFA(context) >= trace_ceiling))
        return _URC_END_OF_STACK;
    uintptr_t address = (uintptr_t)_Unwind_GetIP(context);
    if (!address)
        return _URC_END_OF_STACK;
    info->native_frames[info->native_frame_count++] = (void *)address;
    return _URC_NO_REASON;
}
#endif
/* Resolve return PCs at the calling instruction, rather than the next line.
 * Batch each ELF image into one addr2line invocation. link_map.l_addr is zero
 * for non-PIE executables and the relocation bias for PIE/shared libraries. */
#ifndef __EMSCRIPTEN__
static void resolve_trace(RecompFailureInfo *info) {
#if defined(RECOMP_DEBUG) && (defined(__linux__) || defined(_WIN32))
    /* Reports are consumed synchronously, including forwarding from guest threads. */
    static _Thread_local char sources[64][1024];
    memset(sources, 0, sizeof(sources));
#endif
#if defined(RECOMP_DEBUG) && defined(__linux__)
    bool resolved[64] = {0};
    for (size_t first = 0; first < info->native_frame_count; first++) {
        if (resolved[first])
            continue;
        Dl_info image;
        struct link_map *map = NULL;
        uintptr_t pc = (uintptr_t)info->native_frames[first] - 1;
        if (!dladdr1((void *)pc, &image, (void **)&map, RTLD_DL_LINKMAP) || !map)
            continue;
        char addresses[64][32];
        char *args[69] = {RECOMP_ADDR2LINE, "-e", (char *)image.dli_fname};
        size_t indices[64], count = 0;
        for (size_t i = first; i < info->native_frame_count; i++) {
            Dl_info other;
            uintptr_t address = (uintptr_t)info->native_frames[i] - 1;
            if (resolved[i] || !dladdr((void *)address, &other) || other.dli_fbase != image.dli_fbase)
                continue;
            resolved[i] = true;
            indices[count] = i;
            snprintf(addresses[count], sizeof(addresses[count]), "0x%lx",
                     (unsigned long)(address - (uintptr_t)map->l_addr));
            args[3 + count] = addresses[count];
            count++;
        }
        int output[2];
        if (pipe(output))
            continue;
        posix_spawn_file_actions_t actions;
        if (posix_spawn_file_actions_init(&actions)) {
            close(output[0]);
            close(output[1]);
            continue;
        }
        int error = posix_spawn_file_actions_adddup2(&actions, output[1], STDOUT_FILENO);
        error |= posix_spawn_file_actions_addclose(&actions, output[0]);
        error |= posix_spawn_file_actions_addclose(&actions, output[1]);
        error |= posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
        pid_t child;
        if (!error)
            error = posix_spawn(&child, RECOMP_ADDR2LINE, &actions, NULL, args, environ);
        posix_spawn_file_actions_destroy(&actions);
        close(output[1]);
        if (error) {
            close(output[0]);
            continue;
        }
        /* A missing/broken resolver must never prevent the crash report. */
        size_t row = 0, column = 0;
        bool complete = false;
        struct timespec start, now;
        clock_gettime(CLOCK_MONOTONIC, &start);
        while (row < count) {
            clock_gettime(CLOCK_MONOTONIC, &now);
            long remaining = 5000 - (now.tv_sec - start.tv_sec) * 1000 - (now.tv_nsec - start.tv_nsec) / 1000000;
            struct pollfd ready = {.fd = output[0], .events = POLLIN};
            if (remaining <= 0 || poll(&ready, 1, (int)remaining) <= 0)
                break;
            char buffer[1024];
            ssize_t bytes = read(output[0], buffer, sizeof(buffer));
            if (bytes <= 0) {
                complete = bytes == 0;
                break;
            }
            for (ssize_t i = 0; i < bytes && row < count; i++) {
                char *source = sources[indices[row]];
                if (buffer[i] == '\n') {
                    source[column] = 0;
                    const char *line = strrchr(source, ':');
                    if (source[0] == '?' || !line || !strtoul(line + 1, NULL, 10))
                        source[0] = 0;
                    info->native_sources[indices[row]] = source[0] ? source : NULL;
                    row++;
                    column = 0;
                } else if (column + 1 < sizeof(sources[0])) {
                    source[column++] = buffer[i];
                }
            }
        }
        close(output[0]);
        if (!complete) {
            /* All output may have arrived before EOF; kill is harmless then. */
            (void)kill(child, SIGKILL);
        }
        (void)waitpid(child, NULL, 0);
    }
#elif defined(RECOMP_DEBUG) && defined(_WIN32)
    HANDLE process = GetCurrentProcess();
    SymSetOptions(SymGetOptions() | SYMOPT_LOAD_LINES);
    if (!SymInitialize(process, NULL, TRUE))
        return;
    for (size_t i = 0; i < info->native_frame_count; i++) {
        IMAGEHLP_LINE64 line = {.SizeOfStruct = sizeof(line)};
        DWORD displacement;
        if (SymGetLineFromAddr64(process, (DWORD64)(uintptr_t)info->native_frames[i] - 1, &displacement, &line))
            snprintf(sources[i], sizeof(sources[i]), "%s:%lu", line.FileName, (unsigned long)line.LineNumber);
        if (sources[i][0])
            info->native_sources[i] = sources[i];
    }
    SymCleanup(process);
#else
    (void)info;
#endif
}
#endif
static void capture_trace(RecompFailureInfo *info) {
#ifdef __EMSCRIPTEN__
    char stack[8192];
    info->native_frame_count = 0;
    emscripten_get_callstack(EM_LOG_JS_STACK, stack, sizeof(stack));
    fprintf(stderr, "WebAssembly call stack:\n%s\n", stack);
#else
#ifdef _WIN32
    info->native_frame_count = CaptureStackBackTrace(1, 64, info->native_frames, NULL);
#else
    (void)_Unwind_Backtrace(trace_frame, info);
#endif
    resolve_trace(info);
    fputs("Native call stack:\n", stderr);
#ifndef _WIN32
    char **symbols = backtrace_symbols(info->native_frames, (int)info->native_frame_count);
#endif
    for (size_t i = 0; i < info->native_frame_count; i++) {
#ifndef _WIN32
        if (symbols)
            fprintf(stderr, "  %s\n", symbols[i]);
        else
#endif
            fprintf(stderr, "  %p\n", info->native_frames[i]);
        if (info->native_sources[i])
            fprintf(stderr, "    at %s\n", info->native_sources[i]);
    }
#ifndef _WIN32
    free(symbols);
#endif
#endif
}

/* Failure paths are cold and never return. Keeping them out of line keeps
   the store fast paths small. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn, cold)) void recomp_fail(const char *msg, uint32_t address);
#endif

void recomp_set_failure_handler(RecompFailureHandler handler, void *userdata) {
    failure_handler = handler;
    failure_userdata = userdata;
}

void recomp_dispatch_failure(const RecompFailureInfo *info) {
    if (!reporting_failure) {
        reporting_failure = true;
        if (failure_handler)
            failure_handler(info, failure_userdata);
    }
    abort();
}

void recomp_dispatch_warning(const RecompFailureInfo *info) {
    if (reporting_failure)
        return;
    reporting_failure = true;
    if (failure_handler)
        failure_handler(info, failure_userdata);
    reporting_failure = false;
}

void recomp_warn(const char *message, uint32_t address) {
    if (reporting_failure)
        return;
    uint64_t hash = UINT64_C(14695981039346656037);
    for (const unsigned char *p = (const unsigned char *)message; *p; p++)
        hash = (hash ^ *p) * UINT64_C(1099511628211);
    for (unsigned i = 0; i < warning_site_count; i++)
        if (warning_sites[i].address == address && warning_sites[i].message_hash == hash)
            return;
    if (warning_site_count == sizeof(warning_sites) / sizeof(warning_sites[0])) {
        if (!warning_limit_reported) {
            fputs("recomp warning: diagnostic report limit reached\n", stderr);
            warning_limit_reported = true;
        }
        return;
    }
    warning_sites[warning_site_count++] = (RecompWarningSite){.address = address, .message_hash = hash};
    fprintf(stderr, "recomp warning: %s (0x%08x)\n", message, address);
    RecompFailureInfo info = {.message = message, .address = address, .warning = true};
    capture_trace(&info);
    reporting_failure = true;
    if (failure_handler)
        failure_handler(&info, failure_userdata);
    reporting_failure = false;
}

_Noreturn void recomp_fail(const char *message, uint32_t address) {
    fprintf(stderr, "recomp: %s (0x%08x)\n", message, address);
    if (!reporting_failure) {
        reporting_failure = true;
        RecompFailureInfo info = {
            .message = message, .address = address, .requested_bytes = failed_bytes, .ram_range = failed_ram_range};
        capture_trace(&info);
        if (failure_handler)
            failure_handler(&info, failure_userdata);
    }
    abort();
}

static _Noreturn void fail_ram(const char *message, uint32_t address, size_t bytes) {
    failed_ram_range = true;
    failed_bytes = bytes;
    recomp_fail(message, address);
}

static int compare_entries(const void *a, const void *b) {
    const RecompFunctionEntry *x = *(const RecompFunctionEntry *const *)a;
    const RecompFunctionEntry *y = *(const RecompFunctionEntry *const *)b;
    return (x->address > y->address) - (x->address < y->address);
}

static size_t function_hash(uint32_t address) {
    /* Mix the whole address: overlays and ROM mappings often share low bits. */
    uint32_t key = address >> 2;
    key = (key ^ (key >> 16)) * UINT32_C(0x7feb352d);
    key = (key ^ (key >> 15)) * UINT32_C(0x846ca68b);
    return key ^ (key >> 16);
}

static bool index_functions(Runtime *rt) {
    size_t count = rt->function_count;
    if (!count)
        return true;
    rt->function_index = malloc(count * sizeof(*rt->function_index));
    if (!rt->function_index)
        return false;
    for (size_t i = 0; i < count; i++)
        rt->function_index[i] = &rt->functions[i];
    qsort(rt->function_index, count, sizeof(*rt->function_index), compare_entries);

    /* Keep the table at most half full, with a zero slot ending every probe. */
    if (count > SIZE_MAX / 2)
        return false;
    size_t slots = 1;
    while (slots < count * 2) {
        if (slots > SIZE_MAX / 2)
            return false;
        slots *= 2;
    }
    if (slots > SIZE_MAX / sizeof(*rt->function_lookup))
        return false;
    rt->function_lookup = calloc(slots, sizeof(*rt->function_lookup));
    if (!rt->function_lookup)
        return false;
    rt->function_lookup_mask = slots - 1;
    for (size_t i = 0; i < count; i++) {
        uint32_t address = rt->function_index[i]->address;
        if (i && rt->function_index[i - 1]->address == address)
            continue;
        size_t slot = function_hash(address) & rt->function_lookup_mask;
        while (rt->function_lookup[slot])
            slot = (slot + 1) & rt->function_lookup_mask;
        rt->function_lookup[slot] = i + 1;
    }
    return true;
}

bool recomp_runtime_init(Runtime *rt, size_t ram_size, const RecompFunctionEntry *functions, size_t count,
                         const bool *loaded, size_t sections) {
    *rt = (Runtime){.interrupt_mask = UINT32_C(0x003fff01), .tlb_next_refill = 31};
    if (!ram_size || ram_size % 4 || ram_size > UINT32_C(0x20000000) || !sections || (count && !functions) ||
        count > SIZE_MAX / sizeof(*rt->function_index))
        return false;
    rt->ram_pages = calloc(UINT32_C(1) << (32 - RECOMP_RAM_PAGE_SHIFT), sizeof(*rt->ram_pages));
    rt->rdram = calloc(1, ram_size);
    rt->section_loaded = calloc(sections, sizeof(bool));
    if (!rt->ram_pages || !rt->rdram || !rt->section_loaded) {
        recomp_runtime_destroy(rt);
        return false;
    }
    rt->rdram_size = ram_size;
    for (uint32_t p = 0; p + RECOMP_RAM_PAGE_SIZE <= ram_size; p += RECOMP_RAM_PAGE_SIZE) {
        rt->ram_pages[p >> RECOMP_RAM_PAGE_SHIFT] = rt->rdram + p;
        /* Beyond the ordinary N64 RAM window, direct reads can select the cartridge. */
        if (p < 0x800000) {
            rt->ram_pages[(0x80000000u + p) >> RECOMP_RAM_PAGE_SHIFT] = rt->rdram + p;
            rt->ram_pages[(0xa0000000u + p) >> RECOMP_RAM_PAGE_SHIFT] = rt->rdram + p;
        }
    }
    rt->functions = functions;
    rt->function_count = count;
    rt->section_count = sections;
    if (!index_functions(rt)) {
        recomp_runtime_destroy(rt);
        return false;
    }
    if (loaded)
        memcpy(rt->section_loaded, loaded, sections * sizeof(bool));
    if (!recomp_timing_init(rt)) {
        recomp_runtime_destroy(rt);
        return false;
    }
    RECOMP_LOG("game", "runtime initialized: RAM=%zu bytes functions=%zu sections=%zu", ram_size, count, sections);
    return true;
}

void recomp_runtime_destroy(Runtime *rt) {
    RECOMP_LOG("game", "runtime shutdown: RAM=%zu bytes", rt->rdram_size);
    if (rt->destroy_scheduler)
        rt->destroy_scheduler(rt);
    if (rt->destroy_tasks)
        rt->destroy_tasks(rt);
    if (rt->destroy_io)
        rt->destroy_io(rt);
    if (rt->destroy_platform)
        rt->destroy_platform(rt);
    if (rt->destroy_clock)
        rt->destroy_clock(rt);
    recomp_timing_destroy(rt);
    recomp_live_destroy(rt);
#ifdef RECOMP_DEBUG
    recomp_debug_close_edges(rt);
    free(rt->stats.report);
#endif
    free(rt->ram_pages);
    free(rt->rdram);
    free(rt->section_loaded);
    free(rt->function_index);
    free(rt->function_lookup);
    if (failure_userdata == rt)
        recomp_set_failure_handler(NULL, NULL);
    *rt = (Runtime){0};
}

/* The registry groups entries by guest address. Multiple overlays can have
 * different entry points at the same address in the shared load slot. */
static size_t first_function(Runtime *rt, uint32_t address) {
    if (rt->function_lookup) {
        size_t slot = function_hash(address) & rt->function_lookup_mask;
        while (rt->function_lookup[slot]) {
            size_t index = rt->function_lookup[slot] - 1;
            if (rt->function_index[index]->address == address)
                return index;
            slot = (slot + 1) & rt->function_lookup_mask;
        }
    }
    return rt->function_count;
}

bool recomp_has_section_function(Runtime *rt, uint32_t address, uint32_t section) {
    for (size_t i = first_function(rt, address); i < rt->function_count && rt->function_index[i]->address == address;
         i++)
        if (rt->function_index[i]->section == section)
            return true;
    return false;
}

static RecompFunction loaded_function(Runtime *rt, uint32_t address, size_t first) {
    RecompFunction result = NULL;
    for (size_t i = first; i < rt->function_count && rt->function_index[i]->address == address; i++) {
        const RecompFunctionEntry *entry = rt->function_index[i];
        if (entry->address == address && entry->section < rt->section_count && rt->section_loaded[entry->section]) {
            if (result)
                recomp_fail("ambiguous loaded function", address);
            result = entry->function;
        }
    }
    return result;
}

uint32_t recomp_loaded_code_section(const Runtime *rt, uint32_t address) {
    uint32_t section = UINT32_MAX;
    if (!rt->code_regions)
        return section;
    for (size_t i = 0; i < rt->section_count; i++) {
        const RecompCodeRegion *region = &rt->code_regions[i];
        if (!rt->section_loaded[i] || address < region->vram || (uint64_t)(address - region->vram) + 4 > region->size)
            continue;
        if (section != UINT32_MAX)
            return UINT32_MAX;
        section = (uint32_t)i;
    }
    return section;
}

RecompFunction recomp_lookup_at(Runtime *rt, uint32_t address, uint32_t site, uint32_t section) {
    recomp_record_call(rt, address);
    address = recomp_canonical_function_address(rt, address);
    size_t first = first_function(rt, address);
    RecompFunction result = loaded_function(rt, address, first);
    if (!result) {
        if (first == rt->function_count || recomp_loaded_code_section(rt, address) != UINT32_MAX)
            result = recomp_live_lookup_at(rt, address, site, section);
        else
            result = recomp_live_loaded(rt, address);
    }
    if (!result)
        recomp_fail("unregistered or unloaded function", address);
    if (rt->prepare_call)
        rt->prepare_call(rt, address);
    return result;
}

RecompFunction recomp_lookup(Runtime *rt, uint32_t address) {
    return recomp_lookup_at(rt, address, 0, 0);
}

void recomp_call_at(Runtime *rt, MipsContext *ctx, uint32_t address, uint32_t site, uint32_t section) {
    recomp_lookup_at(rt, address, site, section)(rt, ctx);
}

bool recomp_has_function(Runtime *rt, uint32_t address) {
    address = recomp_canonical_function_address(rt, address);
    return loaded_function(rt, address, first_function(rt, address)) != NULL;
}

/* Identity-backed low RAM is available until a TLB tag covers the range.
 * Overlapping VPNs are legal when their ASIDs select distinct entries. */
static const RecompPageMapping *find_mapping(const Runtime *rt, uint32_t address, bool *tagged, bool cache) {
    const RecompPageMapping *match = NULL;
    *tagged = false;
    for (unsigned i = 0; i < 32; i++) {
        const RecompPageMapping *m = &rt->page_mappings[i];
        if (!m->installed || address - m->virtual_base >= 2 * m->page_size)
            continue;
        *tagged = true;
        if (!m->global && m->asid != (uint8_t)rt->tlb_entry_hi)
            continue;
        if (match) {
            if (cache)
                return NULL;
            recomp_fail("overlapping native page mappings", address);
        }
        match = m;
    }
    return match;
}

static uint32_t mapped_address(const RecompPageMapping *m, uint32_t address) {
    uint32_t offset = address - m->virtual_base;
    uint32_t half = recomp_tlb_page_base(m, offset >= m->page_size);
    return half == UINT32_MAX ? UINT32_MAX : half + (offset & (m->page_size - 1));
}

uint32_t recomp_probe_tlb(const Runtime *rt, uint32_t address) {
    bool tagged;
    const RecompPageMapping *m = find_mapping(rt, address, &tagged, false);
    return m ? mapped_address(m, address) : UINT32_MAX;
}

/* Return the contiguous part of a CPU range, allowing an owning pager to
 * resolve the complete request at once. Static mappings can change every 4 KiB. */
static uint32_t ram_chunk(Runtime *rt, uint32_t address, size_t *bytes, bool write, bool dma) {
    uint32_t physical = address;
    if (recomp_direct_address(address)) {
        physical &= UINT32_C(0x1fffffff);
    } else if (!(rt->resolve_address && rt->resolve_address(rt, address, *bytes, write, &physical))) {
        uint32_t available = RECOMP_RAM_PAGE_SIZE - (address & (RECOMP_RAM_PAGE_SIZE - 1));
        if (*bytes > available)
            *bytes = available;
        const uint8_t *page = recomp_ram_page(rt, address);
        if (page)
            return (uint32_t)(page - rt->rdram) + (address & (RECOMP_RAM_PAGE_SIZE - 1));

        bool tagged;
        const RecompPageMapping *m = find_mapping(rt, address, &tagged, false);
        if (m) {
            physical = mapped_address(m, address);
            if (physical == UINT32_MAX)
                recomp_fail("invalid native page", address);
            if (write && !dma && !(m->entry_lo[(address - m->virtual_base) >= m->page_size] & RECOMP_TLB_DIRTY))
                recomp_fail("write to read-only native page", address);
        } else if (tagged)
            recomp_fail("no native page for current ASID", address);
        else
            physical = address;
    }
    if (physical >= rt->rdram_size || *bytes > rt->rdram_size - physical)
        fail_ram("RAM address out of range", address, *bytes);
    return physical;
}

/* Only the initial DMA address goes through the TLB. The device then uses
 * the physical bus and can write through a CPU read-only alias. */
uint32_t recomp_dma_address(Runtime *rt, uint32_t address, size_t bytes, bool write) {
    size_t first = 1;
    uint32_t physical = ram_chunk(rt, address, &first, write, true);
    return recomp_physical_address(rt, physical, bytes);
}

static uint32_t ram_address(Runtime *rt, uint32_t address, size_t bytes, bool write) {
    size_t covered = bytes;
    uint32_t physical = ram_chunk(rt, address, &covered, write, false);
    while (covered < bytes) {
        if (covered > UINT32_MAX - address)
            recomp_fail("noncontiguous native page span", address);
        size_t chunk = bytes - covered;
        uint32_t next = ram_chunk(rt, address + (uint32_t)covered, &chunk, write, false);
        if (next != (uint64_t)physical + covered)
            recomp_fail("noncontiguous native page span", address);
        covered += chunk;
    }
    return physical;
}

uint32_t recomp_ram_address(Runtime *rt, uint32_t address, size_t bytes) {
    return ram_address(rt, address, bytes, false);
}

uint32_t recomp_ram_address_write_slow(Runtime *rt, uint32_t address, size_t bytes) {
    return ram_address(rt, address, bytes, true);
}

uint32_t recomp_physical_address(Runtime *rt, uint32_t address, size_t bytes) {
    if (address >= rt->rdram_size || bytes > rt->rdram_size - address)
        fail_ram("physical RAM address out of range", address, bytes);
    return address;
}

/* Rebuild only pages covered by a changed mapping. Invalid halves, overlaps
 * and partial backing pages stay on the checked translation path. */
static void refresh_ram_pages(Runtime *rt, uint32_t base, uint32_t bytes) {
    if (!rt->ram_pages || recomp_direct_address(base))
        return;
    uint32_t count = bytes >> RECOMP_RAM_PAGE_SHIFT;
    uint8_t **pages = rt->ram_pages + (base >> RECOMP_RAM_PAGE_SHIFT);
    if (rt->resolve_address) {
        memset(pages, 0, count * sizeof(*pages));
        return;
    }
    for (uint32_t i = 0; i < count; i++) {
        uint32_t address = base + (i << RECOMP_RAM_PAGE_SHIFT);
        bool tagged;
        const RecompPageMapping *m = find_mapping(rt, address, &tagged, true);
        /* Scalar loads and stores share the fast page table. Read-only entries
         * take the checked path so writes cannot bypass the dirty bit. */
        uint32_t physical = m && (m->entry_lo[(address - m->virtual_base) >= m->page_size] & RECOMP_TLB_DIRTY)
                                ? mapped_address(m, address)
                            : tagged ? UINT32_MAX
                                     : address;
        pages[i] = (uint64_t)physical + RECOMP_RAM_PAGE_SIZE <= rt->rdram_size ? rt->rdram + physical : NULL;
    }
}

void recomp_set_address_resolver(Runtime *rt, RecompAddressResolver resolver) {
    bool had_resolver = rt->resolve_address != NULL;
    rt->resolve_address = resolver;
    if (had_resolver == (resolver != NULL))
        return;
    refresh_ram_pages(rt, 0, (uint32_t)rt->rdram_size);
    for (unsigned i = 0; i < 32; i++) {
        const RecompPageMapping *m = &rt->page_mappings[i];
        if (m->installed)
            refresh_ram_pages(rt, m->virtual_base, 2 * m->page_size);
    }
}

void recomp_set_tlb_context(Runtime *rt, uint32_t context) {
    /* MTC0 writes PTEBase. BadVPN2 is updated by a translation miss. */
    rt->tlb_context = (context & UINT32_C(0xff800000)) | (rt->tlb_context & UINT32_C(0x007ffff0));
}

void recomp_set_tlb_wired(Runtime *rt, uint32_t wired) {
    rt->tlb_wired = wired & 0x3f;
    rt->tlb_next_refill = 31;
}

void recomp_set_tlb_hi(Runtime *rt, uint32_t entry_hi) {
    uint8_t old_asid = (uint8_t)rt->tlb_entry_hi, asid = (uint8_t)entry_hi;
    rt->tlb_entry_hi = entry_hi & UINT32_C(0xffffe0ff);
    if (old_asid == asid)
        return;
    recomp_pi_refresh_code_mappings(rt);
    for (unsigned i = 0; i < 32; i++) {
        const RecompPageMapping *m = &rt->page_mappings[i];
        if (m->installed && !m->global && (m->asid == old_asid || m->asid == asid)) {
            if (!rt->resolve_address)
                refresh_ram_pages(rt, m->virtual_base, 2 * m->page_size);
            if (rt->page_mapping_changed)
                rt->page_mapping_changed(rt, i);
        }
    }
}

static uint32_t tlb_page_size(uint32_t mask) {
    switch (mask) {
        case 0:
        case 0x6000:
        case 0x1e000:
        case 0x7e000:
        case 0x1fe000:
        case 0x7fe000:
        case 0x1ffe000:
            return (mask + 0x2000) / 2;
        default:
            recomp_fail("invalid TLB page mask", mask);
    }
}

static void install_tlb_entry(Runtime *rt, unsigned index, uint32_t size, uint32_t address, uint32_t lo0,
                              uint32_t lo1) {
    uint32_t base = address & ~(2 * size - 1);
    bool global = (lo0 & lo1 & RECOMP_TLB_GLOBAL) != 0;
    if (!global) {
        lo0 &= ~RECOMP_TLB_GLOBAL;
        lo1 &= ~RECOMP_TLB_GLOBAL;
    }
    RecompPageMapping old = rt->page_mappings[index];
    rt->page_mappings[index] = (RecompPageMapping){.virtual_base = base,
                                                   .page_size = size,
                                                   .entry_lo = {lo0, lo1},
                                                   .asid = (uint8_t)address,
                                                   .installed = true,
                                                   .global = global};
    if (!rt->resolve_address) {
        if (old.installed && (old.virtual_base != base || old.page_size != size))
            refresh_ram_pages(rt, old.virtual_base, 2 * old.page_size);
        refresh_ram_pages(rt, base, 2 * size);
    }
    recomp_pi_refresh_code_mappings(rt);
    if (rt->page_mapping_changed)
        rt->page_mapping_changed(rt, index);
}

void recomp_tlb_probe_index(Runtime *rt) {
    bool tagged;
    const RecompPageMapping *m = find_mapping(rt, rt->tlb_entry_hi & UINT32_C(0xffffe000), &tagged, false);
    rt->tlb_index = m ? (uint32_t)(m - rt->page_mappings) : UINT32_C(0x80000000);
}

void recomp_tlb_write_indexed(Runtime *rt) {
    install_tlb_entry(rt, rt->tlb_index & 31, tlb_page_size(rt->tlb_page_mask), rt->tlb_entry_hi, rt->tlb_entry_lo[0],
                      rt->tlb_entry_lo[1]);
}

void recomp_tlb_read_indexed(Runtime *rt) {
    const RecompPageMapping *m = &rt->page_mappings[rt->tlb_index & 31];
    rt->tlb_page_mask = m->installed ? (2 * m->page_size - 1) & UINT32_C(0x01ffe000) : 0;
    rt->tlb_entry_lo[0] = m->entry_lo[0];
    rt->tlb_entry_lo[1] = m->entry_lo[1];
    recomp_set_tlb_hi(rt, m->installed ? m->virtual_base | m->asid : UINT32_C(0x80000000));
}

void recomp_tlb_write_random(Runtime *rt) {
    /* Replacement advances per TLBWR across the unwired slots. */
    unsigned slot = rt->tlb_next_refill;
    rt->tlb_next_refill = slot == (rt->tlb_wired & 31) ? 31 : slot - 1;
    install_tlb_entry(rt, slot, tlb_page_size(rt->tlb_page_mask), rt->tlb_entry_hi, rt->tlb_entry_lo[0],
                      rt->tlb_entry_lo[1]);
}

uint32_t recomp_tlb_table_word(Runtime *rt, uint32_t address) {
    if ((address & 3) || !recomp_direct_address(address))
        recomp_fail("invalid direct-mapped refill table address", address);
    uint32_t physical = recomp_physical_address(rt, address & UINT32_C(0x1fffffff), 4);
    return recomp_ram_load32(rt->rdram, physical);
}

void recomp_tlb_exception_address(Runtime *rt, uint32_t address) {
    rt->tlb_bad_vaddr = address;
    rt->tlb_context = (rt->tlb_context & UINT32_C(0xff800000)) | ((address >> 9) & UINT32_C(0x007ffff0));
    recomp_set_tlb_hi(rt, (address & UINT32_C(0xffffe000)) | (rt->tlb_entry_hi & 0xff));
}

static void prepare_paged_code(Runtime *rt, uint32_t address) {
    const RecompCodePager *pager = rt->code_pager;
    if (address - pager->virtual_base >= pager->virtual_size)
        return;
    for (;;) {
        bool tagged;
        const RecompPageMapping *m = find_mapping(rt, address, &tagged, false);
        if (m) {
            uint32_t physical = mapped_address(m, address);
            if (physical != UINT32_MAX) {
                if (physical >= rt->rdram_size)
                    recomp_fail("paged code address outside RDRAM", address);
                return;
            }
        }
        if (m) {
            /* The VPN already matched an invalid half. libultra delivers TLBL
             * to the guest worker, which removes the tag and fills the page. */
            recomp_thread_fault(rt, pager->faulted_thread, address, 8);
        } else {
            recomp_tlb_exception_address(rt, address);
            for (size_t i = 0; i < pager->word_count; i++) {
                if (recomp_ram_load32(rt->rdram, (uint32_t)i * 4) != pager->words[i])
                    recomp_fail("installed UTLB refill vector differs from translated code",
                                0x80000000u + (uint32_t)i * 4);
            }
            pager->refill(rt);
        }
    }
}

static bool resolve_paged_code(Runtime *rt, uint32_t address, size_t bytes, bool write, uint32_t *physical) {
    (void)bytes;
    (void)physical;
    if (write && address - rt->code_pager->virtual_base < rt->code_pager->virtual_size)
        recomp_fail("write to paged ROM code", address);
    prepare_paged_code(rt, address);
    return false;
}

void recomp_install_code_pager(Runtime *rt, const RecompCodePager *pager) {
    if (rt->resolve_address || rt->prepare_call || !pager || !pager->refill || !pager->words || !pager->word_count ||
        pager->word_count > 32 || rt->rdram_size < pager->word_count * 4 || !pager->virtual_size ||
        (uint64_t)pager->virtual_base + pager->virtual_size > UINT64_C(0x80000000) || !pager->faulted_thread)
        recomp_fail("invalid UTLB code pager configuration", 0);
    rt->code_pager = pager;
    recomp_set_address_resolver(rt, resolve_paged_code);
    rt->prepare_call = prepare_paged_code;
}

static bool si_word_address(uint32_t bus) {
    return (bus >= RECOMP_SI_DRAM_ADDR && bus <= RECOMP_SI_STATUS) ||
           (bus >= RECOMP_PIF_RAM && bus < RECOMP_PIF_RAM + 64);
}

static bool cartridge_read(const Runtime *rt, uint32_t address) {
    uint32_t bus = address & UINT32_C(0x1fffffff);
    return rt->rom && recomp_direct_address(address) && bus >= UINT32_C(0x10000000) && bus < UINT32_C(0x1fc00000);
}

bool recomp_is_viewer_unmapped(const Runtime *rt, uint32_t bus) {
    /* Retail cartridges have no IS-Viewer print buffer. A larger cartridge
     * can have real ROM at the same address. */
    return rt->rom && bus >= 0x13ff0000 && bus < 0x14000000 && bus - 0x10000000 >= rt->rom_size;
}

/* Keep the cartridge read independent of the registers needed for RAM translation. */
#if defined(_MSC_VER)
__declspec(noinline)
#elif defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
static uint64_t load_ram_slow(Runtime *rt, uint32_t address, unsigned bytes) {
    uint32_t p = ram_address(rt, address, bytes, false);
    if (bytes == 1)
        return recomp_ram_load8(rt->rdram, p);
    if (bytes == 4 && !(p & 3))
        return recomp_ram_load32(rt->rdram, p);
    if (bytes == 8 && !(p & 3))
        return recomp_ram_load64(rt->rdram, p);
    if (bytes == 2 && !(p & 1))
        return recomp_ram_load16(rt->rdram, p);
    uint64_t value = 0;
    /* Guest big-endian bytes reside in word-swapped storage. */
    for (unsigned i = 0; i < bytes; i++)
        value = (value << 8) | rt->rdram[(p + i) ^ 3];
    return value;
}

uint64_t recomp_load_slow(Runtime *rt, uint32_t address, unsigned bytes) {
#ifdef RECOMP_DEBUG
    if (!(bytes == 1 || bytes == 2 || bytes == 4 || bytes == 8))
        recomp_fail("invalid load width", address);
    if (address % bytes)
        fail_ram("unaligned load", address, bytes);
#endif
    if (bytes == 4 && recomp_direct_address(address)) {
        uint32_t bus = address & UINT32_C(0x1fffffff);
        if (recomp_is_viewer_unmapped(rt, bus))
            return 0;
        if (si_word_address(bus))
            return recomp_si_read_word(rt, bus);
        uint32_t flash_word;
        if (bus >= 0x08000000 && recomp_flash_mapped_word(rt, bus, &flash_word, false))
            return flash_word;
        if (bus >= 0x04600014 && bus <= 0x04600030 && !(bus & 3)) {
            unsigned index = (bus - 0x04600014) / 4;
            return rt->pi_timing[index / 4][index % 4];
        }
        if (bus >= 0x04000000 && bus < 0x04002000)
            return recomp_task_read_sp_word(rt, bus);
        switch (bus) {
            case 0x04040010: /* SP_STATUS */
                return recomp_task_sp_status(rt);
            case 0x04500004: /* AI_LEN */
                return recomp_ai_state(rt).length;
            case 0x0450000c: { /* AI_STATUS */
                uint32_t queued = recomp_ai_state(rt).queued;
                return (queued ? UINT32_C(0x40000000) : 0) | (queued == 2 ? UINT32_C(0x80000000) : 0);
            }
            case 0x04600010: /* PI_STATUS: the native PI completes DMA synchronously. */
                return 0;
        }
    }
    /* Some games read cartridge integrity words directly instead of calling
     * osPiRawReadIo. Use the attached, verified canonical ROM, never RDRAM. */
    if (cartridge_read(rt, address)) {
        size_t offset = (address & UINT32_C(0x1fffffff)) - UINT32_C(0x10000000);
        if (offset > rt->rom_size || bytes > rt->rom_size - offset)
            recomp_fail("cartridge read outside attached ROM", address);
        const uint8_t *rom = rt->rom + offset;
        if (bytes == 4)
            return (uint32_t)rom[0] << 24 | (uint32_t)rom[1] << 16 | (uint32_t)rom[2] << 8 | rom[3];
        uint64_t value = 0;
        for (unsigned i = 0; i < bytes; i++)
            value = (value << 8) | rom[i];
        return value;
    }
    return load_ram_slow(rt, address, bytes);
}

void recomp_store_slow(Runtime *rt, uint32_t address, uint64_t value, unsigned bytes) {
#ifdef RECOMP_DEBUG
    if (!(bytes == 1 || bytes == 2 || bytes == 4 || bytes == 8))
        recomp_fail("invalid store width", address);
    if (address % bytes)
        fail_ram("unaligned store", address, bytes);
#endif
    if (bytes == 4 && recomp_direct_address(address)) {
        uint32_t bus = address & UINT32_C(0x1fffffff);
        if (recomp_is_viewer_unmapped(rt, bus))
            return;
        if (si_word_address(bus)) {
            recomp_si_write_word(rt, bus, (uint32_t)value);
            return;
        }
        uint32_t flash_word = (uint32_t)value;
        if (bus >= 0x08000000 && recomp_flash_mapped_word(rt, bus, &flash_word, true))
            return;
        if (bus >= 0x04600014 && bus <= 0x04600030 && !(bus & 3)) {
            static const uint8_t masks[] = {0xff, 0xff, 0x0f, 0x03};
            unsigned index = (bus - 0x04600014) / 4;
            rt->pi_timing[index / 4][index % 4] = (uint8_t)value & masks[index % 4];
            return;
        }
        if (bus >= 0x04000000 && bus < 0x04002000) {
            recomp_task_write_sp_word(rt, bus, (uint32_t)value);
            return;
        }
        switch (bus) {
            case 0x04040010:
                recomp_task_set_sp_status(rt, (uint32_t)value);
                return;
            case 0x04500010: /* AI_DACRATE */
            case 0x04500014: /* AI_BITRATE */
                recomp_ai_write_rate(rt, bus, (uint32_t)value);
                return;
            case 0x04600010:
                /* PI reset and interrupt clear. No transfer is in flight, and
                 * completion messages already delivered belong to the guest. */
                return;
        }
    }
    uint32_t p = ram_address(rt, address, bytes, true);
    if (bytes == 1) {
        recomp_ram_store8(rt->rdram, p, (uint8_t)value);
        return;
    }
    if (bytes == 4 && !(p & 3)) {
        recomp_ram_store32(rt->rdram, p, (uint32_t)value);
        return;
    }
    if (bytes == 8 && !(p & 3)) {
        recomp_ram_store64(rt->rdram, p, value);
        return;
    }
    if (bytes == 2 && !(p & 1)) {
        recomp_ram_store16(rt->rdram, p, (uint16_t)value);
        return;
    }
    for (unsigned i = 0; i < bytes; i++)
        rt->rdram[(p + i) ^ 3] = (uint8_t)(value >> (8 * (bytes - i - 1)));
}

static void copy_guest_bytes(uint8_t *ram, uint32_t physical, const uint8_t *source, size_t bytes) {
    for (size_t i = 0; i < bytes; i++)
        recomp_ram_store8(ram, physical + (uint32_t)i, source[i]);
}

void recomp_copy_to_ram(Runtime *rt, uint32_t address, const uint8_t *source, size_t bytes) {
    uint32_t physical = ram_address(rt, address, bytes, true);
    copy_guest_bytes(rt->rdram, physical, source, bytes);
}

void recomp_copy_to_physical(Runtime *rt, uint32_t physical, const uint8_t *source, size_t bytes) {
    copy_guest_bytes(rt->rdram, recomp_physical_address(rt, physical, bytes), source, bytes);
}

void recomp_copy_from_physical(Runtime *rt, uint8_t *dest, uint32_t physical, size_t bytes) {
    recomp_physical_address(rt, physical, bytes);
    for (size_t i = 0; i < bytes; i++)
        dest[i] = recomp_ram_load8(rt->rdram, physical + (uint32_t)i);
}

/* A custom pager can yield or evict a previously resolved source when resolving
 * the destination. Keep its reads/writes separate, like generated guest code.
 * Fixed mappings can use blocks, bounded by the smallest libultra page (4 KiB). */
static bool paged_address(Runtime *rt, uint32_t address) {
    return rt->resolve_address && !recomp_direct_address(address);
}

static size_t memory_span(uint32_t address, size_t bytes, bool backward) {
    size_t span = recomp_direct_address(address) ? bytes
                  : backward                     ? (address & 0xfff) + 1
                                                 : 0x1000 - (address & 0xfff);
    return span < bytes ? span : bytes;
}

void recomp_copy_ram(Runtime *rt, uint32_t dest, uint32_t src, uint32_t bytes, bool backward) {
    if (!bytes)
        return;
    if ((uint64_t)dest + bytes > UINT64_C(0x100000000) || (uint64_t)src + bytes > UINT64_C(0x100000000))
        fail_ram("memory copy span overflows", dest, bytes);
    if (paged_address(rt, dest) || paged_address(rt, src) || cartridge_read(rt, src)) {
        for (uint32_t n = 0; n < bytes; n++) {
            uint32_t i = backward ? bytes - 1 - n : n;
            uint64_t value = recomp_load(rt, src + i, 1);
            recomp_store(rt, dest + i, value, 1);
        }
        return;
    }
    while (bytes) {
        uint32_t d = backward ? dest + bytes - 1 : dest;
        uint32_t s = backward ? src + bytes - 1 : src;
        size_t span = memory_span(d, bytes, backward);
        size_t source_span = memory_span(s, bytes, backward);
        if (span > source_span)
            span = source_span;
        if (backward) {
            d -= (uint32_t)span - 1;
            s -= (uint32_t)span - 1;
        }
        uint32_t p = ram_address(rt, d, span, true), q = ram_address(rt, s, span, false);
        /* Whole words have identical storage order only when both ends align.
         * Copy the head/tail as guest bytes; libc handles the aligned middle. */
        if (!(p & 3) && !(q & 3) && !(span & 3)) {
            memmove(rt->rdram + p, rt->rdram + q, span);
        } else if ((p & 3) == (q & 3)) {
            size_t head = (4 - (p & 3)) & 3;
            if (head > span)
                head = span;
            size_t middle = (span - head) & ~(size_t)3;
            if (backward) {
                for (size_t i = span; i > head + middle;) {
                    i--;
                    rt->rdram[(p + i) ^ 3] = rt->rdram[(q + i) ^ 3];
                }
                memmove(rt->rdram + p + head, rt->rdram + q + head, middle);
                for (size_t i = head; i;) {
                    i--;
                    rt->rdram[(p + i) ^ 3] = rt->rdram[(q + i) ^ 3];
                }
            } else {
                for (size_t i = 0; i < head; i++)
                    rt->rdram[(p + i) ^ 3] = rt->rdram[(q + i) ^ 3];
                memmove(rt->rdram + p + head, rt->rdram + q + head, middle);
                for (size_t i = head + middle; i < span; i++)
                    rt->rdram[(p + i) ^ 3] = rt->rdram[(q + i) ^ 3];
            }
        } else {
            for (size_t n = 0; n < span; n++) {
                size_t i = backward ? span - 1 - n : n;
                rt->rdram[(p + i) ^ 3] = rt->rdram[(q + i) ^ 3];
            }
        }
        bytes -= (uint32_t)span;
        if (!backward) {
            dest += (uint32_t)span;
            src += (uint32_t)span;
        }
    }
}

void recomp_fill_ram(Runtime *rt, uint32_t dest, uint8_t value, uint32_t bytes) {
    if ((uint64_t)dest + bytes > UINT64_C(0x100000000))
        fail_ram("memory fill span overflows", dest, bytes);
    while (bytes) {
        size_t span = memory_span(dest, bytes, false);
        uint32_t p = ram_address(rt, dest, span, true);
        size_t head = (4 - (p & 3)) & 3;
        if (head > span)
            head = span;
        size_t middle = (span - head) & ~(size_t)3;
        for (size_t i = 0; i < head; i++)
            rt->rdram[(p + i) ^ 3] = value;
        memset(rt->rdram + p + head, value, middle);
        for (size_t i = head + middle; i < span; i++)
            rt->rdram[(p + i) ^ 3] = value;
        dest += (uint32_t)span;
        bytes -= (uint32_t)span;
    }
}

uint64_t recomp_load_merge(Runtime *rt, uint32_t address, uint64_t old, unsigned width, bool left) {
    if (width != 4 && width != 8)
        recomp_fail("invalid merge load width", address);
    unsigned offset = address & (width - 1), count = left ? width - offset : offset + 1;
    uint32_t base = address - offset;
    uint64_t full = width == 4 ? UINT32_MAX : UINT64_MAX;
    unsigned shift = (width - count) * 8;
    uint64_t mask = full >> shift, value = 0;
    uint8_t *page = recomp_ram_page(rt, base);
    if (page) {
        uint32_t p = base & (RECOMP_RAM_PAGE_SIZE - 1);
        uint64_t word = width == 4 ? recomp_ram_load32(page, p) : recomp_ram_load64(page, p);
        value = left ? word & mask : word >> shift;
    } else {
        /* Cartridge bounds and custom pagers observe the individual byte reads. */
        uint32_t start = left ? address : base;
        for (unsigned i = 0; i < count; i++)
            value = (value << 8) | recomp_load(rt, start + i, 1);
    }
    if (left) {
        value <<= shift;
        mask <<= shift;
    }
    return (old & (full ^ mask)) | value;
}

void recomp_store_merge(Runtime *rt, uint32_t address, uint64_t value, unsigned width, bool left) {
    if (width != 4 && width != 8)
        recomp_fail("invalid merge store width", address);
    unsigned offset = address & (width - 1), count = left ? width - offset : offset + 1;
    uint32_t start = left ? address : address - offset;
    uint32_t p = start & (RECOMP_RAM_PAGE_SIZE - 1);
    uint8_t *ram = recomp_ram_page(rt, start);
    if (!ram) {
        p = ram_address(rt, start, count, true);
        ram = rt->rdram;
    }
    /* Put the first selected byte at the top, then write only the selected lanes. */
    value <<= (8 - (left ? width : count)) * 8;
    for (unsigned i = 0; i < count; i++) {
        recomp_ram_store8(ram, p + i, (uint8_t)(value >> 56));
        value <<= 8;
    }
}
