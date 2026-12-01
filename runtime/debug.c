#define _POSIX_C_SOURCE 200809L
#include "runtime_debug.h"
#include "os/platform_internal.h"
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static pthread_once_t settings_once = PTHREAD_ONCE_INIT;
bool recomp_debug_trace_calls;
static bool full;
static uint32_t watched_queue;
static struct timespec origin;

static void settings(void) {
    const char *value = getenv("RECOMP_DEBUG_FULL");
    full = value && !strcmp(value, "1");
    value = getenv("RECOMP_DEBUG_QUEUE");
    if (value)
        watched_queue = (uint32_t)strtoul(value, NULL, 0);
    (void)clock_gettime(CLOCK_MONOTONIC, &origin);
}

bool recomp_debug_watch_queue(uint32_t object) {
    int saved_errno = errno;
    pthread_once(&settings_once, settings);
    errno = saved_errno;
    return watched_queue && ((watched_queue ^ object) & 0x1fffffff) == 0;
}

bool recomp_debug_sample(uint64_t count) {
    int saved_errno = errno;
    pthread_once(&settings_once, settings);
    errno = saved_errno;
    return full || count <= 8 || !(count & (count - 1));
}

void recomp_debug_log(const char *category, const char *format, ...) {
    int saved_errno = errno;
    pthread_once(&settings_once, settings);
    struct timespec now = origin;
    (void)clock_gettime(CLOCK_MONOTONIC, &now);
    double seconds = (double)(now.tv_sec - origin.tv_sec) + (now.tv_nsec - origin.tv_nsec) * 1e-9;
    flockfile(stderr);
    fprintf(stderr, "[debug +%.3fs][%s] ", seconds, category);
    va_list args;
    va_start(args, format);
    vfprintf(stderr, format, args);
    va_end(args);
    fputc('\n', stderr);
    funlockfile(stderr);
    errno = saved_errno;
}

typedef struct OsCallCount {
    const char *name;
    uint64_t count;
} OsCallCount;

typedef struct RecompStatsReport {
    uint64_t interval_ns, start_ns;
    uint32_t every_presentations;
    const MipsContext *bound_context;
    const char *bound_name;
    size_t handlers;
    OsCallCount calls[];
} RecompStatsReport;

void recomp_debug_start_stats(Runtime *rt, uint32_t presentations, uint32_t seconds) {
    free(rt->stats.report);
    rt->stats.report = NULL;
    if (!presentations && !seconds)
        return;
    RecompStatsReport *report = calloc(1, sizeof(*report));
    if (!report)
        recomp_fail("cannot allocate debug statistics", 0);
    report->every_presentations = presentations;
    report->interval_ns = seconds * UINT64_C(1000000000);
    report->start_ns = recomp_monotonic_ns();
    rt->stats.report = report;
}

void recomp_debug_name_os(Runtime *rt, const MipsContext *ctx, const char *name) {
    RecompStatsReport *report = rt->stats.report;
    if (report) {
        report->bound_context = ctx;
        report->bound_name = name;
    }
}

void recomp_debug_count_os(Runtime *rt, const MipsContext *ctx, const char *name, size_t *slot) {
    rt->stats.os_calls++;
    RecompStatsReport *report = rt->stats.report;
    if (!report)
        return;
    /* Consume the checked name at entry, before the handler can block or call
     * another OS routine. Direct host calls retain the native handler name. */
    if (report->bound_context == ctx && report->bound_name) {
        name = report->bound_name;
        report->bound_context = NULL;
        report->bound_name = NULL;
    }
    /* Cache the index at the handler. Check the name because another runtime
     * on this thread can encounter its handlers in a different order. */
    if (*slot >= report->handlers || report->calls[*slot].name != name) {
        size_t i = 0;
        while (i < report->handlers && strcmp(report->calls[i].name, name))
            ++i;
        if (i == report->handlers) {
            /* Both generated names and native __func__ strings have static storage. */
            report = realloc(report, sizeof(*report) + (i + 1) * sizeof(*report->calls));
            if (!report)
                recomp_fail("cannot allocate OS call counters", 0);
            rt->stats.report = report;
            report->calls[i] = (OsCallCount){.name = name};
            report->handlers++;
        }
        *slot = i;
    }
    report->calls[*slot].count++;
}

/* Snapshot hardware on the owner thread. In particular, recomp_ai_state()
 * polls devices and could deliver an interrupt just by printing statistics. */
