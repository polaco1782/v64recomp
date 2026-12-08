#ifndef RECOMP_H
#define RECOMP_H

#include "host.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#if defined(_WIN32) || (defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
#define RECOMP_LITTLE_ENDIAN_HOST 1
#else
#define RECOMP_LITTLE_ENDIAN_HOST 0
#endif

/* Set to 0 to disable optional intrinsics; compiler -D overrides this default. */
#ifndef USE_INTRISICS
#define USE_INTRISICS 1
#endif
#if USE_INTRISICS && (defined(__SSE2__) || defined(_M_X64))
#include <emmintrin.h>
#endif
#if USE_INTRISICS && defined(_MSC_VER) && defined(_M_X64)
#include <intrin.h>
#endif

/* Sign-extend to the 64-bit GPR bit pattern; each argument is evaluated once. */
#define mips_s32(x) ((uint64_t)(int64_t)(int32_t)(x))
#define mips_s16(x) ((uint64_t)(int64_t)(int16_t)(x))
#define mips_s8(x) ((uint64_t)(int64_t)(int8_t)(x))

#ifdef __cplusplus
extern "C" {
#endif

typedef struct MipsContext {
    uint64_t gpr[32];
    uint64_t hi, lo;
    uint32_t fpr[32], fcr31;
    uint32_t pc;           /* Debug instruction/call location; thread entry in Release. Not execution state. */
    uint32_t fpr_high[32]; /* Independent upper words when Status.FR is one. */
    bool fpu_fr1;
    bool cpu_cu0; /* Status.CU0 can be read back during SDK bootstrap. */
} MipsContext;

/* MIPS o32 general-purpose registers. Register zero always reads as zero. */
#define mips_reg_zero(ctx) ((void)(ctx), UINT64_C(0))
#define mips_reg_at(ctx) ((ctx)->gpr[1])
#define mips_reg_v0(ctx) ((ctx)->gpr[2])
#define mips_reg_v1(ctx) ((ctx)->gpr[3])
#define mips_reg_a0(ctx) ((ctx)->gpr[4])
#define mips_reg_a1(ctx) ((ctx)->gpr[5])
#define mips_reg_a2(ctx) ((ctx)->gpr[6])
#define mips_reg_a3(ctx) ((ctx)->gpr[7])
#define mips_reg_t0(ctx) ((ctx)->gpr[8])
#define mips_reg_t1(ctx) ((ctx)->gpr[9])
#define mips_reg_t2(ctx) ((ctx)->gpr[10])
#define mips_reg_t3(ctx) ((ctx)->gpr[11])
#define mips_reg_t4(ctx) ((ctx)->gpr[12])
#define mips_reg_t5(ctx) ((ctx)->gpr[13])
#define mips_reg_t6(ctx) ((ctx)->gpr[14])
#define mips_reg_t7(ctx) ((ctx)->gpr[15])
#define mips_reg_s0(ctx) ((ctx)->gpr[16])
#define mips_reg_s1(ctx) ((ctx)->gpr[17])
#define mips_reg_s2(ctx) ((ctx)->gpr[18])
#define mips_reg_s3(ctx) ((ctx)->gpr[19])
#define mips_reg_s4(ctx) ((ctx)->gpr[20])
#define mips_reg_s5(ctx) ((ctx)->gpr[21])
#define mips_reg_s6(ctx) ((ctx)->gpr[22])
#define mips_reg_s7(ctx) ((ctx)->gpr[23])
#define mips_reg_t8(ctx) ((ctx)->gpr[24])
#define mips_reg_t9(ctx) ((ctx)->gpr[25])
#define mips_reg_k0(ctx) ((ctx)->gpr[26])
#define mips_reg_k1(ctx) ((ctx)->gpr[27])
#define mips_reg_gp(ctx) ((ctx)->gpr[28])
#define mips_reg_sp(ctx) ((ctx)->gpr[29])
#define mips_reg_fp(ctx) ((ctx)->gpr[30])
#define mips_reg_s8(ctx) mips_reg_fp(ctx)
#define mips_reg_ra(ctx) ((ctx)->gpr[31])

typedef struct Runtime Runtime;
typedef struct RecompScheduler RecompScheduler;
typedef struct RecompTiming RecompTiming;
typedef struct RecompClock RecompClock;
typedef struct RecompPlatform RecompPlatform;
typedef struct RecompTasks RecompTasks;
typedef struct RecompIO RecompIO;
typedef void (*RecompFunction)(Runtime *, MipsContext *);
/* Optional native loader for game-specific virtual memory. Return false for
 * addresses it does not own; handled spans must resolve to contiguous RDRAM. */
typedef bool (*RecompAddressResolver)(Runtime *, uint32_t, size_t, bool write, uint32_t *);

typedef struct RecompFunctionEntry {
    uint32_t address, size, section;
    RecompFunction function;
    const char *name;
} RecompFunctionEntry;

/* Page pairs installed through libultra. An invalid half has physical address UINT32_MAX. */
typedef struct RecompPageMapping {
    uint32_t virtual_base, page_size, entry_lo[2];
    uint8_t asid;
    bool installed, global;
} RecompPageMapping;

typedef struct RecompCodeRegion {
    uint32_t vram, size;
} RecompCodeRegion;

#ifdef RECOMP_DEBUG
/* Owner-thread totals for this runtime, including work on guest fibers. */
typedef struct RecompDebugStats {
    uint64_t mips, calls, os_calls, presentations;
    uint64_t display_lists, audio_tasks, rsp_instructions, raw_dp_buffers, rdp_words;
    uint64_t pi_transfers, pi_bytes, ai_bytes, dispatches, checkpoints, sends, receives, timers;
    struct RecompStatsReport *report;
} RecompDebugStats;
#endif

struct Runtime {
    /* Keep frequently accessed fields first for compact native member offsets. */
    uint8_t *rdram;
    size_t rdram_size;
    /* Word-swapped backing at the start of each full guest page, NULL for slow accesses. */
    uint8_t **ram_pages;
    const RecompFunctionEntry *functions;
    size_t function_count;
    bool *section_loaded;
    size_t section_count;
    RecompScheduler *scheduler;
    void (*destroy_scheduler)(Runtime *);
    /* Decision may advance scheduler counters, but must not inspect/mutate
     * guest context or yield. Invoke checkpoint only after flushing GPRs. */
    bool (*checkpoint_due)(Runtime *, bool force_yield);
    void (*checkpoint)(Runtime *);
    void (*idle_checkpoint)(Runtime *, int32_t yield_section);
    RecompTiming *timing; /* Optional shared timing report; serialized access. */
    RecompClock *clock;
    RecompPlatform *platform;
    void (*destroy_clock)(Runtime *);
    void (*destroy_platform)(Runtime *);
    void (*poll_clock)(Runtime *);
    void (*poll_platform)(Runtime *);
    const uint8_t *rom; /* Verified canonical bytes, owned by the caller. */
    size_t rom_size;
    /* PI domain timing registers in bus order: latency, pulse width, page size, release. */
    uint8_t pi_timing[2][4];
    uint8_t rom_sha1[20];
    const char *live_patch_dir; /* Default control directory for this game. */
    const char *live_patch_python, *live_patch_script, *live_patch_game, *live_patch_build_dir;
    void *live_modules; /* Shared repair modules; unloaded after guest threads stop. */
    const RecompCodeRegion *code_regions;
    struct LiveDiscovery *live_discoveries;
    bool live_discoveries_incomplete;
    bool platform_initialized;
    /* Raw RDP DMA snapshots a physical span with the guest parked through completion. */
    bool (*submit_dp_buffer)(void *renderer, uint32_t physical, uint32_t size);
    bool (*submit_dp_words)(void *renderer, const uint32_t *, size_t count);
    void *dp_renderer;
    RecompTasks *tasks;
    void (*destroy_tasks)(Runtime *);
    void (*poll_tasks)(Runtime *);
    RecompIO *io;
    void (*destroy_io)(Runtime *);
    void (*poll_io)(Runtime *);
    const RecompFunctionEntry **function_index; /* Sorted once at init; original registry order is retained. */
    size_t *function_lookup;                    /* Hash slots hold the first sorted index + 1 for each guest address. */
    size_t function_lookup_mask;
    RecompAddressResolver resolve_address;
    void (*prepare_call)(Runtime *, uint32_t);

    union {
        void *address_userdata; /* Private state for the installed address resolver. */
        const struct RecompCodePager *code_pager;
    };

    /* Optional game loader: map relocated entries to their compiled addresses. */
    uint32_t (*canonical_function_address)(Runtime *, uint32_t);
    uint32_t (*relocated_address)(Runtime *, uint32_t section, uint32_t address);
    bool interrupts_disabled;                          /* Native OS critical section; serialized guest scheduling. */
    uint32_t interrupt_mask;                           /* Logical SDK CPU/RCP interrupt mask. */
    uint32_t software_interrupts;                      /* Pending CPU software interrupts in Cause bit positions. */
    uint32_t tlb_entry_hi, tlb_context, tlb_bad_vaddr; /* Word view of the active 32-bit guest address space. */
    uint32_t tlb_index, tlb_page_mask, tlb_entry_lo[2];
    uint8_t tlb_wired, tlb_next_refill;
    RecompPageMapping page_mappings[32];
    void (*page_mapping_changed)(Runtime *, unsigned index);
#ifdef RECOMP_DEBUG
    /* Shared crash history; guest execution is serialized by the scheduler. */
    uint32_t recent_calls[128];
    unsigned recent_call_next, recent_call_count;
    RecompDebugStats stats;
#endif
};

/* Record the guest PC for Debug diagnostics. */
#ifdef RECOMP_DEBUG
#define RECOMP_TRACE(context, address) ((context)->pc = (address))
#define RECOMP_STAT_ADD(rt, field, n) ((void)((rt)->stats.field += (n)))
#define RECOMP_INSTRUCTION(rt, ctx, addr) (RECOMP_STAT_ADD(rt, mips, 1), RECOMP_TRACE(ctx, addr))
#else
#define RECOMP_TRACE(context, address) ((void)0)
#define RECOMP_STAT_ADD(rt, field, n) ((void)0)
#define RECOMP_INSTRUCTION(rt, ctx, addr) ((void)0)
#endif

uint32_t recomp_cpu_read_count(Runtime *);
uint32_t recomp_cpu_read_status(const Runtime *, const MipsContext *);
uint32_t recomp_cpu_read_compare(Runtime *);
void recomp_cpu_write_count(Runtime *, uint32_t value);
void recomp_cpu_write_compare(Runtime *, uint32_t value);
void recomp_tlb_probe_index(Runtime *);
void recomp_tlb_write_indexed(Runtime *);
void recomp_tlb_read_indexed(Runtime *);
void recomp_set_tlb_hi(Runtime *, uint32_t entry_hi);
void recomp_set_tlb_context(Runtime *, uint32_t context);
void recomp_set_tlb_wired(Runtime *, uint32_t wired);
bool recomp_runtime_init(Runtime *, size_t, const RecompFunctionEntry *, size_t, const bool *, size_t);
void recomp_runtime_destroy(Runtime *);
#ifdef RECOMP_DEBUG
/* A checked OS binding supplies its guest symbol to the next handler entry. */
void recomp_debug_name_os(Runtime *, const MipsContext *, const char *);
#ifdef RECOMP_LIVE_MODULE
#pragma weak recomp_debug_name_os
#define RECOMP_NAME_OS(rt, ctx, name)                                                                                  \
    do {                                                                                                               \
        if (recomp_debug_name_os)                                                                                      \
            recomp_debug_name_os(rt, ctx, name);                                                                       \
    } while (0)
#else
#define RECOMP_NAME_OS(rt, ctx, name) recomp_debug_name_os(rt, ctx, name)
#endif
void recomp_debug_open_edges(Runtime *, const char *path, const uint8_t sha1[20], const char *layout,
                             const RecompCodeRegion *, size_t);
void recomp_debug_close_edges(Runtime *);
extern Runtime *recomp_edge_owner;

enum RecompEdgeKind {
    RECOMP_EDGE_CALL,
    RECOMP_EDGE_JUMP,
    RECOMP_EDGE_TAIL,
    RECOMP_EDGE_RETURN,
    RECOMP_EDGE_RELOCATED_CALL
};

void recomp_debug_edge(Runtime *, uint32_t section, uint32_t pc, uint32_t destination, enum RecompEdgeKind kind);
#ifdef RECOMP_LIVE_MODULE
#pragma weak recomp_debug_edge
#define RECOMP_EDGE(rt, section, pc, dst, kind)                                                                        \
    do {                                                                                                               \
        if (recomp_debug_edge)                                                                                         \
            recomp_debug_edge(rt, section, pc, dst, kind);                                                             \
    } while (0)
#else
#define RECOMP_EDGE(rt, section, pc, dst, kind)                                                                        \
    do {                                                                                                               \
        if (recomp_edge_owner == (rt))                                                                                 \
            recomp_debug_edge(rt, section, pc, dst, kind);                                                             \
    } while (0)
#endif
extern bool recomp_debug_trace_calls;
void recomp_debug_trace_call(uint32_t address);
#else
#define RECOMP_EDGE(...) ((void)0)
#endif
static inline void recomp_record_call(Runtime *rt, uint32_t address) {
#ifdef RECOMP_DEBUG
    RECOMP_STAT_ADD(rt, calls, 1);
    if (recomp_debug_trace_calls)
        recomp_debug_trace_call(address);
    rt->recent_calls[rt->recent_call_next] = address;
    rt->recent_call_next = (rt->recent_call_next + 1) % 128;
    if (rt->recent_call_count < 128)
        rt->recent_call_count++;
#else
    (void)rt;
    (void)address;
#endif
}

RecompFunction recomp_lookup(Runtime *, uint32_t);
RecompFunction recomp_lookup_at(Runtime *, uint32_t address, uint32_t site, uint32_t section);
#ifdef RECOMP_LIVE_MODULE
/* A running executable may predate site-aware lookup in its repair module. */
#pragma weak recomp_lookup_at

static inline RecompFunction recomp_module_lookup_at(Runtime *rt, uint32_t address, uint32_t site, uint32_t section) {
    return recomp_lookup_at ? recomp_lookup_at(rt, address, site, section) : recomp_lookup(rt, address);
}

#define recomp_lookup_at recomp_module_lookup_at
#endif
void recomp_call_at(Runtime *, MipsContext *, uint32_t target, uint32_t site, uint32_t section);
uint32_t recomp_loaded_code_section(const Runtime *, uint32_t address);
bool recomp_has_function(Runtime *, uint32_t);
bool recomp_has_section_function(Runtime *, uint32_t address, uint32_t section);
RecompFunction recomp_live_loaded(Runtime *, uint32_t);
RecompFunction recomp_live_lookup(Runtime *, uint32_t);
RecompFunction recomp_live_lookup_at(Runtime *, uint32_t address, uint32_t site, uint32_t section);
/* Called only at an explicitly checked indirect-call miss. */
void recomp_live_checked_call(Runtime *, MipsContext *, uint32_t target, uint32_t site, uint32_t section);
void recomp_live_checked_jump(Runtime *, MipsContext *, uint32_t target, uint32_t site, uint32_t section,
                              uint32_t return_address, uint32_t entry_stack_pointer);
void recomp_live_indirect_jump(Runtime *, MipsContext *, uint32_t target, uint32_t site, uint32_t section,
                               uint32_t return_address, uint32_t entry_stack_pointer);
bool recomp_live_boundary(Runtime *, MipsContext *, uint32_t address);
void recomp_live_destroy(Runtime *);

static inline uint32_t recomp_relocated_address(Runtime *rt, uint32_t section, uint32_t address) {
    return rt->relocated_address ? rt->relocated_address(rt, section, address) : address;
}

static inline uint32_t recomp_canonical_function_address(Runtime *rt, uint32_t address) {
    return rt->canonical_function_address ? rt->canonical_function_address(rt, address) : address;
}

typedef struct RecompFailureInfo {
    const char *message;
    uint32_t address;
    size_t requested_bytes;
    bool ram_range;
    bool warning;
    void *native_frames[64];
    const char *native_sources[64]; /* Captured file:line, NULL when unavailable. */
    size_t native_frame_count;
} RecompFailureInfo;

typedef void (*RecompFailureHandler)(const RecompFailureInfo *, void *);
/* Owner-thread observer for controlled failures and recoverable warnings. */
void recomp_set_failure_handler(RecompFailureHandler, void *);
/* Forward a diagnostic captured on another thread to this thread's observer. */
void recomp_dispatch_failure(const RecompFailureInfo *);
/* Report a recoverable operation through the same diagnostic observer. */
void recomp_dispatch_warning(const RecompFailureInfo *);
void recomp_warn(const char *, uint32_t);
#ifdef __cplusplus
[[noreturn]] void recomp_fail(const char *, uint32_t);
#else
_Noreturn void recomp_fail(const char *, uint32_t);
#endif

/* Known targets still require loaded-section validation and pager preparation. */
static inline void recomp_prepare_direct_call(Runtime *rt, uint32_t address, uint32_t section) {
    recomp_record_call(rt, address);
    if (section >= rt->section_count || !rt->section_loaded[section])
        recomp_fail("unregistered or unloaded function", address);
    if (rt->prepare_call)
        rt->prepare_call(rt, address);
}

/* Fixed generated calls bind a unique entry in the compiled registry. Shared
 * dispatch avoids searching it and retains mapped/Debug lookup behavior. */
void recomp_call_generated(Runtime *, MipsContext *, const RecompFunctionEntry *);

/* Floating-point helpers. Each operation restores the host environment
 * before returning, including when guest rounding differs between threads. */
enum MipsFpFormat { MIPS_FP_S, MIPS_FP_D, MIPS_FP_W, MIPS_FP_L };

enum MipsFpOperation {
    MIPS_FP_ADD,
    MIPS_FP_SUB,
    MIPS_FP_MUL,
    MIPS_FP_DIV,
    MIPS_FP_SQRT,
    MIPS_FP_ABS,
    MIPS_FP_NEG,
    MIPS_FP_MOV
};

void mips_fp_binary(MipsContext *, unsigned, unsigned, unsigned, enum MipsFpFormat, enum MipsFpOperation);
void mips_fp_unary(MipsContext *, unsigned, unsigned, enum MipsFpFormat, enum MipsFpOperation);
void mips_fp_convert(MipsContext *, unsigned, unsigned, enum MipsFpFormat, enum MipsFpFormat, int);
void mips_fp_compare(MipsContext *, unsigned, unsigned, enum MipsFpFormat, unsigned);
void mips_fp_set_control(MipsContext *, uint32_t);

/* Shared fallback for cartridge, dynamic mappings and precise access diagnostics. */
uint64_t recomp_load_slow(Runtime *, uint32_t, unsigned);
void recomp_store_slow(Runtime *, uint32_t, uint64_t, unsigned);
uint32_t recomp_ram_address_write_slow(Runtime *, uint32_t, size_t);

static inline bool recomp_direct_address(uint32_t address) {
    return (address & UINT32_C(0xc0000000)) == UINT32_C(0x80000000);
}

enum { RECOMP_RAM_PAGE_SHIFT = 12, RECOMP_RAM_PAGE_SIZE = 1u << RECOMP_RAM_PAGE_SHIFT };

static inline uint8_t *recomp_ram_page(const Runtime *rt, uint32_t address) {
    return rt->ram_pages ? rt->ram_pages[address >> RECOMP_RAM_PAGE_SHIFT] : NULL;
}

/* The offset and base refer to the same word-swapped backing. */
static inline uint8_t recomp_ram_load8(const uint8_t *ram, uint32_t p) {
    return ram[p ^ 3];
}

static inline void recomp_ram_store8(uint8_t *ram, uint32_t p, uint8_t value) {
    ram[p ^ 3] = value;
}

static inline uint16_t recomp_ram_load16(const uint8_t *ram, uint32_t p) {
#if RECOMP_LITTLE_ENDIAN_HOST
    uint16_t value;
    memcpy(&value, ram + (p ^ 2), 2);
    return value;
#else
    return ((uint16_t)recomp_ram_load8(ram, p) << 8) | recomp_ram_load8(ram, p + 1);
#endif
}

static inline uint32_t recomp_ram_load32(const uint8_t *ram, uint32_t p) {
#if RECOMP_LITTLE_ENDIAN_HOST
    uint32_t value;
    memcpy(&value, ram + p, 4);
    return value;
#else
    return ((uint32_t)recomp_ram_load16(ram, p) << 16) | recomp_ram_load16(ram, p + 2);
#endif
}

static inline uint64_t recomp_ram_load64(const uint8_t *ram, uint32_t p) {
#if RECOMP_LITTLE_ENDIAN_HOST
    uint64_t value;
    memcpy(&value, ram + p, 8);
    return (value << 32) | (value >> 32);
#else
    return ((uint64_t)recomp_ram_load32(ram, p) << 32) | recomp_ram_load32(ram, p + 4);
#endif
}

static inline void recomp_ram_store16(uint8_t *ram, uint32_t p, uint16_t value) {
#if RECOMP_LITTLE_ENDIAN_HOST
    memcpy(ram + (p ^ 2), &value, 2);
#else
    recomp_ram_store8(ram, p, (uint8_t)(value >> 8));
    recomp_ram_store8(ram, p + 1, (uint8_t)value);
#endif
}

static inline void recomp_ram_store32(uint8_t *ram, uint32_t p, uint32_t value) {
#if RECOMP_LITTLE_ENDIAN_HOST
    memcpy(ram + p, &value, 4);
#else
    recomp_ram_store16(ram, p, (uint16_t)(value >> 16));
    recomp_ram_store16(ram, p + 2, (uint16_t)value);
#endif
}

static inline void recomp_ram_store64(uint8_t *ram, uint32_t p, uint64_t value) {
#if RECOMP_LITTLE_ENDIAN_HOST
    uint64_t swapped = (value << 32) | (value >> 32);
    memcpy(ram + p, &swapped, 8);
#else
    recomp_ram_store32(ram, p, (uint32_t)(value >> 32));
    recomp_ram_store32(ram, p + 4, (uint32_t)value);
#endif
}

/* Aligned scalars fit in one page. Constant widths fold to one host access. */
static inline uint64_t recomp_load(Runtime *rt, uint32_t address, unsigned bytes) {
    const uint8_t *page = recomp_ram_page(rt, address);
    if (page && !(address & (bytes - 1))) {
        uint32_t p = address & (RECOMP_RAM_PAGE_SIZE - 1);
        switch (bytes) {
            case 1:
                return recomp_ram_load8(page, p);
            case 2:
                return recomp_ram_load16(page, p);
            case 4:
                return recomp_ram_load32(page, p);
            case 8:
                return recomp_ram_load64(page, p);
        }
    }
    return recomp_load_slow(rt, address, bytes);
}

static inline void recomp_store(Runtime *rt, uint32_t address, uint64_t value, unsigned bytes) {
    uint8_t *page = recomp_ram_page(rt, address);
    if (page && !(address & (bytes - 1))) {
        uint32_t p = address & (RECOMP_RAM_PAGE_SIZE - 1);
        switch (bytes) {
            case 1:
                recomp_ram_store8(page, p, (uint8_t)value);
                return;
            case 2:
                recomp_ram_store16(page, p, (uint16_t)value);
                return;
            case 4:
                recomp_ram_store32(page, p, (uint32_t)value);
                return;
            case 8:
                recomp_ram_store64(page, p, value);
                return;
        }
    }
    recomp_store_slow(rt, address, value, bytes);
}

static inline uint8_t recomp_load8(Runtime *rt, uint32_t address) {
    return (uint8_t)recomp_load(rt, address, 1);
}

static inline uint16_t recomp_load16(Runtime *rt, uint32_t address) {
    return (uint16_t)recomp_load(rt, address, 2);
}

static inline uint32_t recomp_load32(Runtime *rt, uint32_t address) {
    return (uint32_t)recomp_load(rt, address, 4);
}

static inline uint64_t recomp_load64(Runtime *rt, uint32_t address) {
    return recomp_load(rt, address, 8);
}

static inline void recomp_store8(Runtime *rt, uint32_t address, uint8_t value) {
    recomp_store(rt, address, value, 1);
}

static inline void recomp_store16(Runtime *rt, uint32_t address, uint16_t value) {
    recomp_store(rt, address, value, 2);
}

static inline void recomp_store32(Runtime *rt, uint32_t address, uint32_t value) {
    recomp_store(rt, address, value, 4);
}

static inline void recomp_store64(Runtime *rt, uint32_t address, uint64_t value) {
    recomp_store(rt, address, value, 8);
}

/* Consecutive accesses sharing a base. A NULL page resolves each guest address at the time of access. */
typedef struct RecompRamSpan {
    uint32_t address;
    uint8_t *page;
} RecompRamSpan;

static inline RecompRamSpan recomp_ram_span(const Runtime *rt, uint32_t address, unsigned bytes, unsigned alignment,
                                            unsigned residue) {
    RecompRamSpan span = {address, NULL};
#if RECOMP_LITTLE_ENDIAN_HOST && !defined(RECOMP_DEBUG)
    uint32_t offset = address & (RECOMP_RAM_PAGE_SIZE - 1);
    /* The emitter uses the lowest address in the span, which can precede the widest aligned operand. */
    if (bytes <= RECOMP_RAM_PAGE_SIZE - offset && (address & (alignment - 1)) == residue)
        span.page = recomp_ram_page(rt, address);
#else
    (void)rt;
    (void)bytes;
    (void)alignment;
    (void)residue;
#endif
    return span;
}

#define RECOMP_SPAN_ACCESSORS(bits, type)                                                                              \
    static inline type recomp_span_load##bits(Runtime *rt, RecompRamSpan span, uint32_t offset) {                      \
        if (span.page)                                                                                                 \
            return recomp_ram_load##bits(span.page, (span.address & (RECOMP_RAM_PAGE_SIZE - 1)) + offset);             \
        return recomp_load##bits(rt, span.address + offset);                                                           \
    }                                                                                                                  \
    static inline void recomp_span_store##bits(Runtime *rt, RecompRamSpan span, uint32_t offset, type value) {         \
        if (span.page)                                                                                                 \
            recomp_ram_store##bits(span.page, (span.address & (RECOMP_RAM_PAGE_SIZE - 1)) + offset, value);            \
        else                                                                                                           \
            recomp_store##bits(rt, span.address + offset, value);                                                      \
    }
