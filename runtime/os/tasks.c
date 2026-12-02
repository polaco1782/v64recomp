#include "runtime.h"
#include "runtime_debug.h"
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

typedef struct TaskRecord {
    struct TaskRecord *next;
    RecompTask task;
    bool yield_requested, sp_done, dp_done, yielded, sp_posted, dp_posted, sp_emitted, dp_emitted;
    bool no_dp_sync;
} TaskRecord;

enum { COMPLETIONS = 256 };

typedef struct TaskService {
    struct TaskService *next;
    void (*service)(Runtime *, void *, bool);
    void *userdata;
} TaskService;

struct RecompTasks {
    RecompTaskBackend backend;
    TaskRecord *records, **append, *active;
    RecompTask loaded;
    RecompTask observed;
    bool has_observed;
    bool has_loaded, has_yielded_task;
    uint32_t yielded_key;
    uint32_t sp_status;
    uint64_t next_token;
    RecompTaskStats stats;
    atomic_flag lock;

    struct {
        uint64_t token;
        RecompTaskCompletion kind;
    } pending[COMPLETIONS];

    unsigned first, count;
    TaskService *services;
};

enum {
    SP_HALT = 1,
    SP_BROKE = 2,
    SP_SINGLE_STEP = 0x20,
    SP_INTR_BREAK = 0x40,
    SP_YIELD = 0x80,
    SP_YIELDED = 0x100,
    SP_TASK_DONE = 0x200
};

static RecompTasks *tasks(Runtime *rt) {
    if (!rt->tasks)
        recomp_fail("task backend not initialized", 0);
    return rt->tasks;
}

static TaskRecord *record(RecompTasks *t, uint64_t token) {
    for (TaskRecord *r = t->records; r; r = r->next)
        if (r->task.token == token)
            return r;
    return NULL;
}

static void lock(RecompTasks *t) {
    while (atomic_flag_test_and_set_explicit(&t->lock, memory_order_acquire)) {
    }
}

bool recomp_task_service_add(Runtime *rt, void (*service)(Runtime *, void *, bool), void *userdata) {
    if (!rt->tasks || !service)
        return false;
    TaskService *s = malloc(sizeof(*s));
    if (!s)
        return false;
    *s = (TaskService){.next = rt->tasks->services, .service = service, .userdata = userdata};
    rt->tasks->services = s;
    return true;
}

void recomp_task_service_remove(Runtime *rt, void *userdata) {
    if (!rt->tasks)
        return;
    TaskService **link = &rt->tasks->services;
    while (*link) {
        TaskService *s = *link;
        if (s->userdata == userdata) {
            *link = s->next;
            free(s);
            return;
        }
        link = &s->next;
    }
}

void recomp_task_services_flush(Runtime *rt) {
    if (!rt->tasks)
        return;
    for (TaskService *s = rt->tasks->services; s; s = s->next)
        s->service(rt, s->userdata, true);
}

bool recomp_task_post_completion(Runtime *rt, uint64_t token, RecompTaskCompletion kind) {
    RecompTasks *t = rt->tasks;
    if (!t || !token || (kind != RECOMP_SP_DONE && kind != RECOMP_SP_YIELDED && kind != RECOMP_DP_DONE))
        return false;
    lock(t);
    bool ok = t->count < COMPLETIONS;
    if (ok) {
        unsigned slot = (t->first + t->count) % COMPLETIONS;
        t->pending[slot].token = token;
        t->pending[slot].kind = kind;
        t->count++;
    }
    atomic_flag_clear_explicit(&t->lock, memory_order_release);
    return ok;
}

static bool valid(TaskRecord *r, RecompTaskCompletion kind) {
    if (!r)
        return false;
    if (kind == RECOMP_DP_DONE)
        return r->task.words[0] == 1 && !r->dp_done && !r->yielded && !r->no_dp_sync;
    return !r->sp_done && (kind == RECOMP_SP_DONE || (kind == RECOMP_SP_YIELDED && r->yield_requested &&
                                                      r->task.words[0] == 1 && !r->dp_done && !r->dp_posted));
}

bool recomp_task_complete(Runtime *rt, uint64_t token, RecompTaskCompletion kind) {
    RecompTasks *t = tasks(rt);
    TaskRecord *r = record(t, token);
    if (!valid(r, kind) || (kind == RECOMP_DP_DONE ? r->dp_posted : r->sp_posted))
        return false;
    if (!recomp_task_post_completion(rt, token, kind))
        return false;
    if (kind == RECOMP_DP_DONE)
        r->dp_posted = true;
    else
        r->sp_posted = true;
    return true;
}

