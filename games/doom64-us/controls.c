#include "controls.h"
#include "doom_fov_config.h"
#include "fov.h"
#include "frame_rate.h"
#include "game.h"
#include "game_config.h"
#include "render_pose.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

static bool enabled;
static double sensitivity = 0.08;
static RecompMouseBuffer mouse;
static uint32_t down, pressed;
static double tick_dx, tick_dy;
static bool tick_jump;
static uint32_t ticker, drawer;

void doom64_input_loop(Runtime *rt, MipsContext *ctx, RecompFunction original) {
    // Doom nests MiniLoop for submenus and during the intermission stop callback.
    uint32_t previous_ticker = ticker, previous_drawer = drawer;
    ticker = (uint32_t)mips_reg_a2(ctx);
    drawer = (uint32_t)mips_reg_a3(ctx);
    original(rt, ctx);
    ticker = previous_ticker;
    drawer = previous_drawer;
}

static uint16_t menu_confirm(Runtime *rt) {
    if (ticker == DOOM_INPUT_SAVE_TICKER || ticker == DOOM_INPUT_LOAD_TICKER)
        return 0x0003; // C-Left + C-Right
    // Warp accepts a C button. Ordinary menus and the intermission accept A.
    if (drawer == DOOM_INPUT_MENU_DRAWER ||
        (ticker == DOOM_INPUT_PLAYER_TICKER && recomp_load32(rt, DOOM_INPUT_PAUSED)))
        return recomp_load32(rt, DOOM_INPUT_MENU_CALL) == DOOM_INPUT_FEATURES_DRAWER ? 0x0001 : 0x8000;
    return ticker == DOOM_INPUT_INTERMISSION_TICKER ? 0x8000 : 0;
}

static bool playing(Runtime *rt) {
    return enabled && recomp_load32(rt, DOOM_INPUT_DRAWER) == 1 && !recomp_load32(rt, DOOM_INPUT_PAUSED) &&
           !recomp_load32(rt, DOOM_INPUT_RECORDING) && !recomp_load32(rt, DOOM_INPUT_PLAYBACK) &&
           !recomp_load32(rt, DOOM_INPUT_PLAYER + 4) && recomp_load32(rt, DOOM_INPUT_PLAYER);
}

void doom64_controls_init(RecompRenderer *renderer) {
    const char *mode = getenv("RECOMP_DOOM64_MOUSE");
    enabled = !mode || strcmp(mode, "0");
#ifdef RECOMP_DEBUG
    enabled = enabled && !recomp_game_replaying();
#endif
    if (!enabled)
        return;
    const char *value = getenv("RECOMP_MOUSE_SENSITIVITY");
    if (value && *value) {
        char *end;
        sensitivity = strtod(value, &end);
        recomp_game_require(end != value && !*end && isfinite(sensitivity) && sensitivity >= 0.001 && sensitivity <= 10,
                            "mouse sensitivity must be 0.001..10 degrees per count", 0);
    }
    recomp_renderer_separate_mouse_actions(renderer, true);
}

bool doom64_controls_poll(Runtime *rt, RecompRenderer *renderer, RecompPad *pad) {
    if (enabled && (recomp_load32(rt, DOOM_INPUT_DRAWER) != 1 || recomp_load32(rt, DOOM_INPUT_PLAYER + 4)))
        doom64_reset_pitch();
    uint16_t confirm = enabled ? menu_confirm(rt) : 0;
    recomp_renderer_menu_confirm(renderer, confirm);
    recomp_renderer_mouse_mode(renderer, enabled, confirm || playing(rt));
    if (!recomp_renderer_input(renderer, pad))
        return false;
    RecompMouseFrame frame = recomp_renderer_mouse_frame(renderer);
    if (confirm)
        frame = (RecompMouseFrame){0};
    pressed = frame.active ? pressed | (frame.actions & ~down & ~RECOMP_MOUSE_NUMBER_MASK) : 0;
    down = frame.actions;
    recomp_mouse_submit(&mouse, frame);
    return true;
}

static void select_weapon(Runtime *rt, unsigned key) {
    enum { Chainsaw, Fist, Pistol, Shotgun, SuperShotgun, Chaingun, RocketLauncher, Plasma, BFG, Unmaker };

    static const uint8_t weapons[] = {Fist,   Pistol, Shotgun, Chaingun, RocketLauncher,
                                      Plasma, BFG,    Unmaker, Chainsaw, SuperShotgun};
    if (!key || key > sizeof(weapons) / sizeof(weapons[0]))
        return;
    uint32_t current = recomp_load32(rt, DOOM_INPUT_PENDING_WEAPON);
    if (current == DOOM_INPUT_NO_WEAPON_CHANGE)
        current = recomp_load32(rt, DOOM_INPUT_READY_WEAPON);
    unsigned weapon = weapons[key - 1];
    if (weapon == Fist && current != Chainsaw && recomp_load32(rt, DOOM_INPUT_WEAPON_OWNED + 4 * Chainsaw))
        weapon = Chainsaw;
    if (weapon == Shotgun && current != SuperShotgun && recomp_load32(rt, DOOM_INPUT_WEAPON_OWNED + 4 * SuperShotgun))
        weapon = SuperShotgun;
    if (weapon != current && recomp_load32(rt, DOOM_INPUT_WEAPON_OWNED + 4 * weapon))
        recomp_store32(rt, DOOM_INPUT_PENDING_WEAPON, weapon);
}

