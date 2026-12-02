#include "game.h"
#include "generated.h"
#include "renderer.h"
#include "recomp_audio.h"
#include "game_config.h"
#include <stdlib.h>

typedef struct Demo {
    RecompRenderer *renderer;
    RecompAudio *audio;
    RecompViRegisters vi;
    uint64_t frames;
    uint32_t limit;
    uint64_t guest_ns, next_frame, frame_ns;
    uint32_t frame_fraction, frame_remainder, audio_clock;
    bool running;
} Demo;

static Demo movie;

enum { PCM_START = 0x16d8, PCM_STRIDE = 2940, PCM_BYTES = 2936, MOVIE_FRAMES = 6572 };

static uint64_t demo_clock(void *opaque) {
    return ((Demo *)opaque)->guest_ns;
}

static void wait_audio(Runtime *rt, void *opaque) {
    Demo *demo = opaque;
    /* This bare-metal program reuses one PCM buffer and polls until DMA ends.
     * Advance its hardware clock to that event, rather than adding host sleep
     * and scheduling overhead to every block. VI below paces the same stream. */
    uint64_t end = recomp_platform_next_deadline(rt);
    uint64_t now = recomp_count64(rt), hz = recomp_clock_frequency(rt);
    if (end != UINT64_MAX && end > now)
        demo->guest_ns += ((end - now) * UINT64_C(1000000000) + hz - 1) / hz;
}

static void present(Runtime *rt, void *opaque) {
    Demo *demo = opaque;
    recomp_game_require(recomp_renderer_submit_rdp(demo->renderer, 0x800012f0, 0x800016d8, &demo->vi, demo->vi.origin),
                        "Bad Apple RDP DMA failed", 0x800012f0);
    recomp_game_require(recomp_game_present(demo->renderer), "Bad Apple presentation failed", 0);
    demo->frames++;
    RecompPad pad = {0};
    demo->running = recomp_renderer_input(demo->renderer, &pad) && (!demo->limit || demo->frames < demo->limit);
    (void)rt;
}

static void wait_scanline(Runtime *rt, void *opaque) {
    Demo *demo = opaque;
    /* One PCM block accompanies each movie frame. Use its actual AI duration:
     * the ROM advances by 735 stereo frames but AI alignment plays only 734.
     * A separate 30 Hz clock slowly drains playback even without host jitter.
     * Catch up after short stalls. Rebase after a stall beyond three blocks
     * instead of bursting enough stale PCM to trigger the backend queue cap. */
    uint64_t now = recomp_game_monotonic();
    if (!demo->next_frame || (now > demo->next_frame && now - demo->next_frame > 3 * demo->frame_ns))
        demo->next_frame = now;
    recomp_game_sleep(demo->next_frame);
    demo->next_frame += demo->frame_ns;
    demo->frame_remainder += demo->frame_fraction;
    if (demo->frame_remainder >= demo->audio_clock) {
        demo->next_frame++;
        demo->frame_remainder -= demo->audio_clock;
    }
    (void)rt;
}