bool recomp_task_finish_without_dp(Runtime *rt, uint64_t token) {
    TaskRecord *r = record(tasks(rt), token);
    if (!r || r->task.words[0] != 1 || !r->sp_posted || r->dp_posted || r->yielded || r->no_dp_sync)
        return false;
    r->no_dp_sync = true;
    return true;
}

static void poll_tasks(Runtime *rt) {
    RecompTasks *t = tasks(rt);
    for (TaskService *s = t->services; s; s = s->next)
        s->service(rt, s->userdata, false);
    for (unsigned i = 0; i < COMPLETIONS; i++) {
        lock(t);
        bool present = t->count != 0;
        uint64_t token = 0;
        RecompTaskCompletion kind = RECOMP_SP_DONE;
        if (present) {
            token = t->pending[t->first].token;
            kind = t->pending[t->first].kind;
            t->first = (t->first + 1) % COMPLETIONS;
            t->count--;
        }
        atomic_flag_clear_explicit(&t->lock, memory_order_release);
        if (!present)
            break;
        TaskRecord *r = record(t, token);
        if (!valid(r, kind)) {
            t->stats.rejected_completions++;
            continue;
        }
        if (kind == RECOMP_DP_DONE)
            r->dp_done = true;
        else {
            r->sp_done = true;
            r->yielded = kind == RECOMP_SP_YIELDED;
            if (t->active == r) {
                t->sp_status |= SP_HALT;
                if (r->yielded)
                    t->sp_status |= SP_YIELDED;
            }
            if (r->yielded) {
                t->yielded_key = recomp_ram_address(rt, r->task.guest_address, 64);
                t->has_yielded_task = true;
            }
            if (t->active == r)
                t->active = NULL;
        }
    }
    TaskRecord **link = &t->records;
    while (*link) {
        TaskRecord *r = *link;
        if (r->sp_done && !r->sp_emitted && recomp_event_post(rt, 4)) {
            r->sp_emitted = true;
            t->stats.sp_events++;
            if (r->yielded)
                t->stats.yielded++;
        }
        /* Gate early DP receipts until SP has been queued. SM64's dispatcher
         * consumes SP then DP separately; a full sync never creates an SP event. */
        if (r->sp_emitted && r->dp_done && !r->dp_emitted && recomp_event_post(rt, 9)) {
            r->dp_emitted = true;
            t->stats.dp_events++;
        }
        bool done = r->sp_emitted && (r->task.words[0] != 1 || r->yielded || r->no_dp_sync || r->dp_emitted);
        if (done) {
            *link = r->next;
            if (!r->next)
                t->append = link;
            free(r);
            t->stats.pending_records--;
        } else
            link = &r->next;
    }
}

bool recomp_tasks_init(Runtime *rt, const RecompTaskBackend *backend) {
    if (rt->tasks || !rt->scheduler || !backend || !backend->submit)
        return false;
    RecompTasks *t = calloc(1, sizeof(*t));
    if (!t)
        return false;
    t->backend = *backend;
    t->sp_status = SP_HALT;
    t->append = &t->records;
    t->lock = (atomic_flag)ATOMIC_FLAG_INIT;
    rt->tasks = t;
    rt->destroy_tasks = recomp_tasks_destroy;
    rt->poll_tasks = poll_tasks;
    return true;
}

void recomp_tasks_destroy(Runtime *rt) {
    RecompTasks *t = rt->tasks;
    if (!t)
        return;
    recomp_task_services_flush(rt);
    while (t->services) {
        TaskService *next = t->services->next;
        free(t->services);
        t->services = next;
    }
    for (TaskRecord *r = t->records; r;) {
        TaskRecord *next = r->next;
        free(r);
        r = next;
    }
    free(t);
    rt->tasks = NULL;
    rt->destroy_tasks = NULL;
    rt->poll_tasks = NULL;
}

RecompTaskStats recomp_task_stats(Runtime *rt) {
    return tasks(rt)->stats;
}

bool recomp_task_snapshot(Runtime *rt, RecompTask *out) {
    if (!rt->tasks || !out || !rt->tasks->has_observed)
        return false;
    *out = rt->tasks->observed;
    return true;
}

