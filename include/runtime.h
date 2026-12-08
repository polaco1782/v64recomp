#ifndef RECOMP_RUNTIME_H
#define RECOMP_RUNTIME_H

#include "recomp.h"
#include "recomp_os.h"

#ifdef __cplusplus
extern "C" {
#endif

/* N64 libultra o32 guest layouts; no host pointers are written to guest RAM. */
enum {
    RECOMP_THREAD_BYTES = 0x1b0,
    RECOMP_QUEUE_BYTES = 24,
    RECOMP_MESG_NOBLOCK = 0,
    RECOMP_MESG_BLOCK = 1,
    RECOMP_OS_STOPPED = 1,
    RECOMP_OS_RUNNABLE = 2,
    RECOMP_OS_RUNNING = 4,
    RECOMP_OS_WAITING = 8,
    RECOMP_OS_EVENTS = 15
};

enum { RECOMP_CAUSE_SW1 = 0x100, RECOMP_CAUSE_SW2 = 0x200, RECOMP_CAUSE_COUNTER = 0x8000 };

typedef enum RecompThreadState {
    RECOMP_STOPPED,
    RECOMP_READY,
    RECOMP_RUNNING,
    RECOMP_WAIT_SEND,
    RECOMP_WAIT_RECV,
    RECOMP_DEAD
} RecompThreadState;

typedef enum RecompRunResult {
    RECOMP_RUN_COMPLETE,
    RECOMP_RUN_WAITING,
    RECOMP_RUN_STOPPED,
    RECOMP_RUN_BUDGET
} RecompRunResult;

typedef struct RecompThreadSnapshot {
    uint32_t object;
    int32_t id, priority;
    RecompThreadState state;
    bool current, idle;
    MipsContext context;
} RecompThreadSnapshot;

/* Read-only diagnostic snapshot; also safe before scheduler initialization. */
size_t recomp_thread_snapshots(Runtime *, RecompThreadSnapshot *, size_t capacity);
/* Optional native stack boundary for diagnostic unwinding. */
void recomp_set_trace_ceiling(uintptr_t);
/* Execute a callback on the owner's main stack while the guest fiber is parked.
 * Main-stack callers execute directly. Callbacks must not block/yield guest threads. */
void recomp_on_host(Runtime *, void (*callback)(Runtime *, void *), void *);

typedef struct RecompThreadName {
    uint32_t entry;   /* Original guest entry address, independent of guest ID. */
    const char *name; /* Logical guest-thread diagnostic label: 1..15 bytes, excluding the NUL. */
} RecompThreadName;

typedef struct RecompSchedulerConfig {
    uint32_t thread_tail;                                          /* Guest address of an eight-byte tail sentinel. */
    uint32_t run_queue, active_queue, running_thread, event_table; /* Optional guest globals. */
    size_t native_stack_size;                                      /* Fiber stack; zero reserves 8 MiB on demand. */
    unsigned checkpoint_interval;                                  /* Backedges per yield; zero selects 64. */
    uint32_t stop_before_entry; /* Debugger stop before a thread's first instruction. */
    const uint32_t *stop_before_entries;
    size_t stop_before_count;             /* Additional checked demo/debugger boundaries. */
    bool fpu_fr1;                         /* SDK uses 0x230-byte threads with 32 independent 64-bit FPRs. */
    const RecompThreadName *thread_names; /* Optional game-owned table; must outlive the scheduler. */
    size_t thread_name_count;
} RecompSchedulerConfig;

/* Guest fibers and host callbacks execute serially on the owner's OS thread. Guest code must
 * reach checkpoints/hooks to yield; max_resumes is not an instruction budget.
 * Destroy backends and drain their queues before destroying the runtime. */
bool recomp_scheduler_init(Runtime *, const RecompSchedulerConfig *);
void recomp_scheduler_destroy(Runtime *);
/* Run the cartridge entry until it returns or libultra dispatches its first thread.
 * The entry sets its own guest stack. fpu_fr1 selects its compiled FPU register mode. */
void recomp_run_ipl(Runtime *, uint32_t entry, bool fpu_fr1);
RecompRunResult recomp_scheduler_run(Runtime *, size_t max_resumes);
/* Service pending hardware and stop before the next guest dispatch once the
 * host deadline is reached. now() and deadline use the same time base. A guest
 * still has to reach its next normal yield; this is not asynchronous preemption. */
RecompRunResult recomp_scheduler_run_until(Runtime *, size_t max_resumes, uint64_t deadline, uint64_t (*now)(void));
/* Use the running or next runnable guest's mask when polling an interrupt source. */
bool recomp_scheduler_interrupt_enabled(Runtime *, uint32_t mask);
void recomp_thread_create(Runtime *, uint32_t object, int32_t id, uint32_t entry, uint32_t argument, uint32_t stack,
                          int32_t priority);
void recomp_thread_start(Runtime *, uint32_t object);
void recomp_thread_stop(Runtime *, uint32_t object); /* Zero selects current. */
void recomp_thread_fault(Runtime *, uint32_t faulted_thread_global, uint32_t address, uint32_t cause);
void recomp_thread_destroy(Runtime *, uint32_t object);
void recomp_thread_yield(Runtime *);
int32_t recomp_thread_priority(Runtime *, uint32_t object);
int32_t recomp_thread_id(Runtime *, uint32_t object);
void recomp_thread_set_priority(Runtime *, uint32_t object, int32_t priority);
RecompThreadState recomp_thread_state(Runtime *, uint32_t object);
const MipsContext *recomp_thread_context(Runtime *, uint32_t object);

void recomp_queue_create(Runtime *, uint32_t object, uint32_t messages, int32_t count);
int32_t recomp_queue_send(Runtime *, uint32_t object, uint32_t message, int32_t flag, bool jam);
int32_t recomp_queue_recv(Runtime *, uint32_t object, uint32_t destination, int32_t flag);
int32_t recomp_queue_peek(Runtime *, uint32_t object, uint32_t *message);
void recomp_resume_pi_event(Runtime *, uint32_t event_slot);
void recomp_event_bind(Runtime *, uint32_t event, uint32_t queue, uint32_t message);
/* event_post may be called from backend worker threads. Returns false if
 * the bounded pending FIFO is full or the event ID is invalid. Delivery runs
 * on the scheduler's owner thread, at a run/checkpoint boundary. */
bool recomp_event_post(Runtime *, uint32_t event);

typedef uint64_t (*RecompNowNs)(void *);

typedef struct RecompClockConfig {
    uint64_t ticks_per_second;
    RecompNowNs now_ns; /* NULL uses CLOCK_MONOTONIC. */
    void *userdata;
    uint32_t timer_sentinel; /* Optional guest __osBaseTimer, 32 bytes. */
} RecompClockConfig;

bool recomp_clock_init(Runtime *, const RecompClockConfig *);
void recomp_clock_destroy(Runtime *);
uint64_t recomp_count64(Runtime *);
/* Read CPU Count at a tick sampled from recomp_count64. */
uint32_t recomp_cpu_count_at(Runtime *, uint64_t ticks);
bool recomp_cpu_compare_pending(Runtime *);
uint64_t recomp_get_time(Runtime *);
void recomp_set_time(Runtime *, uint64_t);
void recomp_timer_set(Runtime *, uint32_t timer, uint64_t countdown, uint64_t interval, uint32_t queue,
                      uint32_t message);
bool recomp_timer_stop(Runtime *, uint32_t timer);
uint64_t recomp_clock_next_deadline(Runtime *); /* UINT64_MAX if none. */
uint32_t recomp_clock_timer_sentinel(Runtime *);
uint64_t recomp_clock_frequency(Runtime *);
/* Freeze the guest counter while a live code repair blocks execution. */
void recomp_clock_pause(Runtime *);
void recomp_clock_resume(Runtime *);

typedef struct RecompBootLoad {
    uint32_t section, vram, rom_offset, size;
} RecompBootLoad;

/* SHA-1 binds the canonical ROM. The caller retains immutable bytes until destroy. */
bool recomp_rom_attach(Runtime *, const uint8_t *, size_t, const uint8_t sha1[20]);
bool recomp_is_viewer_unmapped(const Runtime *, uint32_t cart_bus_address);
/* Validate the complete load plan before writing RAM or activating sections. */
bool recomp_boot_load(Runtime *, const RecompBootLoad *, size_t);

typedef struct RecompPlatformConfig {
    uint32_t clock_rate, final_rom;
    uint32_t vi_clock; /* Optional guest osViClock, used by AI frequency setup. */
    uint32_t timer_list, current_time, base_counter, vi_intr_count;
    uint32_t app_nmi_buffer;
    uint32_t cart_handle, drive_handle; /* Optional SDK OSPiHandle storage. */
    uint32_t sram_size;                 /* Zero or 32 KiB; PI domain 2 cartridge SRAM. */
    const char *sram_path;              /* Optional save image, valid until platform destroy. */
    uint64_t vi_period_ticks;
    const RecompBootLoad *code_loads;
    const uint32_t *code_load_groups; /* Parallel to code_loads. Equal nonzero IDs share a DMA overlay slot. */
    size_t code_load_count;
} RecompPlatformConfig;

typedef struct RecompViState {
    bool manager_created, black;
    uint32_t mode, special_features, framebuffer, retrace_count;
    uint64_t retraces;
    uint32_t current_framebuffer; /* Pending swaps become current at a VI retrace. */
    float x_factor, y_factor;
} RecompViState;

bool recomp_platform_init(Runtime *, const RecompPlatformConfig *);
void recomp_platform_destroy(Runtime *);
void recomp_pi_refresh_code_mappings(Runtime *);
RecompViState recomp_vi_state(Runtime *);
bool recomp_flash_open(Runtime *, const char *path);
bool recomp_flash_mapped_word(Runtime *, uint32_t bus, uint32_t *word, bool write);

typedef struct RecompViRegisters {
    uint32_t status, origin, width, intr, current_line, burst, v_sync, h_sync, leap, h_start, v_start, v_burst, x_scale,
        y_scale;
} RecompViRegisters;

RecompViRegisters recomp_vi_mode_registers(Runtime *, uint32_t mode, unsigned field);
bool recomp_vi_latched_registers(Runtime *, RecompViRegisters *);
/* Snapshot the current scanout. False before a mode is set. */
bool recomp_vi_registers(Runtime *, RecompViRegisters *);

typedef struct RecompAiState {
    uint32_t clock, frequency, dac_rate, bit_rate;
    bool enabled;
    uint32_t queued, address, length;
    uint64_t submissions, completed, rejected, events;
} RecompAiState;

RecompAiState recomp_ai_state(Runtime *);
void recomp_ai_write_rate(Runtime *, uint32_t bus, uint32_t value);
/* Next VI or AI completion in counter ticks, or UINT64_MAX when inactive.
 * Query after running the scheduler; this does not itself deliver events. */
uint64_t recomp_platform_next_deadline(Runtime *);

typedef struct RecompAiOutput {
    /* Owner thread, once when each accepted DMA becomes the FIFO head.
     * Copy PCM before returning; this callback must not yield guest threads. */
    bool (*start)(Runtime *, void *, uint32_t physical, uint32_t bytes, uint32_t clock, uint32_t divisor);
    void *opaque;
    void (*pause)(void *, bool paused);
} RecompAiOutput;

bool recomp_ai_set_output(Runtime *, const RecompAiOutput *);
void recomp_ai_pause_output(Runtime *, bool paused);
uint32_t recomp_virtual_to_physical(Runtime *, uint32_t address);
/* Resolve the first guest byte, then check the physical span advanced by DMA. */
uint32_t recomp_dma_address(Runtime *, uint32_t address, size_t bytes, bool write);

typedef struct RecompPad {
    bool connected;
    uint16_t buttons;
    int8_t stick_x, stick_y;
} RecompPad;

typedef struct RecompRumbleOutput {
    void *userdata;
    uint32_t device; /* Nonzero identity for the current gamepad attachment. */
    bool (*set)(void *, uint32_t device, bool enabled);
} RecompRumbleOutput;

typedef struct RecompIOConfig {
    uint8_t connected_mask;
    uint32_t eeprom_size;    /* 0, 512 or 2048 bytes. */
    const char *eeprom_path; /* NULL keeps an in-memory device. Copied at init. */
    /* SI completion delay; zero completes at the next SI access or scheduler poll. */
    uint64_t si_transfer_ticks;
    uint8_t pak_mask;         /* One 32 KiB Controller Pak per selected port. */
    const char *pak_paths[4]; /* NULL keeps that Pak in memory. Copied at init. */
} RecompIOConfig;

typedef struct RecompIOStats {
    uint64_t reads_started, reads_completed, si_events;
    uint64_t queries_started, queries_completed;
    uint64_t eeprom_reads, eeprom_writes, persistence_failures;
    uint64_t pak_reads, pak_writes;
    bool read_pending;
    bool query_pending;
} RecompIOStats;

/* Owner-thread input snapshots; adapters submit N64 button masks and stick values. */
/* Atomically replace the complete on-disk image after a guest save operation. */
bool recomp_save_image(const char *path, const uint8_t *bytes, size_t size);

enum {
    RECOMP_SI_DRAM_ADDR = 0x04800000,
    RECOMP_SI_PIF_RD64B = 0x04800004,
    RECOMP_SI_PIF_WR64B = 0x04800010,
    RECOMP_SI_STATUS = 0x04800018,
    RECOMP_PIF_RAM = 0x1fc007c0
};

uint32_t recomp_si_read_word(Runtime *, uint32_t bus);
void recomp_si_write_word(Runtime *, uint32_t bus, uint32_t value);
void recomp_si_end_boot(Runtime *);
bool recomp_io_init(Runtime *, const RecompIOConfig *);
void recomp_io_destroy(Runtime *);
bool recomp_input_set(Runtime *, unsigned, const RecompPad *);
/* The renderer owns the backend and detaches it before releasing userdata. */
void recomp_input_set_rumble(Runtime *, unsigned, const RecompRumbleOutput *);
void recomp_input_toggle_rumble(Runtime *, unsigned, const RecompRumbleOutput *);
RecompIOStats recomp_io_stats(Runtime *);

typedef enum RecompTaskCompletion { RECOMP_SP_DONE, RECOMP_SP_YIELDED, RECOMP_DP_DONE } RecompTaskCompletion;

enum {
    RECOMP_TASK_YIELDED = 1,
    RECOMP_TASK_DP_WAIT = 2,
    RECOMP_TASK_LOADABLE = 4,
    RECOMP_TASK_USER_FLAGS = 0xf0
}; /* SDK OS_TASK_USR0..USR3: application metadata. */

typedef struct RecompTask {
    uint64_t token;
    uint32_t guest_address, words[16]; /* OSTask snapshot, guest pointers retained. */
    uint32_t physical_words[16];       /* RSP descriptor with DMA addresses latched by osSpTaskLoad. */
    bool resumed;
} RecompTask;

struct RecompRspState;

/* Native CPU-initiated SP DMA supplied by the compiled RSP backend. */
void recomp_rsp_raw_dma(struct RecompRspState *, uint32_t sp, uint32_t physical, uint32_t encoded_length, bool write);

void recomp_rsp_raw_write(struct RecompRspState *, uint32_t address, uint32_t value);

typedef struct RecompTaskBackend {
    void *userdata;
    bool (*submit)(Runtime *, void *, const RecompTask *);
    bool (*yield)(Runtime *, void *, uint64_t token);
    uint32_t additional_task_types; /* Explicit backend opt-in, bit N for task type N. */
    /* Verify a custom task whose inputs are in ucode_data instead of data_ptr.
     * Must authenticate its program and validate the complete input/output plan.
     * False retains the ordinary mandatory command-list validation. */
    bool (*validate_custom_data)(Runtime *, void *, const RecompTask *);
    bool clear_task_done_on_interrupt; /* SDK interrupt handler acknowledges SP with 0x8008. */
    void (*raw_sp_write)(struct RecompRspState *, uint32_t address, uint32_t value);
    void (*raw_sp_dma)(struct RecompRspState *, uint32_t sp, uint32_t physical, uint32_t encoded_length, bool write);
} RecompTaskBackend;

typedef struct RecompTaskStats {
    uint64_t submissions, sp_events, dp_events, yielded, rejected_completions;
    size_t pending_records;
} RecompTaskStats;

bool recomp_tasks_init(Runtime *, const RecompTaskBackend *);
uint32_t recomp_task_sp_status(Runtime *);
uint32_t recomp_task_read_sp_word(Runtime *, uint32_t address);
void recomp_task_write_sp_word(Runtime *, uint32_t address, uint32_t value);
void recomp_task_set_sp_status(Runtime *, uint32_t command);
/* The synchronous RSP backend carries these bits across task programs. Only
 * the active task's owner may borrow the word during its submit callback. */
uint32_t *recomp_task_rsp_status(Runtime *, uint64_t token);
bool recomp_task_requires_rsp_execution(const Runtime *);
void recomp_task_rsp_break_done(Runtime *, uint64_t token);
uint32_t *recomp_task_begin_rsp(Runtime *, uint64_t token, struct RecompRspState *);
void recomp_task_capture_rsp(Runtime *, uint64_t token, const struct RecompRspState *);
void recomp_tasks_destroy(Runtime *);
/* Optional owner services finish deferred backend work before events are emitted.
 * wait=true drains it during shutdown/load/yield. Compiled RSP execution is synchronous. */
bool recomp_task_service_add(Runtime *, void (*service)(Runtime *, void *, bool), void *);
void recomp_task_service_remove(Runtime *, void *);
void recomp_task_services_flush(Runtime *);
/* Callbacks run on the owner thread and must return without yielding. Copy the
 * descriptor for worker use. Only post_completion is safe from worker threads.
 * It reports FIFO admission; stale/duplicate receipts are rejected on polling. */
bool recomp_task_post_completion(Runtime *, uint64_t, RecompTaskCompletion);
/* Owner-thread completion additionally validates the token and rejects duplicates. */
bool recomp_task_complete(Runtime *, uint64_t, RecompTaskCompletion);
/* Owner-thread backend notice after a real SP receipt: this graphics list
 * ended without issuing a DP full sync. Retires its record without a DP event. */
bool recomp_task_finish_without_dp(Runtime *, uint64_t);
RecompTaskStats recomp_task_stats(Runtime *);
bool recomp_task_snapshot(Runtime *, RecompTask *);

/* SDK mapping arguments use either an ASID or the low EntryLo G/V/D bits. */
enum { RECOMP_TLB_GLOBAL = 1, RECOMP_TLB_VALID = 2, RECOMP_TLB_DIRTY = 4 };

/* Invalid halves have no physical base. Larger pages ignore low PFN bits. */
static inline uint32_t recomp_tlb_page_base(const RecompPageMapping *mapping, unsigned half) {
    uint32_t lo = mapping->entry_lo[half];
    return lo & RECOMP_TLB_VALID ? ((lo >> 6) << 12) & ~(mapping->page_size - 1) : UINT32_MAX;
}

uint32_t recomp_probe_tlb(const Runtime *, uint32_t address);

/* A ROM-bound 32-bit UTLB refill vector for a pageable code range. */
typedef struct RecompCodePager {
    uint32_t virtual_base, virtual_size, faulted_thread;
    const uint32_t *words;
    size_t word_count;
    void (*refill)(Runtime *);
} RecompCodePager;

void recomp_install_code_pager(Runtime *, const RecompCodePager *);
uint32_t recomp_tlb_table_word(Runtime *, uint32_t address);
void recomp_tlb_write_random(Runtime *);
void recomp_tlb_exception_address(Runtime *, uint32_t address);
/* Custom pagers take priority over identity and installed virtual mappings. */
void recomp_set_address_resolver(Runtime *, RecompAddressResolver);

#ifdef __cplusplus
}
#endif
#endif