RECOMP_SPAN_ACCESSORS(8, uint8_t)
RECOMP_SPAN_ACCESSORS(16, uint16_t)
RECOMP_SPAN_ACCESSORS(32, uint32_t)
RECOMP_SPAN_ACCESSORS(64, uint64_t)
#undef RECOMP_SPAN_ACCESSORS

void recomp_copy_ram(Runtime *, uint32_t dest, uint32_t src, uint32_t bytes, bool backward);
void recomp_fill_ram(Runtime *, uint32_t dest, uint8_t value, uint32_t bytes);
void recomp_copy_to_ram(Runtime *, uint32_t, const uint8_t *, size_t);
void recomp_copy_to_physical(Runtime *, uint32_t physical, const uint8_t *source, size_t bytes);
void recomp_copy_from_physical(Runtime *, uint8_t *dest, uint32_t physical, size_t bytes);
uint32_t recomp_ram_address(Runtime *, uint32_t, size_t);
/* Hardware/RSP bus addresses bypass CPU virtual page aliases. */
uint32_t recomp_physical_address(Runtime *, uint32_t, size_t);
uint64_t recomp_load_merge(Runtime *, uint32_t, uint64_t, unsigned, bool);
void recomp_store_merge(Runtime *, uint32_t, uint64_t, unsigned, bool);