static void print_stats(Runtime *rt) {
    RecompDebugStats *s = &rt->stats;
    RecompStatsReport *report = s->report;
    RecompAiState ai = rt->platform ? rt->platform->ai : (RecompAiState){0};
    RecompTaskStats tasks = rt->tasks ? recomp_task_stats(rt) : (RecompTaskStats){0};
    RecompIOStats io = rt->io ? recomp_io_stats(rt) : (RecompIOStats){0};
    int saved_errno = errno;
    flockfile(stderr);
    recomp_debug_log("stats",
                     "present=%" PRIu64 " vi=%" PRIu64 " ai=%" PRIu64 " ai_done=%" PRIu64 " ai_full=%" PRIu64
                     " ai_events=%" PRIu64 " ai_bytes=%" PRIu64 " dl=%" PRIu64 " audio_tasks=%" PRIu64 " tasks=%" PRIu64
                     " sp=%" PRIu64 " dp=%" PRIu64 " yielded=%" PRIu64 " rejected_completions=%" PRIu64
                     " raw_dp=%" PRIu64 " rdp_words32=%" PRIu64 " rsp_instructions=%" PRIu64 " mips=%" PRIu64
                     " calls=%" PRIu64 " os_calls=%" PRIu64 " dispatches=%" PRIu64 " checkpoints=%" PRIu64
                     " sends=%" PRIu64 " receives=%" PRIu64 " timers=%" PRIu64 " pi_dma=%" PRIu64 " pi_bytes=%" PRIu64
                     " si_events=%" PRIu64 " pad_reads=%" PRIu64 " pad_queries=%" PRIu64 " eeprom_reads=%" PRIu64
                     " eeprom_writes=%" PRIu64 " pak_reads=%" PRIu64 " pak_writes=%" PRIu64 " save_failures=%" PRIu64,
                     s->presentations, rt->platform ? rt->platform->vi.retraces : UINT64_C(0), ai.submissions,
                     ai.completed, ai.rejected, ai.events, s->ai_bytes, s->display_lists, s->audio_tasks,
                     tasks.submissions, tasks.sp_events, tasks.dp_events, tasks.yielded, tasks.rejected_completions,
                     s->raw_dp_buffers, s->rdp_words, s->rsp_instructions, s->mips, s->calls, s->os_calls,
                     s->dispatches, s->checkpoints, s->sends, s->receives, s->timers, s->pi_transfers, s->pi_bytes,
                     io.si_events, io.reads_completed, io.queries_completed, io.eeprom_reads, io.eeprom_writes,
                     io.pak_reads, io.pak_writes, io.persistence_failures);
    for (size_t i = 0; i < report->handlers; i++) {
        OsCallCount *call = &report->calls[i];
        if (call->count) {
            fprintf(stderr, "%s %" PRIu64 "\n", call->name, call->count);
            call->count = 0;
        }
    }
    funlockfile(stderr);
    errno = saved_errno;
}

void recomp_debug_poll_stats(Runtime *rt) {
    RecompStatsReport *report = rt->stats.report;
    if (!report || !report->interval_ns)
        return;
    uint64_t now = recomp_monotonic_ns();
    uint64_t elapsed = now - report->start_ns;
    if (elapsed >= report->interval_ns) {
        /* Coalesce missed deadlines after a host stall. */
        report->start_ns = now - elapsed % report->interval_ns;
        print_stats(rt);
    }
}

void recomp_debug_present(Runtime *rt) {
    rt->stats.presentations++;
    RecompStatsReport *report = rt->stats.report;
    if (report && report->every_presentations && rt->stats.presentations % report->every_presentations == 0)
        print_stats(rt);
    else
        recomp_debug_poll_stats(rt);
}

void recomp_debug_trace_call(uint32_t address) {
    recomp_debug_log("call", "0x%08x", address);
}

void recomp_debug_os(Runtime *rt, const MipsContext *ctx, const char *name, uint64_t count) {
    int32_t id = 0;
    uint32_t object = 0;
    bool guest = recomp_debug_current_thread(rt, &id, &object);
    recomp_debug_log("os",
                     "%s count=%" PRIu64 " caller=%s id=%" PRId32 " thread=0x%08" PRIx32 " pc=0x%08" PRIx32
                     " ra=0x%08" PRIx32 " a0..a3=[0x%08" PRIx32 ",0x%08" PRIx32 ",0x%08" PRIx32 ",0x%08" PRIx32 "]",
                     name, count, guest ? "guest" : "host", id, object, ctx->pc, (uint32_t)mips_reg_ra(ctx),
                     (uint32_t)mips_reg_a0(ctx), (uint32_t)mips_reg_a1(ctx), (uint32_t)mips_reg_a2(ctx),
                     (uint32_t)mips_reg_a3(ctx));
}