static uint32_t task_buffer(Runtime *rt, uint32_t address, uint32_t bytes, bool required, bool write, uint32_t object) {
    if ((!address && bytes) || (required && (!address || !bytes)))
        recomp_fail("invalid task buffer", object);
    return address ? recomp_dma_address(rt, address, bytes ? bytes : 1, write) : 0;
}

static void poll_sp_on_host(Runtime *rt, void *unused) {
    (void)unused;
    poll_tasks(rt);
}

uint32_t recomp_task_sp_status(Runtime *rt) {
    if (rt->tasks && rt->tasks->active)
        recomp_on_host(rt, poll_sp_on_host, NULL);
    return rt->tasks ? rt->tasks->sp_status : SP_HALT;
}

uint32_t *recomp_task_rsp_status(Runtime *rt, uint64_t token) {
    RecompTasks *t = tasks(rt);
    if (!t->active || t->active->task.token != token)
        recomp_fail("RSP execution outside its active task", 0);
    return &t->sp_status;
}

// Read the status left by the compiled microcode and the SDK task lifecycle.
void recomp_os_sp_get_status(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_v0(ctx) = mips_s32(recomp_task_sp_status(rt));
}

// The debugger reports a running SP only when both halt and broke are clear.
void recomp_os_rmon_rcp_running(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_v0(ctx) = mips_s32(!(recomp_task_sp_status(rt) & (SP_HALT | SP_BROKE)));
}

// Poll for SP completion and return -1 if an active task still prevents the pre-NMI reset.
void recomp_os_after_pre_nmi(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    /* Each compiled bootstrap starts at IMEM offset zero. The SDK can
     * reset to that entry as soon as SP halts, even with DP outstanding. */
    mips_reg_v0(ctx) = mips_s32((recomp_task_sp_status(rt) & SP_HALT) ? 0 : -1);
}

// Select the compiled RSP bootstrap once the current SP task has halted.
void recomp_os_sp_set_pc(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    if (!(recomp_task_sp_status(rt) & SP_HALT)) {
        mips_reg_v0(ctx) = mips_s32(-1);
        return;
    }
    /* The compiled task bootstrap starts at IMEM word zero. The SDK passes
     * either its SP address or zero. Only bits 11:2 select the instruction. */
    uint32_t pc = mips_reg_a0(ctx);
    if (pc & 0xffc)
        recomp_fail("SP entry outside compiled task bootstrap", pc);
    mips_reg_v0(ctx) = 0;
}

static void wait_sp_halt_on_host(Runtime *rt, void *opaque) {
    uint32_t object = *(uint32_t *)opaque;
    /* SDK __osSpSetPc retries until SP_STATUS_HALT. A queued SP completion
     * permits the next load even while the display processor is busy. */
    poll_tasks(rt);
    if (tasks(rt)->active) {
        recomp_task_services_flush(rt);
        poll_tasks(rt);
    }
    if (tasks(rt)->active)
        recomp_fail("SP task did not halt", object);
}

void recomp_task_halt_sp(Runtime *rt) {
    RecompTasks *t = tasks(rt);
    /* The CPU resumes at a compiled task boundary. Retire any queued SP
     * completion before applying HALT, preserving the microcode's signals. */
    if (t->active) {
        uint32_t object = t->active->task.guest_address;
        recomp_on_host(rt, wait_sp_halt_on_host, &object);
    }
    t->sp_status |= SP_HALT;
}

/* Both entry paths return the masked status in v0 and its address in a0. */
static void rmon_wait_idle(Runtime *rt, MipsContext *ctx) {
    mips_reg_a0(ctx) = mips_s32(UINT32_C(0xa4040010));
    for (;;) {
        uint32_t status = recomp_task_sp_status(rt) & (SP_HALT | SP_BROKE);
        mips_reg_v0(ctx) = mips_s32(status);
        if (status)
            return;
        recomp_checkpoint(rt);
    }
}

// Halt the SP after synchronous DMA, disable break interrupts, and wait for the idle status.
void recomp_os_rmon_idle_rcp(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_a1(ctx) = 0x82;
    recomp_task_halt_sp(rt);
    tasks(rt)->sp_status &= ~SP_INTR_BREAK;
    rmon_wait_idle(rt, ctx);
}

// The debugger's single-step path enters the wait loop after issuing its own SP command.
void recomp_os_rmon_wait_idle(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    rmon_wait_idle(rt, ctx);
}