static inline bool recomp_checkpoint_due(Runtime *rt, bool force_yield) {
    return !rt->interrupts_disabled && rt->checkpoint_due && rt->checkpoint_due(rt, force_yield);
}

static inline void recomp_checkpoint(Runtime *rt) {
    if (recomp_checkpoint_due(rt, false))
        rt->checkpoint(rt);
}

static inline void recomp_yield_checkpoint(Runtime *rt) {
    if (recomp_checkpoint_due(rt, true))
        rt->checkpoint(rt);
}

/* A negative section identifies an empty branch. A yield-only loop can
 * park while its SDK callee remains loaded. */
static inline void recomp_idle_checkpoint(Runtime *rt, int32_t yield_section) {
    if (rt->idle_checkpoint)
        rt->idle_checkpoint(rt, yield_section);
    else
        rt->checkpoint(rt);
}

static inline bool mips_signed_less(uint64_t x, uint64_t y) {
    return (x ^ UINT64_C(0x8000000000000000)) < (y ^ UINT64_C(0x8000000000000000));
}

static inline uint64_t mips_sra32(uint64_t x, unsigned count) {
    uint32_t value = (uint32_t)x;
    count &= 31;
#if USE_INTRISICS && (defined(__SSE2__) || defined(_M_X64))
    return mips_s32(_mm_cvtsi128_si32(_mm_sra_epi32(_mm_cvtsi32_si128((int32_t)value), _mm_cvtsi32_si128((int)count))));
#else
    /* Shift the magnitude below the sign bit, then subtract its weight.
     * MSVC /O2 can miscompile conditional sign-fill after a truncating SLL,
     * retaining the sign of the pre-SLL value (e.g. 0xffce03e8 -> -64536
     * instead of 1000 for SLL 16; SRA 16). Unsigned subtraction also handles
     * count zero without a shift by the word width. */
    uint32_t sign = value & UINT32_C(0x80000000);
    return mips_s32(((value ^ sign) >> count) - (sign >> count));
#endif
}