uint32_t bad_apple_stream_word(Runtime *rt, uint32_t address) {
    uint32_t offset = address - UINT32_C(0xb0000000);
    recomp_game_require(address >= UINT32_C(0xb126eed8) && !(address & 3) && offset <= rt->rom_size - 4,
                        "Bad Apple compressed word outside stream", address);
    const uint8_t *p = rt->rom + offset;
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

/* LZSS hands off here with a3 already advanced to the next compressed frame.
 * The original PI length is inclusive. AI plays the eight-byte-aligned prefix. */
void bad_apple_submit_pcm(Runtime *rt, MipsContext *ctx) {
    while (recomp_ai_state(rt).queued)
        recomp_on_host(rt, wait_audio, &movie);
    uint32_t offset = PCM_START + (uint32_t)(movie.frames % MOVIE_FRAMES) * PCM_STRIDE;
    recomp_game_require(offset <= rt->rom_size && PCM_STRIDE <= rt->rom_size - offset, "Bad Apple audio outside ROM",
                        offset);
    recomp_copy_to_physical(rt, PCM_START, rt->rom + offset, PCM_STRIDE);
    MipsContext call = {0};
    /* The SDK entry takes a CPU pointer. The demo programs a fixed AI bus address. */
    call.gpr[4] = mips_s32(UINT32_C(0xa0000000) | PCM_START);
    call.gpr[5] = PCM_BYTES;
    recomp_os_ai_set_next_buffer(rt, &call);
    recomp_game_require(call.gpr[2] == 0, "Bad Apple audio submission failed", offset);
    (void)ctx;
}

void bad_apple_present_frame(Runtime *rt, MipsContext *ctx) {
    recomp_on_host(rt, wait_scanline, &movie);
    recomp_on_host(rt, present, &movie);
    (void)ctx;
}

void bad_apple_play(Runtime *rt, MipsContext *ctx) {
    /* Values materialized by the checked NTSC startup before the movie loop. */
    movie.vi = (RecompViRegisters){.status = 0x203,
                                   .origin = 0xa0100000,
                                   .width = 320,
                                   .intr = 512,
                                   .burst = 0x03e52239,
                                   .v_sync = 0x20d,
                                   .h_sync = 0xc15,
                                   .leap = 0x0c150c15,
                                   .h_start = 0x006c02ec,
                                   .v_start = 0x002501ff,
                                   .v_burst = 0x000e0204,
                                   .x_scale = 0x200,
                                   .y_scale = 0x400};
    MipsContext call = {0};
    call.gpr[4] = 48681812 / (0x89e + 1);
    recomp_os_ai_set_frequency(rt, &call);
    RecompAiState ai = recomp_ai_state(rt);
    recomp_game_require(ai.dac_rate == 0x89e + 1 && ai.clock, "Bad Apple audio divisor mismatch", ai.dac_rate);
    uint64_t duration = (uint64_t)(PCM_BYTES / 4) * ai.dac_rate * UINT64_C(1000000000);
    movie.audio_clock = ai.clock;
    movie.frame_ns = duration / ai.clock;
    movie.frame_fraction = (uint32_t)(duration % ai.clock);
    RecompFunction decode_lzss = recomp_lookup(rt, 0x800010d8);
    RecompFunction decode_rle = recomp_lookup(rt, 0x80001218);
    while (movie.running) {
        if (movie.frames % MOVIE_FRAMES == 0)
            mips_reg_a3(ctx) = mips_s32(UINT32_C(0xb126eed8));
        decode_lzss(rt, ctx);
        decode_rle(rt, ctx);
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
                        "Bad Apple runtime init failed", 0);
    uint8_t *rom = recomp_game_rom(&rt, &options, BOOT_ROM_SIZE, boot_sha1);
    recomp_copy_to_ram(&rt, BOOT_INITIAL_LOAD_ADDRESS, rom + BOOT_INITIAL_ROM_OFFSET, BOOT_INITIAL_LOAD_SIZE);
    movie = (Demo){.limit = options.frames, .running = true};
    RecompClockConfig clock = {.ticks_per_second = BOOT_COUNTER_HZ, .now_ns = demo_clock, .userdata = &movie};
    RecompSchedulerConfig scheduler = {.thread_tail = BOOT_THREAD_TAIL, .checkpoint_interval = 4096};
    RecompPlatformConfig platform = {.vi_period_ticks = BOOT_COUNTER_HZ / 60};
    recomp_game_require(recomp_clock_init(&rt, &clock) && recomp_scheduler_init(&rt, &scheduler) &&
                            recomp_platform_init(&rt, &platform),
                        "Bad Apple native services init failed", 0);
    /* The bare-metal ROM does not call libultra. Initialize the shared native
     * AI service with NTSC timing before submitting the movie audio. */
    recomp_store(&rt, 0x80000300, 1, 4);
    MipsContext init = {0};
    recomp_os_initialize(&rt, &init);
    movie.renderer = recomp_renderer_create_named(&rt, options.data, "Bad Apple!! - v64recomp");
    recomp_game_require(movie.renderer != NULL, "Bad Apple renderer init failed", 0);
    RecompAudioConfig audio_config = {.playback = !options.mute, .output_enabled = true};
    movie.audio = recomp_game_audio_create(&rt, &audio_config);
    recomp_game_require(movie.audio != NULL, "Bad Apple audio init failed", 0);
    recomp_thread_create(&rt, BOOT_THREAD_OBJECT, 1, BOOT_ENTRY, 0, BOOT_THREAD_STACK, 10);
    recomp_thread_start(&rt, BOOT_THREAD_OBJECT);
    while (movie.running) {
        RecompRunResult result = recomp_scheduler_run(&rt, 64);
        recomp_game_require(!movie.running || result == RECOMP_RUN_BUDGET, "Bad Apple guest stopped unexpectedly",
                            BOOT_ENTRY);
    }
    recomp_audio_destroy(movie.audio);
    recomp_renderer_destroy(movie.renderer);
    recomp_runtime_destroy(&rt);
    free(rom);
    return 0;
}