static void prepare_sp_status(RecompTasks *t) {
    t->sp_status = (t->sp_status & ~(SP_YIELD | SP_YIELDED | SP_TASK_DONE)) | SP_INTR_BREAK;
}

// Validate the guest task descriptor and its buffers, then prepare the task for SP execution.
void recomp_os_sp_task_load(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    RecompTasks *t = tasks(rt);
    uint32_t object = (uint32_t)mips_reg_a0(ctx);
    if (!object || object % 8)
        recomp_fail("invalid SP task load", object);
    if (t->active)
        recomp_on_host(rt, wait_sp_halt_on_host, &object);
    if (t->active)
        recomp_fail("busy SP task load", object);
    recomp_ram_address(rt, object, 64);
    RecompTask task = {.guest_address = object};
    for (unsigned i = 0; i < 16; i++)
        task.words[i] = recomp_load32(rt, object + i * 4);
    t->observed = task;
    t->has_observed = true;
    memcpy(task.physical_words, task.words, sizeof(task.words));
    if (task.words[0] != 1 && task.words[0] != 2 &&
        (task.words[0] >= 32 || !(t->backend.additional_task_types & (UINT32_C(1) << task.words[0]))))
        recomp_fail("unsupported SP task type", object);
    uint32_t flags = RECOMP_TASK_YIELDED | RECOMP_TASK_DP_WAIT | RECOMP_TASK_USER_FLAGS;
    if (task.words[0] == 1)
        flags |= RECOMP_TASK_LOADABLE;
    if (task.words[1] & ~flags)
        recomp_fail("unsupported SP task flags", object);
    task.physical_words[2] = task_buffer(rt, task.words[2], task.words[3], true, false, object);
    /* Older SDKs leave ucode_size zero. The RSP bootstrap loads its fixed
     * IMEM program; the native backend recognizes and bounds that program. */
    if (!task.words[4])
        recomp_fail("invalid task microcode pointer", object);
    task.physical_words[4] = task_buffer(rt, task.words[4], task.words[5], false, false, object);
    task.physical_words[6] = task_buffer(rt, task.words[6], task.words[7], false, false, object);
    task.physical_words[8] = task_buffer(rt, task.words[8], task.words[9], false, true, object);
    /* F3DEX/S2DEX follow command terminators; data_size is not their DL
     * length (and is zero in RE2). Still require a complete first command. */
    bool custom_data =
        t->backend.validate_custom_data && t->backend.validate_custom_data(rt, t->backend.userdata, &task);
    uint32_t data_bytes = task.words[13] ? task.words[13] : (task.words[0] == 1 && !custom_data ? 8 : 0);
    task.physical_words[12] = task_buffer(rt, task.words[12], data_bytes, !custom_data, false, object);
    /* Audio microcode never yields. Some SDK task builders leave the standard
     * yield size set while providing no buffer. A supplied pointer must still
     * describe valid RAM, and graphics always requires a consistent span. */
    if (task.words[0] != 2 || task.words[14])
        task.physical_words[14] = task_buffer(rt, task.words[14], task.words[15], false, true, object);
    /* Graphics ucode_size describes the linked source image, including code
     * overlays loaded by the bootstrap. It can exceed the 4 KiB IMEM bank. */
    uint32_t code_limit = task.words[0] == 1 ? 8192 : 4096;
    if (task.words[3] > 4096 || task.words[5] > code_limit)
        recomp_fail("SP microcode source exceeds backend bounds", object);
    /* ABI1 audio writes buffers named in its command list and never consumes
     * the graphics output-buffer fields. Rayman 2 leaves those words at its
     * heap poison value; they are not audio DMA addresses. */
    if (task.words[0] != 2) {
        if (task.words[10])
            task.physical_words[10] = recomp_dma_address(rt, task.words[10], 1, true);
        if (task.words[11]) {
            /* FIFO microcode uses a one-past-end pointer. DRAM microcode
             * writes a length here and the RSP checks that DMA at execution. */
            uint32_t end = task.words[11];
            if (recomp_direct_address(end) && (end & UINT32_C(0x1fffffff)) == rt->rdram_size)
                task.physical_words[11] = (uint32_t)rt->rdram_size;
            else
                task.physical_words[11] = recomp_dma_address(rt, end, 1, false);
        }
    }
    task.resumed = (task.words[1] & 1) != 0;
    if (task.resumed) {
        uint32_t key = recomp_ram_address(rt, object, 64);
        if (task.words[0] != 1 || !t->has_yielded_task || t->yielded_key != key || !task.words[14] || !task.words[15])
            recomp_fail("invalid SP task resume", object);
        recomp_store(rt, object + 4, task.words[1] & ~1u, 4);
        task.physical_words[6] = task.physical_words[14];
        task.physical_words[7] = task.physical_words[15];
    }
    t->observed = task;
    t->loaded = task;
    t->has_loaded = true;
    prepare_sp_status(t);
}