static inline uint64_t mips_sra64(uint64_t value, unsigned count) {
    count &= 63;
    if (count)
        value = (value >> count) | ((value & UINT64_C(0x8000000000000000)) ? UINT64_MAX << (64 - count) : 0);
    return value;
}

static inline uint64_t mips_add32(uint64_t x, uint64_t y) {
#if USE_INTRISICS && (defined(__GNUC__) || defined(__clang__))
    int32_t result;
    if (__builtin_add_overflow((int32_t)x, (int32_t)y, &result))
        recomp_fail("signed ADD overflow", 0);
#elif USE_INTRISICS && defined(_MSC_VER) && _MSC_VER >= 1937 && defined(_M_X64)
    int32_t result;
    if (_add_overflow_i32(0, (int32_t)x, (int32_t)y, &result))
        recomp_fail("signed ADD overflow", 0);
#else
    uint32_t a = (uint32_t)x, b = (uint32_t)y, result = a + b;
    if (((a ^ result) & (b ^ result)) & UINT32_C(0x80000000))
        recomp_fail("signed ADD overflow", 0);
#endif
    return mips_s32(result);
}

static inline uint64_t mips_add64(uint64_t x, uint64_t y) {
#if USE_INTRISICS && (defined(__GNUC__) || defined(__clang__))
    int64_t result;
    if (__builtin_add_overflow((int64_t)x, (int64_t)y, &result))
        recomp_fail("signed DADD overflow", 0);
#elif USE_INTRISICS && defined(_MSC_VER) && _MSC_VER >= 1937 && defined(_M_X64)
    __int64 result;
    if (_add_overflow_i64(0, (__int64)x, (__int64)y, &result))
        recomp_fail("signed DADD overflow", 0);
#else
    uint64_t result = x + y;
    if ((~(x ^ y) & (x ^ result)) & UINT64_C(0x8000000000000000))
        recomp_fail("signed DADD overflow", 0);
#endif
    return (uint64_t)result;
}

