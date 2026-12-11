#define _POSIX_C_SOURCE 200809L
#include "game.h"
#include "generated.h"
#include "renderer.h"
#include "audio.h"
#include "controls.h"
#include "reaper.h"
#include "zeus.h"
#include "reflections.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "game_config.h"
#include "quake_controls_config.h"

static RecompRenderer *renderer;
static bool window_closed;
static RecompAudio *audio;
static uint64_t now_ns, wall_origin;

static bool gameplay_60fps(Runtime *rt) {
    return recomp_game_60fps() && recomp_load32(rt, Q_CTL_RUNNING) == 1 && !recomp_load32(rt, Q_CTL_PHASE) &&
           !recomp_load32(rt, Q_CTL_INTERMISSION);
}

uint32_t quake_frame_hold_origin(Runtime *rt, uint32_t address) {
    uint32_t last = recomp_load32(rt, address);
    // The scheduler waits until (VI - last) >= 2. Backdate just this
    // comparison by one retrace while the ordinary gameplay loop is active.
    return gameplay_60fps(rt) ? last - 1 : last;
}

void quake_graphics_queued(Runtime *rt, const MipsContext *ctx) {
    const uint32_t event_queue = 0x800d7fd0, scheduler_thread = 0x800d7d78;
    if (mips_reg_v0(ctx) != 0 || !gameplay_60fps(rt))
        return;
    // Only wake the scheduler if it is waiting on its empty event queue.
    if (recomp_load32(rt, event_queue) == scheduler_thread && !recomp_load32(rt, event_queue + 8))
        (void)recomp_queue_send(rt, event_queue, 0x29e, RECOMP_MESG_NOBLOCK, false);
}

static void poll_controls(Runtime *rt, void *opaque) {
    (void)opaque;
    RecompPad pad = {.connected = true};
    if (!quake_controls_poll(rt, renderer, &pad))
        window_closed = true;
    else
        recomp_game_require(recomp_game_input(rt, 0, &pad), "Quake controller update failed", 0);
}

static uint64_t guest_time(void *opaque) {
    (void)opaque;
    return wall_origin ? recomp_game_monotonic() - wall_origin : now_ns;
}

static bool submit(Runtime *rt, void *opaque, const RecompTask *task) {
    (void)rt;
    (void)opaque;
    recomp_game_require(task->words[0] == 1 || task->words[0] == 2, "unsupported RSP task type", task->guest_address);
    bool ok = task->words[0] == 2 ? recomp_audio_submit(audio, task) : recomp_renderer_submit(renderer, task);
    recomp_game_require(ok, "game task rejected", task->words[4]);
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
    recomp_copy_to_ram(&rt, BOOT_INITIAL_LOAD_ADDRESS, rom + BOOT_INITIAL_ROM_OFFSET, BOOT_INITIAL_LOAD_SIZE);
    for (size_t i = 0; i < sizeof(boot_parameters) / sizeof(boot_parameters[0]); i++)
        recomp_store(&rt, boot_parameters[i][0], boot_parameters[i][1], 4);
    RecompClockConfig clock = {.ticks_per_second = BOOT_COUNTER_HZ, .now_ns = guest_time};
    RecompSchedulerConfig scheduler = {.thread_tail = 0x800706c0,
                                       .run_queue = 0x800706c8,
                                       .active_queue = 0x800706cc,
                                       .running_thread = 0x800706d0,
                                       .stop_before_entry = 0};
    RecompPlatformConfig platform = {.vi_period_ticks = 781250,
                                     .vi_clock = 0x8006f848,
                                     .clock_rate = 0x8006f840,
                                     .final_rom = 0x800db0c0,
                                     .app_nmi_buffer = 0x8000031c};
    recomp_game_require(recomp_clock_init(&rt, &clock) && recomp_scheduler_init(&rt, &scheduler) &&
                            recomp_platform_init(&rt, &platform),
                        "Quake 64 native services init failed", 0);
    quake_zeus_init();
    RecompIOConfig io = {.connected_mask = quake_reaper_enabled() ? 3 : 1, .pak_mask = 1, .pak_paths = {options.save}};
    RecompTaskBackend backend = {.submit = submit, .raw_sp_dma = recomp_rsp_raw_dma};
    recomp_game_require(recomp_io_init(&rt, &io) && recomp_tasks_init(&rt, &backend), "Quake 64 IO/task init failed",
                        0);
    renderer = recomp_renderer_create_named(&rt, options.data, "Quake 64");
    recomp_game_require(renderer != NULL, "renderer initialization failed", 0);
    recomp_renderer_set_level_reflections(renderer, quake_level_reflections);
    quake_controls_init(poll_controls);
    recomp_renderer_set_torch_source(renderer, quake_torch_lights);
    recomp_renderer_set_fov_hook(renderer, quake_fov_adjust);
    RecompAudioConfig ac = {.output_enabled = true,
                            .playback = !options.mute,
                            .prebuffer_ms = 160,
                            .task_profile = &quake_audio_task_profile};
    audio = recomp_game_audio_create(&rt, &ac);
    recomp_game_require(audio != NULL, "audio initialization failed", 0);
    wall_origin = recomp_game_monotonic();
    recomp_run_ipl(&rt, BOOT_ENTRY, scheduler.fpu_fr1);
    uint64_t next_present = recomp_game_monotonic();
    for (uint32_t frame = 0; !window_closed && (!options.frames || frame < options.frames); frame++) {
        RecompPad pad = {.connected = true};
        if (!quake_controls_poll(&rt, renderer, &pad))
            break;
        recomp_game_require(recomp_game_input(&rt, 0, &pad), "controller update failed", 0);
        for (unsigned batch = 0; batch < 32; batch++) {
            if (recomp_scheduler_run(&rt, 32) != RECOMP_RUN_BUDGET)
                break;
        }
        recomp_game_require(recomp_game_present(renderer), "presentation failed", 0);
        next_present = recomp_game_next_deadline(next_present, 16666667);
        recomp_game_pace(&rt, next_present);
    }
    recomp_audio_destroy(audio);
    recomp_renderer_destroy(renderer);
    quake_free_reflections();
    recomp_runtime_destroy(&rt);
    free(rom);
    return 0;
}
