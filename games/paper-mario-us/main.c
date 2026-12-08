#include "game.h"
#include "generated.h"
#include "renderer.h"
#include "audio.h"
#include "game_config.h"
#include <stdlib.h>

static RecompRenderer *renderer;
static RecompAudio *audio;

static bool submit(Runtime *rt, void *opaque, const RecompTask *task) {
    (void)rt;
    (void)opaque;
    recomp_game_require(task->words[0] == 1 || task->words[0] == 2, "unsupported RSP task type", task->guest_address);
    bool ok = task->words[0] == 2 ? recomp_audio_submit(audio, task) : recomp_renderer_submit(renderer, task);
    recomp_game_require(ok, "Paper Mario RSP task rejected", task->words[4]);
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
    recomp_copy_to_ram(&rt, 0x80000000, rom + BOOT_IPL3_ROM_OFFSET, BOOT_IPL3_COPY_SIZE);
    RecompClockConfig clock = {.ticks_per_second = BOOT_COUNTER_HZ, .timer_sentinel = BOOT_TIMER_SENTINEL};
    RecompSchedulerConfig scheduler = {.thread_tail = BOOT_THREAD_TAIL,
                                       .run_queue = BOOT_RUN_QUEUE,
                                       .active_queue = BOOT_ACTIVE_QUEUE,
                                       .running_thread = BOOT_RUNNING_THREAD,
                                       .event_table = BOOT_EVENT_TABLE};
    RecompPlatformConfig platform = {.vi_period_ticks = BOOT_COUNTER_HZ / 60,
                                     .vi_clock = BOOT_VI_CLOCK,
                                     .clock_rate = BOOT_CLOCK_RATE,
                                     .final_rom = BOOT_FINAL_ROM,
                                     .cart_handle = BOOT_CART_HANDLE,
                                     .app_nmi_buffer = 0x8000031c,
                                     .timer_list = BOOT_TIMER_LIST,
                                     .current_time = BOOT_CURRENT_TIME,
                                     .base_counter = BOOT_BASE_COUNTER,
                                     .vi_intr_count = BOOT_VI_INTR_COUNT,
                                     .code_loads = code_loads,
                                     .code_load_groups = code_load_groups,
                                     .code_load_count = sizeof(code_loads) / sizeof(code_loads[0])};
    recomp_game_require(recomp_clock_init(&rt, &clock) && recomp_scheduler_init(&rt, &scheduler) &&
                            recomp_platform_init(&rt, &platform),
                        "Paper Mario services init failed", 0);
    RecompIOConfig io = {.connected_mask = 1};
    RecompTaskBackend tasks = {.submit = submit, .raw_sp_dma = recomp_rsp_raw_dma};
    recomp_game_require(recomp_io_init(&rt, &io) && recomp_tasks_init(&rt, &tasks), "IO/task init failed", 0);
    for (uint32_t address = 0xa4000000; address < 0xa4002000; address += 4)
        recomp_store32(&rt, address, UINT32_MAX);
    for (size_t i = 0; i < sizeof(boot_parameters) / sizeof(boot_parameters[0]); i++)
        recomp_store(&rt, boot_parameters[i][0], boot_parameters[i][1], 4);
    recomp_game_require(recomp_flash_open(&rt, options.save), "cannot open Paper Mario FlashRAM", 0);
    renderer = recomp_renderer_create_named(&rt, options.data, "Paper Mario");
    recomp_game_require(renderer != NULL, "renderer initialization failed", 0);
    RecompAudioConfig ac = {.output_enabled = true, .playback = !options.mute, .task_profile = &audio_profile};
    audio = recomp_game_audio_create(&rt, &ac);
    recomp_game_require(audio != NULL, "audio initialization failed", 0);
    recomp_run_ipl(&rt, BOOT_ENTRY, false);
    uint64_t deadline = recomp_game_monotonic();
    for (uint32_t frame = 0; !options.frames || frame < options.frames; frame++) {
        RecompPad pad = {.connected = true};
        if (!recomp_renderer_input(renderer, &pad))
            break;
        recomp_game_require(recomp_game_input(&rt, 0, &pad), "controller update failed", 0);
        deadline = recomp_game_next_deadline(deadline, 16666667);
        recomp_game_pace(&rt, deadline);
        recomp_game_require(recomp_game_present(renderer), "presentation failed", 0);
    }
    recomp_audio_destroy(audio);
    recomp_renderer_destroy(renderer);
    recomp_runtime_destroy(&rt);
    free(rom);
    return 0;
}
