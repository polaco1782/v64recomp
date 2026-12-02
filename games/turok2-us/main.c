#define _POSIX_C_SOURCE 200809L
#include "game.h"
#include "generated.h"
#include "renderer.h"
#include "acclaim_pager.h"
#include "audio.h"
#include "acclaim_controls.h"
#include <stdlib.h>
#include "game_config.h"

static RecompRenderer *renderer;
static RecompAudio *audio;
static uint64_t wall_origin;
static bool boot_retired;
static bool skip_second_prologue;

void turok2_cinema_update(Runtime *rt, MipsContext *ctx, RecompFunction original) {
    enum { ADON = 11, PORT_INTRO = 12, GAMEPLAY = 13 };

    uint32_t engine = (uint32_t)mips_reg_a0(ctx);
    uint32_t mode = recomp_load32(rt, engine + 0x23fd8);
    uint32_t destination = (uint32_t)mips_reg_a2(ctx);
    bool first = mode == ADON && destination == PORT_INTRO;
    bool second = mode == PORT_INTRO && destination == GAMEPLAY;
    if (!first && !second)
        skip_second_prologue = false;

    // The retail handler masks out Start in these two modes at 0x288e98.
    // Use its normal button transition and let each scene run its own teardown.
    if ((first || second) && recomp_load32(rt, engine + 0x23fdc) == mode &&
        ((second && skip_second_prologue) || (recomp_load32(rt, 0x800f5d2c) & 0x9000))) {
        skip_second_prologue = first;
        recomp_store8(rt, engine + 0x23fe1, 2);
        recomp_store32(rt, engine + 0x23fdc, destination);
        recomp_store32(rt, 0x800f5d2c, 0);
        return;
    }
    original(rt, ctx);
}

static uint64_t guest_time(void *opaque) {
    (void)opaque;
    return wall_origin ? recomp_game_monotonic() - wall_origin : 0;
}

static void prepare_call(Runtime *rt, uint32_t address) {
    /* mainproc has begun on its real OSThread. Retire the synthetic boot
     * continuation before the allocator can reuse its reserved RAM. */
    if (!boot_retired && address == BOOT_MAIN_HANDOFF_CALL && recomp_thread_id(rt, 0) == BOOT_MAIN_ID) {
        const MipsContext *ctx = recomp_thread_context(rt, 0);
        recomp_game_require(ctx == recomp_thread_context(rt, BOOT_MAIN_THREAD) &&
                                (uint32_t)mips_reg_ra(ctx) == BOOT_MAIN_HANDOFF_RETURN,
                            "unexpected Turok 2 boot handoff", address);
        recomp_thread_destroy(rt, BOOT_BOOT_OBJECT);
        boot_retired = true;
    }
}

static bool submit(Runtime *rt, void *opaque, const RecompTask *task) {
    (void)rt;
    (void)opaque;
    recomp_game_require(task->words[0] == 1 || task->words[0] == 2, "unsupported Turok 2 RSP task",
                        task->guest_address);
    bool okay = task->words[0] == 2 ? recomp_audio_submit(audio, task) : recomp_renderer_submit(renderer, task);
    recomp_game_require(okay, "Turok 2 task profile rejected", task->words[4]);
    return true;
}

int main(int argc, char **argv) {
    RecompGameOptions options;
    int parsed = recomp_game_options(argc, argv, &options);
    if (parsed)
        return parsed < 0 ? 2 : 0;
    Runtime rt;
    recomp_game_require(recomp_runtime_init(&rt, BOOT_RAM_SIZE, recomp_functions, recomp_function_count,
                                            recomp_boot_sections, recomp_section_count),
                        "runtime init failed", 0);
    uint8_t *rom = recomp_game_rom(&rt, &options, BOOT_ROM_SIZE, boot_sha1);
    rt.prepare_call = prepare_call;
    rt.page_mapping_changed = acclaim_check_executable_mapping;
    recomp_set_address_resolver(&rt, acclaim_resolve_address);
    recomp_copy_to_ram(&rt, BOOT_INITIAL_LOAD_ADDRESS, rom + BOOT_INITIAL_ROM_OFFSET, BOOT_INITIAL_LOAD_SIZE);
    for (size_t i = 0; i < sizeof(boot_parameters) / sizeof(boot_parameters[0]); i++)
        recomp_store(&rt, boot_parameters[i][0], boot_parameters[i][1], 4);
    RecompClockConfig clock = {.ticks_per_second = BOOT_COUNTER_HZ, .now_ns = guest_time};
    RecompSchedulerConfig scheduler = {.thread_tail = BOOT_THREAD_TAIL,
                                       .run_queue = BOOT_RUN_QUEUE,
                                       .active_queue = BOOT_ACTIVE_QUEUE,
                                       .running_thread = BOOT_RUNNING_THREAD,
                                       .idle_thread = BOOT_IDLE_THREAD,
                                       .fpu_fr1 = true};
    RecompPlatformConfig platform = {.vi_period_ticks = 781250,
                                     .vi_clock = BOOT_VI_CLOCK,
                                     .clock_rate = BOOT_CLOCK_RATE,
                                     .app_nmi_buffer = 0x8000031c};
    wall_origin = recomp_game_monotonic();
    recomp_game_require(recomp_clock_init(&rt, &clock) && recomp_scheduler_init(&rt, &scheduler) &&
                            recomp_platform_init(&rt, &platform),
                        "Turok 2 services init failed", 0);
    RecompIOConfig io = {.connected_mask = 1, .pak_mask = 1, .pak_paths = {options.save}};
    RecompTaskBackend backend = {.submit = submit};
    recomp_game_require(recomp_io_init(&rt, &io) && recomp_tasks_init(&rt, &backend), "Turok 2 IO init failed", 0);
    renderer = recomp_renderer_create_named(&rt, options.data, "Turok 2: Seeds of Evil");
    recomp_game_require(renderer != NULL, "renderer initialization failed", 0);
    acclaim_controls_init(renderer);
    RecompAudioConfig config = {
        .output_enabled = true, .playback = !options.mute, .task_profile = &turok2_audio_profile};
    audio = recomp_game_audio_create(&rt, &config);
    recomp_game_require(audio != NULL, "Turok 2 audio initialization failed", 0);
    recomp_thread_create(&rt, BOOT_BOOT_OBJECT, -1, BOOT_ENTRY, 0, BOOT_BOOT_STACK, 0);
    recomp_thread_start(&rt, BOOT_BOOT_OBJECT);
    uint64_t next_present = recomp_game_monotonic();
    for (uint32_t frame = 0; !options.frames || frame < options.frames; frame++) {
        RecompPad pad = {.connected = true};
        if (!acclaim_controls_poll(&rt, renderer, &pad))
            break;
        recomp_game_require(recomp_game_input(&rt, 0, &pad), "Turok 2 input update failed", 0);
        for (unsigned batch = 0; batch < 32; batch++)
            if (recomp_scheduler_run(&rt, 32) != RECOMP_RUN_BUDGET)
                break;
        recomp_game_require(recomp_game_present(renderer), "Turok 2 presentation failed", 0);
        next_present = recomp_game_next_deadline(next_present, 16666667);
        recomp_game_pace(&rt, next_present);
    }
    recomp_audio_destroy(audio);
    recomp_renderer_destroy(renderer);
    recomp_runtime_destroy(&rt);
    free(rom);
    return 0;
}
