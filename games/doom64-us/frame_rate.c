#include "frame_rate.h"
#include "game.h"
#include "game_config.h"
#include "generated.h"
#include <stdlib.h>
#include <string.h>

static bool fast_frames, drawing_pair, midpoint, late;

void doom64_frame_rate_init(void) {
    const char *fps = getenv("RECOMP_DOOM64_FPS");
    fast_frames = !fps || !*fps || !strcmp(fps, "60");
    recomp_game_require(fast_frames || !strcmp(fps, "30") || !strcmp(fps, "native"),
                        "RECOMP_DOOM64_FPS accepts native, 30 or 60", 0);
}

bool doom64_fast_frames(void) {
    return fast_frames;
}

bool doom64_midpoint_frame(void) {
    return midpoint;
}

int32_t doom64_frame_hold(int32_t elapsed) {
    // Let a completed framebuffer swap after one VI while P_Drawer is active.
    // The scheduler still waits for DP completion and the actual VI swap.
    return drawing_pair && elapsed == 1 ? 2 : elapsed;
}

uint32_t doom64_sky_paused(Runtime *rt, uint32_t address) {
    // The cloud scroll, fire simulation and thunder sound share this pause
    // check. Only the endpoint draw advances them or consumes random numbers.
    return midpoint ? 1 : recomp_load32(rt, address);
}

void doom64_draw_world_frames(Runtime *rt, MipsContext *ctx, RecompFunction original) {
    if (!fast_frames || recomp_load32(rt, DOOM_INPUT_PLAYBACK) || recomp_load32(rt, DOOM_INPUT_RECORDING) ||
        recomp_load32(rt, DOOM_INPUT_PAUSED) || recomp_load32(rt, DOOM_INPUT_MENU_CALL) ||
        (recomp_load32(rt, DOOM_INPUT_PLAYER + 0x144) & 3)) {
        late = false;
        original(rt, ctx);
        return;
    }

    uint32_t start = recomp_load32(rt, DOOM_60_DRAWSYNC2);
    uint32_t elapsed = recomp_load32(rt, DOOM_60_VSYNC) - start;
    unsigned budget = late ? 1 : 2;
    drawing_pair = true;
    if (budget == 2 && elapsed < 2) {
        uint32_t fade = recomp_load32(rt, DOOM_60_SKY_FADE);
        midpoint = true;
        original(rt, ctx);
        midpoint = false;
        // The evil sky is the one animation updated without a pause check.
        recomp_store32(rt, DOOM_60_SKY_FADE, fade);
    }
    original(rt, ctx);
    drawing_pair = false;
    // MiniLoop accounts for drawsync1 once per ticker. Give it the retraces
    // for both draws and skip a midpoint to catch up after a late exchange.
    elapsed = recomp_load32(rt, DOOM_60_DRAWSYNC2) - start;
    recomp_store32(rt, DOOM_60_DRAWSYNC1, elapsed);
    late = elapsed > budget;
}