static void submit_on_host(Runtime *rt, void *opaque) {
    TaskRecord *r = opaque;
    RecompTasks *t = tasks(rt);
    if (!t->backend.submit(rt, t->backend.userdata, &r->task))
        recomp_fail("backend rejected SP task", r->task.guest_address);
}

static void start_task(Runtime *rt, uint32_t object) {
    RecompTasks *t = tasks(rt);
    if (!t->has_loaded || t->active ||
        recomp_ram_address(rt, object, 64) != recomp_ram_address(rt, t->loaded.guest_address, 64))
        recomp_fail("SP start without matching loaded task", object);
    if (t->next_token == UINT64_MAX)
        recomp_fail("SP task token exhausted", object);
    if (t->has_yielded_task && t->loaded.words[0] == 1 && recomp_ram_address(rt, object, 64) != t->yielded_key)
        recomp_fail("multiple suspended graphics tasks require additional backend support", object);
    TaskRecord *r = calloc(1, sizeof(*r));
    if (!r)
        recomp_fail("SP task allocation failed", object);
    r->task = t->loaded;
    r->task.token = ++t->next_token;
    RECOMP_LOG_SAMPLED("task",
                       "submit token=%" PRIu64 " type=%" PRIu32 " task=0x%08" PRIx32 " ucode=0x%08" PRIx32
                       " data=0x%08" PRIx32 " bytes=%" PRIu32 " resumed=%s",
                       r->task.token, r->task.words[0], object, r->task.words[4], r->task.words[12], r->task.words[13],
                       r->task.resumed ? "yes" : "no");
    t->observed = r->task;
    if (t->has_yielded_task && t->yielded_key == recomp_ram_address(rt, object, 64))
        t->has_yielded_task = false;
    /* The previous DP and a later task can both finish between guest polls.
     * Deliver ready records in submission order, preserving SP-before-DP. */
    *t->append = r;
    t->append = &r->next;
    t->active = r;
    t->sp_status = (t->sp_status & ~(SP_HALT | SP_BROKE | SP_SINGLE_STEP)) | SP_INTR_BREAK;
    t->has_loaded = false;
    t->stats.submissions++;
    RECOMP_STAT_ADD(rt, display_lists, r->task.words[0] == 1);
    RECOMP_STAT_ADD(rt, audio_tasks, r->task.words[0] == 2);
    t->stats.pending_records++;
    recomp_on_host(rt, submit_on_host, r);
}

// Submit the loaded SP task to its backend and track its completion.
void recomp_os_sp_task_start_go(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    start_task(rt, mips_reg_a0(ctx));
}

static void yield_on_host(Runtime *rt, void *opaque) {
    MipsContext *ctx = opaque;
    RecompTasks *t = tasks(rt);
    /* Supported tasks finish at a whole-list boundary. Deliver their queued
     * completions before deciding whether a backend yield is still needed. */
    poll_tasks(rt);
    if (tasks(rt)->active) {
        recomp_task_services_flush(rt);
        poll_tasks(rt);
    }
    t->sp_status |= SP_YIELD;
    if (!t->active)
        return;
    TaskRecord *r = t->active;
    if (r->task.words[0] != 1 || !t->backend.yield)
        recomp_fail("SP task cannot yield", ctx->pc);
    if (r->yield_requested)
        return;
    r->yield_requested = true;
    if (r->sp_posted)
        return; /* The owner's completion is already queued. */
    if (!t->backend.yield(rt, t->backend.userdata, r->task.token))
        recomp_fail("backend rejected SP yield", ctx->pc);
}

// Request a graphics task yield if the SP is still executing it.
void recomp_os_sp_task_yield(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    recomp_on_host(rt, yield_on_host, ctx);
}

