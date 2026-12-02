#define _POSIX_C_SOURCE 200809L
#include "game.h"
#include "generated.h"
#include "renderer.h"
#include "audio.h"
#include "controls.h"
#include "reflections.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "game_config.h"

static RecompRenderer *renderer;
static bool window_closed;
static RecompAudio *audio;
static uint64_t now_ns, wall_origin;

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
                                       .idle_thread = BOOT_MAIN_OBJECT,
                                       .stop_before_entry = 0};
    RecompPlatformConfig platform = {.vi_period_ticks = 781250,
                                     .vi_clock = 0x8006f848,
                                     .clock_rate = 0x8006f840,
                                     .final_rom = 0x800db0c0,
                                     .app_nmi_buffer = 0x8000031c};
    recomp_game_require(recomp_clock_init(&rt, &clock) && recomp_scheduler_init(&rt, &scheduler) &&
                            recomp_platform_init(&rt, &platform),
                        "Quake 64 native services init failed", 0);
    RecompIOConfig io = {.connected_mask = 1, .pak_mask = 1, .pak_paths = {options.save}};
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
    recomp_thread_create(&rt, 0x803ff000, -1, BOOT_ENTRY, 0, 0x803fd000, 0);
    recomp_thread_start(&rt, 0x803ff000);
    uint64_t next_present = recomp_game_monotonic();
    for (uint32_t frame = 0; !window_closed && (!options.frames || frame < options.frames); frame++) {
        RecompPad pad = {.connected = true};
        if (!quake_controls_poll(&rt, renderer, &pad))
            break;
        recomp_game_require(recomp_game_input(&rt, 0, &pad), "controller update failed", 0);
        for (unsigned batch = 0; batch < 32; batch++) {
            if (recomp_scheduler_run(&rt, 32) != RECOMP_RUN_BUDGET)
                break;
            RecompThreadSnapshot threads[32];
            size_t count = recomp_thread_snapshots(&rt, threads, 32);
            bool work = false;
            for (size_t i = 0; i < count && i < 32; i++)
                if (threads[i].state == RECOMP_READY && threads[i].id != BOOT_MAIN_ID)
                    work = true;
            if (!work)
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