static inline uint64_t mips_sub32(uint64_t x, uint64_t y) {
#if USE_INTRISICS && (defined(__GNUC__) || defined(__clang__))
    int32_t result;
    if (__builtin_sub_overflow((int32_t)x, (int32_t)y, &result))
        recomp_fail("signed SUB overflow", 0);
#elif USE_INTRISICS && defined(_MSC_VER) && _MSC_VER >= 1937 && defined(_M_X64)
    int32_t result;
    if (_sub_overflow_i32(0, (int32_t)x, (int32_t)y, &result))
        recomp_fail("signed SUB overflow", 0);
#else
    uint32_t a = (uint32_t)x, b = (uint32_t)y, result = a - b;
    if (((a ^ b) & (a ^ result)) & UINT32_C(0x80000000))
        recomp_fail("signed SUB overflow", 0);
#endif
    return mips_s32(result);
}

static inline int64_t mips_i32(uint64_t x) {
    return (int64_t)(uint32_t)x - ((x & UINT64_C(0x80000000)) ? INT64_C(4294967296) : 0);
}

static inline void mips_mult(MipsContext *ctx, uint64_t x, uint64_t y, bool is_signed) {
#if USE_INTRISICS && defined(_MSC_VER) && defined(_M_X64)
    uint64_t result = is_signed ? (uint64_t)__emul((int32_t)x, (int32_t)y) : __emulu((uint32_t)x, (uint32_t)y);
#else
    uint64_t result = is_signed ? (uint64_t)(mips_i32(x) * mips_i32(y)) : (uint64_t)(uint32_t)x * (uint32_t)y;
#endif
    ctx->lo = mips_s32((uint32_t)result);
    ctx->hi = mips_s32((uint32_t)(result >> 32));
}

