#include "game.h"
#include "generated.h"
#include "game_config.h"
#include <stdlib.h>
#include <string.h>

static RecompRenderer *renderer;
static bool running;
static uint32_t frame, frame_limit;
static uint64_t deadline, guest_ns;

static uint64_t vi_time(void *unused) {
    (void)unused;
    return guest_ns;
}

static void poll_pad(Runtime *rt) {
    RecompPad pad = {.connected = true};
    running = recomp_renderer_input(renderer, &pad);
    recomp_game_require(recomp_game_input(rt, 0, &pad), "controller update failed", 0);
}

static void scanout(Runtime *rt, void *opaque) {
    const RecompViRegisters *vi = opaque;
    deadline = recomp_game_next_deadline(deadline, 16666667);
    recomp_game_sleep(deadline);
    recomp_renderer_set_raw_vi(renderer, vi, 0x80000000u | vi->origin);
    recomp_game_require(recomp_game_present(renderer), "VI presentation failed", vi->origin);
    frame++;
    if (frame_limit && frame >= frame_limit)
        running = false;
    else
        poll_pad(rt);
}

/* Complete checked hardware routine. a0 points at the fourteen VI words, a1 at the
 * uncached stereo block. The translated cartridge produces both before this call. */
void harbor_exchange_frame(Runtime *rt, MipsContext *ctx) {
    uint32_t words[14];
    uint32_t address = mips_reg_a0(ctx);
    for (unsigned i = 0; i < 14; i++)
        words[i] = recomp_load32(rt, address + i * 4);
    RecompViRegisters vi;
    _Static_assert(sizeof(words) == sizeof(vi), "N64 VI register layout");
    memcpy(&vi, words, sizeof(vi));
    guest_ns += 16666667;
    MipsContext ai = {0};
    mips_reg_a0(&ai) = mips_reg_a1(ctx);
    mips_reg_a1(&ai) = 1600;
    recomp_os_ai_set_next_buffer(rt, &ai);
    recomp_game_require(!mips_reg_v0(&ai), "AI FIFO full at retrace", address);
    recomp_on_host(rt, scanout, &vi);
    if (!running)
        recomp_thread_stop(rt, 0);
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
    RecompClockConfig clock = {.ticks_per_second = 46875000, .now_ns = vi_time};
    RecompSchedulerConfig scheduler = {.thread_tail = BOOT_THREAD_TAIL, .checkpoint_interval = 4096};
    RecompPlatformConfig platform = {.vi_period_ticks = 46875000 / 60};
    RecompIOConfig io = {.connected_mask = 1};
    recomp_game_require(recomp_clock_init(&rt, &clock) && recomp_scheduler_init(&rt, &scheduler) &&
                            recomp_platform_init(&rt, &platform) && recomp_io_init(&rt, &io),
                        "device init failed", 0);
    recomp_store32(&rt, 0x80000300, 1);
    MipsContext init = {0};
    recomp_os_initialize(&rt, &init);
    recomp_ai_write_rate(&rt, 0x04500010, 2027);
    recomp_ai_write_rate(&rt, 0x04500014, 15);
    renderer = recomp_renderer_create_named(&rt, options.data, "Harbor Run 64");
    recomp_game_require(renderer != NULL, "renderer init failed", 0);
    static const RecompFramebufferSize extent = {640, 480};
    recomp_renderer_set_framebuffer_sizes(renderer, &extent, 1);
    recomp_renderer_set_ram_scanout(renderer);
    RecompAudioConfig config = {.playback = !options.mute, .output_enabled = true};
    RecompAudio *audio = recomp_game_audio_create(&rt, &config);
    recomp_game_require(audio != NULL, "audio init failed", 0);
    frame_limit = options.frames;
    deadline = recomp_game_monotonic();
    poll_pad(&rt);
    recomp_thread_create(&rt, BOOT_THREAD_OBJECT, 1, BOOT_ENTRY, 0, BOOT_THREAD_STACK, 10);
    recomp_thread_start(&rt, BOOT_THREAD_OBJECT);
    while (running) {
        RecompRunResult result = recomp_scheduler_run(&rt, 64);
        recomp_game_require(!running || result == RECOMP_RUN_BUDGET, "cartridge stopped", BOOT_ENTRY);
    }
    recomp_audio_destroy(audio);
    recomp_renderer_destroy(renderer);
    recomp_runtime_destroy(&rt);
    free(rom);
    return 0;
}