/* Game diagnostics run on the serialized guest execution thread. Keep live
 * module Runtime layout stable. Flush each distinct edge before dispatch can
 * block or fail, so an interrupted gameplay run still yields a usable trace. */
typedef struct TraceEdge {
    struct TraceEdge *next;
    uint32_t section, pc, target_section, target;
    enum RecompEdgeKind kind;
} TraceEdge;

Runtime *recomp_edge_owner;
static FILE *edge_file;
static TraceEdge **edge_buckets;

enum { EDGE_BUCKETS = 4096 };

static const RecompCodeRegion *edge_sections;

void recomp_debug_open_edges(Runtime *rt, const char *path, const uint8_t sha1[20], const char *layout,
                             const RecompCodeRegion *sections, size_t count) {
    if (recomp_edge_owner || count != rt->section_count)
        recomp_fail("invalid transfer trace session", 0);
    edge_file = fopen(path, "wx");
    if (!edge_file)
        recomp_fail("cannot create new transfer trace file", 0);
    edge_buckets = calloc(EDGE_BUCKETS, sizeof(*edge_buckets));
    if (!edge_buckets)
        recomp_fail("cannot allocate transfer trace index", 0);
    edge_sections = sections;
    fputs("# v64recomp-edges-v1 ", edge_file);
    for (unsigned i = 0; i < 20; ++i)
        fprintf(edge_file, "%02x", sha1[i]);
    fprintf(edge_file, " %s\nsection,pc,kind,target_section,target\n", layout);
    if (fflush(edge_file) || ferror(edge_file))
        recomp_fail("cannot write transfer trace header", 0);
    recomp_edge_owner = rt;
}

void recomp_debug_edge(Runtime *rt, uint32_t section, uint32_t pc, uint32_t destination, enum RecompEdgeKind kind) {
    if (rt != recomp_edge_owner)
        return;
    uint32_t target = destination;
    uint32_t target_section = UINT32_MAX;
    for (size_t i = 0; i < rt->section_count; ++i) {
        if (!rt->section_loaded[i])
            continue;
        /* The canonical lookup hook can activate a new overlay. Observing a
         * transfer must never run it. Inspect only already loaded mappings. */
        uint32_t base = recomp_relocated_address(rt, (uint32_t)i, edge_sections[i].vram);
        uint32_t offset = destination - base;
        if (offset >= edge_sections[i].size)
            offset = destination - edge_sections[i].vram;
        if (offset < edge_sections[i].size) {
            if (target_section != UINT32_MAX) {
                target_section = UINT32_MAX;
                target = destination;
                break;
            }
            target_section = (uint32_t)i;
            target = edge_sections[i].vram + offset;
        }
    }
    size_t slot = ((pc >> 2) * 31u + (target >> 2) * 17u + section * 11u + target_section + kind) % EDGE_BUCKETS;
    for (TraceEdge *e = edge_buckets[slot]; e; e = e->next)
        if (e->section == section && e->pc == pc && e->target_section == target_section && e->target == target &&
            e->kind == kind)
            return;
    TraceEdge *entry = malloc(sizeof(*entry));
    if (!entry)
        recomp_fail("cannot allocate transfer trace edge", pc);
    *entry = (TraceEdge){edge_buckets[slot], section, pc, target_section, target, kind};
    edge_buckets[slot] = entry;
    static const char *const names[] = {"call", "jump", "tail", "return", "relocated-call"};
    fprintf(edge_file, "%u,0x%08x,%s,", section, pc, names[kind]);
    if (target_section != UINT32_MAX)
        fprintf(edge_file, "%u", target_section);
    if (fprintf(edge_file, ",0x%08x\n", target) < 0 || fflush(edge_file) || ferror(edge_file))
        recomp_fail("cannot write transfer trace edge", pc);
}

void recomp_debug_close_edges(Runtime *rt) {
    if (rt != recomp_edge_owner)
        return;
    recomp_edge_owner = NULL;
    for (size_t i = 0; i < EDGE_BUCKETS; ++i) {
        TraceEdge *e = edge_buckets[i];
        while (e) {
            TraceEdge *next = e->next;
            free(e);
            e = next;
        }
    }
    free(edge_buckets);
    if (fclose(edge_file))
        recomp_fail("cannot close transfer trace", 0);
}