static inline void mips_div(MipsContext *ctx, uint64_t x, uint64_t y, bool is_signed) {
    int64_t a = mips_i32(x), b = mips_i32(y);
    if (!(uint32_t)y) {
        ctx->lo = mips_s32(is_signed && a < 0 ? 1 : UINT32_MAX);
        ctx->hi = mips_s32((uint32_t)x);
    } else if (is_signed) {
        /* int64 intermediates also make INT32_MIN / -1 well-defined. */
        ctx->lo = mips_s32((uint32_t)(a / b));
        ctx->hi = mips_s32((uint32_t)(a % b));
    } else {
        ctx->lo = mips_s32((uint32_t)x / (uint32_t)y);
        ctx->hi = mips_s32((uint32_t)x % (uint32_t)y);
    }
}

static inline void mips_dmult(MipsContext *ctx, uint64_t x, uint64_t y, bool is_signed) {
#if USE_INTRISICS && defined(__SIZEOF_INT128__)
    unsigned __int128 product =
        is_signed ? (unsigned __int128)((__int128)(int64_t)x * (__int128)(int64_t)y) : (unsigned __int128)x * y;
    ctx->lo = (uint64_t)product;
    ctx->hi = (uint64_t)(product >> 64);
#elif USE_INTRISICS && defined(_MSC_VER) && defined(_M_X64)
    if (is_signed) {
        __int64 high;
        ctx->lo = (uint64_t)_mul128((__int64)x, (__int64)y, &high);
        ctx->hi = (uint64_t)high;
    } else {
        unsigned __int64 high;
        ctx->lo = _umul128(x, y, &high);
        ctx->hi = high;
    }
#else
    /* Four 32-bit products preserve all 128 bits without compiler extensions. */
    uint64_t x0 = (uint32_t)x, x1 = x >> 32, y0 = (uint32_t)y, y1 = y >> 32;
    uint64_t low = x0 * y0, middle = x1 * y0 + (low >> 32), carry = middle >> 32;
    middle = (uint32_t)middle + x0 * y1;
    ctx->lo = (middle << 32) | (uint32_t)low;
    ctx->hi = x1 * y1 + carry + (middle >> 32);
    if (is_signed) {
        if (x >> 63)
            ctx->hi -= y;
        if (y >> 63)
            ctx->hi -= x;
    }
#endif
}