void doom64_player_tick(Runtime *rt, MipsContext *ctx, RecompFunction original) {
    if (doom64_fast_frames()) {
        doom64_pose_capture(rt);
        doom64_fov_begin_tick();
    }
    RecompMouseFrame frame = recomp_mouse_consume(&mouse);
    bool jump_pressed = (pressed & RECOMP_MOUSE_JUMP) != 0;
    frame.actions |= pressed;
    pressed = 0;
    uint32_t current = recomp_load32(rt, DOOM_INPUT_BUTTONS);
    if (frame.active && playing(rt) && !(current & UINT32_C(0x10000000))) {
        select_weapon(rt, (frame.actions & RECOMP_MOUSE_NUMBER_MASK) >> RECOMP_MOUSE_NUMBER_SHIFT);
        // Doom's menu can reassign every action. Use the game's current
        // BT_DATA bindings so movement, weapons and the automap see real pad bits.
        uint32_t layout = recomp_load32(rt, DOOM_INPUT_BUTTON_LAYOUT);
        const bool actions[] = {frame.move_y > 0,
                                frame.move_y < 0,
                                (frame.actions & RECOMP_MOUSE_ATTACK) != 0,
                                (frame.actions & (RECOMP_MOUSE_USE | RECOMP_MOUSE_SECONDARY_ATTACK)) != 0,
                                (frame.actions & RECOMP_MOUSE_STATUS) != 0,
                                (frame.actions & RECOMP_MOUSE_SPEED) != 0,
                                false, // Strafe modifier; A/D use the dedicated strafes.
                                frame.move_x < 0,
                                frame.move_x > 0,
                                (frame.actions & RECOMP_MOUSE_PREVIOUS_WEAPON) != 0 || frame.wheel > 0,
                                (frame.actions & RECOMP_MOUSE_NEXT_WEAPON) != 0 || frame.wheel < 0};
        for (unsigned i = 0; i < sizeof(actions) / sizeof(actions[0]); ++i)
            if (actions[i])
                current |= recomp_load32(rt, layout + 8 + i * 4);
        recomp_store32(rt, DOOM_INPUT_BUTTONS, current);
        if (frame.wheel) {
            uint32_t mask = recomp_load32(rt, layout + (frame.wheel > 0 ? 44 : 48));
            recomp_store32(rt, DOOM_INPUT_OLD_BUTTONS, recomp_load32(rt, DOOM_INPUT_OLD_BUTTONS) & ~mask);
        }
        tick_dx = frame.dx;
        tick_dy = frame.dy;
        tick_jump = jump_pressed;
    }
    original(rt, ctx);
    tick_dx = tick_dy = 0;
    tick_jump = false;
}

static void jump(Runtime *rt, const MipsContext *ctx, uint32_t actor) {
    int32_t z = (int32_t)recomp_load32(rt, actor + 0x08);
    int32_t floor = (int32_t)recomp_load32(rt, actor + 0x44);
    int32_t ceiling = (int32_t)recomp_load32(rt, actor + 0x48);
    int32_t height = (int32_t)recomp_load32(rt, actor + 0x50);
    if (z != floor || (int64_t)z + height >= ceiling || recomp_load32(rt, actor + 0x5c))
        return;

    // 7.5 units per tick rises 32 units under P_PlayerZMovement's gravity.
    recomp_store32(rt, actor + 0x5c, 7 * 65536 + 32768);
    MipsContext sound = *ctx;
    mips_reg_sp(&sound) -= 16; // o32 argument slots for the additional call.
    mips_reg_a0(&sound) = mips_s32(actor);
    mips_reg_a1(&sound) = DOOM_INPUT_SFX_NOWAY;
    recomp_lookup(rt, DOOM_INPUT_START_SOUND)(rt, &sound);
}

void doom64_move_player(Runtime *rt, MipsContext *ctx, RecompFunction original) {
    if ((tick_dx || tick_dy || tick_jump) && (uint32_t)mips_reg_a0(ctx) == DOOM_INPUT_PLAYER) {
        uint32_t actor = recomp_load32(rt, DOOM_INPUT_PLAYER);
        uint32_t automap = recomp_load32(rt, DOOM_INPUT_PLAYER + 0x144);
        if (tick_dx && !(automap & 4)) {
            // One full turn is 2^32. Apply yaw before stick turning and thrust.
            double degrees = fmod(tick_dx * sensitivity, 360.0);
            uint32_t delta = (uint32_t)llround(degrees * (4294967296.0 / 360.0));
            recomp_store32(rt, actor + 0x38, recomp_load32(rt, actor + 0x38) - delta);
        }
        if (!(automap & 3) && actor == recomp_load32(rt, DOOM_FOV_CAMERA)) {
            if (tick_dy)
                doom64_adjust_pitch(-tick_dy * sensitivity);
            if (tick_jump)
                jump(rt, ctx, actor);
        }
        tick_dx = tick_dy = 0;
        tick_jump = false;
    }
    original(rt, ctx);
}