// Apply the status commands issued by the verified SDK task and fault routines.
void recomp_os_sp_set_status(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    RecompTasks *t = tasks(rt);
    uint32_t command = mips_reg_a0(ctx);
    switch (command) {
        case 0x2b00: /* Enable break interrupts and clear the three task signals. */
            prepare_sp_status(t);
            break;
        case 0x125: /* Clear halt, broke and single step; enable break interrupts. */
            start_task(rt, t->loaded.guest_address);
            break;
        case 0x400: /* Request a yield. */
            recomp_on_host(rt, yield_on_host, ctx);
            break;
        case 0x4082: /* Fault handler: halt, disable break interrupts and set task done. */
            recomp_task_halt_sp(rt);
            t->sp_status = (t->sp_status & ~SP_INTR_BREAK) | SP_TASK_DONE;
            break;
        default:
            recomp_fail("unsupported SDK SP status command", command);
    }
}

// Report whether the SP task yielded and update the guest task flags after a yield request.
void recomp_os_sp_task_yielded(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    uint32_t status = recomp_task_sp_status(rt);
    uint32_t yielded = (status & SP_YIELDED) ? RECOMP_TASK_YIELDED : 0;
    if (status & SP_YIELD) {
        uint32_t object = mips_reg_a0(ctx);
        uint32_t flags = (uint32_t)recomp_load(rt, object + 4, 4);
        recomp_store(rt, object + 4, (flags | yielded) & ~RECOMP_TASK_DP_WAIT, 4);
    }
    mips_reg_v0(ctx) = mips_s32(yielded);
}

// Report that RDP command fetch is idle when the guest polls.
void recomp_os_dp_device_busy(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    /* DPC_STATUS_DMA_BUSY covers command fetch. Both submission paths take
     * ownership of all command words before the guest can poll again. */
    (void)rt;
    mips_reg_v0(ctx) = 0;
}

// Report that SP DMA and I/O are idle when the guest polls.
void recomp_os_sp_device_busy(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    /* SP DMA_BUSY, DMA_FULL and IO_FULL all clear before generated RSP
     * execution gives control back to the CPU. A pending SP event is separate. */
    (void)rt;
    mips_reg_v0(ctx) = 0;
}

typedef struct DpBuffer {
    uint32_t physical, size;
} DpBuffer;

static void submit_dp_on_host(Runtime *rt, void *opaque) {
    const DpBuffer *buffer = opaque;
    bool full_sync = rt->submit_dp_buffer(rt->dp_renderer, buffer->physical, buffer->size);
    /* The renderer drains earlier draws before this list. Publish their
     * task completions before the standalone list's full-sync interrupt. */
    if (rt->poll_tasks)
        rt->poll_tasks(rt);
    if (full_sync && !recomp_event_post(rt, 9))
        recomp_fail("raw RDP completion queue exhausted", buffer->physical);
}

// Submit the guest's aligned RDP command span and post a DP event if the renderer reports a full sync.
void recomp_os_dp_set_next_buffer(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    /* The SDK adds the low word of its o32 u64 length to the translated
     * start. DPC_START and DPC_END address eight-byte RDP words. */
    uint32_t physical = recomp_ram_address(rt, mips_reg_a0(ctx), 1);
    uint32_t bytes = mips_reg_a3(ctx);
    if (bytes > UINT32_MAX - physical)
        recomp_fail("wrapped raw RDP command span", physical);
    uint32_t start = physical & ~UINT32_C(7);
    uint32_t end = (physical + bytes) & ~UINT32_C(7);
    if (end != start) {
        DpBuffer buffer = {recomp_physical_address(rt, start, end - start), end - start};
        if (!rt->submit_dp_buffer)
            recomp_fail("raw RDP requires a renderer", start);
        recomp_on_host(rt, submit_dp_on_host, &buffer);
    }
    mips_reg_v0(ctx) = 0;
}

// Accept a guest RDP status write without changing the renderer's execution state.
void recomp_os_dp_set_status(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    /* Native task submission owns RDP execution; hardware freeze/flush and
     * performance-counter requests do not leave a pending MMIO operation. */
    (void)rt;
    (void)ctx;
}

// Return zero for the emulated RDP status register.
void recomp_os_dp_get_status(Runtime *rt, MipsContext *ctx) {
    (void)rt;
    RECOMP_TRACE_OS(rt, ctx);
    mips_reg_v0(ctx) = 0;
}

// Write zero to all four RDP performance counters in the caller's buffer.
void recomp_os_dp_get_counters(Runtime *rt, MipsContext *ctx) {
    RECOMP_TRACE_OS(rt, ctx);
    for (unsigned i = 0; i < 4; i++)
        recomp_store(rt, mips_reg_a0(ctx) + i * 4, 0, 4);
}