static inline void mips_ddiv(MipsContext *ctx, uint64_t x, uint64_t y, bool is_signed) {
    bool negative_x = is_signed && (x >> 63), negative_y = is_signed && (y >> 63);
    if (!y) {
        ctx->lo = negative_x ? 1 : UINT64_MAX;
        ctx->hi = x;
        return;
    }
    uint64_t a = negative_x ? UINT64_C(0) - x : x, b = negative_y ? UINT64_C(0) - y : y;
    uint64_t q = a / b, rem = a % b;
    ctx->lo = negative_x != negative_y ? UINT64_C(0) - q : q;
    ctx->hi = negative_x ? UINT64_C(0) - rem : rem;
}

/* FR=0 pairs adjacent words; FR=1 has an independent 64-bit register at every index. */
static inline uint64_t mips_fpr_pair(const MipsContext *ctx, unsigned index) {
    if (index >= 32)
        recomp_fail("invalid FPU register", ctx->pc);
    if (ctx->fpu_fr1)
        return ((uint64_t)ctx->fpr_high[index] << 32) | ctx->fpr[index];
    if (index >= 31 || (index & 1))
        recomp_fail("FR=0 double register must be even", ctx->pc);
    return ((uint64_t)ctx->fpr[index + 1] << 32) | ctx->fpr[index];
}

static inline void mips_set_fpr_pair(MipsContext *ctx, unsigned index, uint64_t value) {
    if (index >= 32)
        recomp_fail("invalid FPU register", ctx->pc);
    if (ctx->fpu_fr1)
        ctx->fpr_high[index] = (uint32_t)(value >> 32);
    else {
        if (index >= 31 || (index & 1))
            recomp_fail("FR=0 double register must be even", ctx->pc);
        ctx->fpr[index + 1] = (uint32_t)(value >> 32);
    }
    ctx->fpr[index] = (uint32_t)value;
}

#ifdef __cplusplus
}
#endif
#endif
