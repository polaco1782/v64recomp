#define _POSIX_C_SOURCE 200809L
#include "game.h"
#include "generated.h"
#include "renderer.h"
#include "audio.h"
#include "game_config.h"
#include "quake2_input.h"
#include "fov.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static RecompRenderer *renderer;
static RecompAudio *audio;
static uint64_t wall_origin;
static bool running, timed_gameplay;
static uint32_t frame_ms, thirds_ms;

void quake2_game_frame(Runtime *rt, MipsContext *ctx, RecompFunction original) {
    timed_gameplay = recomp_game_60fps() && quake2_world_playable(rt);
    if (timed_gameplay) {
        uint32_t previous_ms = recomp_load32(rt, 0x8008594c);
        if (frame_ms != previous_ms)
            thirds_ms = 0; // The cartridge reset the level clock.
        // NTSC contributes 50 thirds of a millisecond per elapsed retrace.
        uint32_t retraces = (uint32_t)mips_reg_a0(ctx);
        uint64_t elapsed_thirds = (uint64_t)retraces * 50 + thirds_ms;
        frame_ms = previous_ms + (uint32_t)(elapsed_thirds / 3);
        thirds_ms = (uint32_t)(elapsed_thirds % 3);
    } else {
        thirds_ms = 0;
    }
    original(rt, ctx);
}

void quake2_store_game_ms(Runtime *rt, uint32_t address, uint32_t original_ms) {
    recomp_store32(rt, address, timed_gameplay ? frame_ms : original_ms);
}

void quake2_store_next_tick(Runtime *rt, uint32_t address, uint32_t next_ms) {
    if (timed_gameplay) {
        // The engine runs one think/weapon tick when its deadline is due.
        // Keep the original 100 ms period across late frames and long stalls.
        uint32_t previous_deadline = recomp_load32(rt, address);
        uint32_t now_ms = next_ms - 100;
        next_ms -= (now_ms - previous_deadline) % 100;
    }
    recomp_store32(rt, address, next_ms);
}

static uint64_t guest_time(void *opaque) {
    (void)opaque;
    return recomp_game_monotonic() - wall_origin;
}

static bool submit(Runtime *rt, void *opaque, const RecompTask *task) {
    (void)rt;
    (void)opaque;
    recomp_game_require(task->words[0] == 1 || task->words[0] == 2, "unsupported RSP task type", task->guest_address);
    bool ok = task->words[0] == 2 ? recomp_audio_submit(audio, task) : recomp_renderer_submit(renderer, task);
    recomp_game_require(ok, "Quake II RSP task rejected", task->words[4]);
    return true;
}

static bool poll_input(Runtime *rt, RecompPad *pad) {
    if (quake2_input_poll(rt, renderer, pad))
        return true;
    running = false;
    return false;
}

static void poll_command_input(Runtime *rt, void *opaque) {
    (void)opaque;
    if (!running)
        return;
    RecompPad pad = {.connected = true};
    if (poll_input(rt, &pad))
        recomp_game_require(recomp_game_input(rt, 0, &pad), "controller update failed", 0);
}

static void drain(Runtime *rt) {
    for (unsigned batch = 0; running && batch < 32; batch++) {
        if (recomp_scheduler_run(rt, 32) != RECOMP_RUN_BUDGET)
            break;
    }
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
    RecompSchedulerConfig scheduler = {.thread_tail = BOOT_THREAD_TAIL,
                                       .run_queue = BOOT_RUN_QUEUE,
                                       .active_queue = BOOT_ACTIVE_QUEUE,
                                       .running_thread = BOOT_RUNNING_THREAD};
    RecompPlatformConfig platform = {.vi_period_ticks = 781250,
                                     .vi_clock = BOOT_VI_CLOCK,
                                     .clock_rate = BOOT_CLOCK_RATE,
                                     .final_rom = BOOT_FINAL_ROM,
                                     .app_nmi_buffer = 0x8000031c};
    wall_origin = recomp_game_monotonic();
    recomp_game_require(recomp_clock_init(&rt, &clock) && recomp_scheduler_init(&rt, &scheduler) &&
                            recomp_platform_init(&rt, &platform),
                        "Quake II services init failed", 0);
    RecompIOConfig io = {.connected_mask = 1, .pak_mask = 1, .pak_paths = {options.save}};
    RecompTaskBackend backend = {.submit = submit, .raw_sp_dma = recomp_rsp_raw_dma};
    recomp_game_require(recomp_io_init(&rt, &io) && recomp_tasks_init(&rt, &backend), "Quake II IO/task init failed",
                        0);
    renderer = recomp_renderer_create_named(&rt, options.data, "Quake II");
    recomp_game_require(renderer != NULL, "renderer initialization failed", 0);
    running = true;
    quake2_input_init(poll_command_input);
    quake2_fov_init(renderer);
    RecompAudioConfig ac = {
        .output_enabled = true, .playback = !options.mute, .prebuffer_ms = 160, .task_profile = &quake2_audio_profile};
    audio = recomp_game_audio_create(&rt, &ac);
    recomp_game_require(audio != NULL, "audio initialization failed", 0);
    recomp_run_ipl(&rt, BOOT_ENTRY, false);
    uint64_t next_present = recomp_game_monotonic();
    uint32_t frame = 0;
    for (; running && (!options.frames || frame < options.frames); frame++) {
        RecompPad pad = {.connected = true};
        if (!poll_input(&rt, &pad))
            break;
        recomp_game_require(recomp_game_input(&rt, 0, &pad), "controller update failed", 0);
        drain(&rt);
        if (!running)
            break;
        recomp_game_require(recomp_game_present(renderer), "presentation failed", 0);
        next_present = recomp_game_next_deadline(next_present, 16666667);
        recomp_game_pace(&rt, next_present);
    }
    recomp_audio_destroy(audio);
    recomp_renderer_destroy(renderer);
    recomp_runtime_destroy(&rt);
    free(rom);
    return 0;
}
