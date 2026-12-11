#include "duke_input.h"
#include "duke_input_config.h"
#include "game.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

static bool enabled, gamepad_enabled, gamepad_active, injecting_movement, process_ready, process_mouse, wheel_gap;
static RecompCameraStick look_stick;
static RecompPad gamepad;
static double sensitivity, vertical, yaw_remainder, pitch_remainder;
static RecompMouseBuffer mouse;
static void (*poll_live_input)(Runtime *, void *);

static struct {
    bool ready;
    uint32_t tick;
    int32_t yaw, pitch, yaw_motion, pitch_motion;
} mouse_pose;

static int32_t half_yaw_offset, half_pitch_offset;

static void clear(void) {
    recomp_mouse_clear(&mouse);
    process_ready = process_mouse = injecting_movement = wheel_gap = false;
    yaw_remainder = pitch_remainder = 0;
}

static bool first_person_view(Runtime *rt) {
    return recomp_load8(rt, DUKE_INPUT_GAME_STATE) == 2 && !recomp_load8(rt, DUKE_INPUT_INACTIVE) &&
           recomp_load16(rt, DUKE_INPUT_PLAYERS) == 1 && !recomp_load16(rt, DUKE_INPUT_USER + DUKE_INPUT_PAUSED) &&
           !recomp_load8(rt, DUKE_INPUT_USER + DUKE_INPUT_OVERHEAD) &&
           !recomp_load16(rt, DUKE_INPUT_PLAYER + DUKE_INPUT_FIST) &&
           (int16_t)recomp_load16(rt, DUKE_INPUT_PLAYER + DUKE_INPUT_NEW_OWNER) < 0;
}

static bool player_alive(Runtime *rt) {
    return (int16_t)recomp_load16(rt, DUKE_INPUT_PLAYER + DUKE_INPUT_HEALTH) > 0;
}

bool duke_input_playable(Runtime *rt) {
    return first_person_view(rt) && player_alive(rt);
}

void duke_input_init(void (*poll)(Runtime *, void *)) {
    poll_live_input = poll;
    const char *setting = getenv("RECOMP_DUKE_MOUSE");
    enabled = !setting || strcmp(setting, "0");
    setting = getenv("RECOMP_DUKE_GAMEPAD");
    gamepad_enabled = setting && !strcmp(setting, "1");
    gamepad_active = false;
    look_stick = (RecompCameraStick){0};
    gamepad = (RecompPad){0};
#ifdef RECOMP_DEBUG
    if (recomp_game_replaying())
        enabled = gamepad_enabled = false;
#endif
    sensitivity = 0.08;
    setting = getenv("RECOMP_MOUSE_SENSITIVITY");
    if (setting && *setting) {
        char *end;
        sensitivity = strtod(setting, &end);
        recomp_game_require(end != setting && !*end && isfinite(sensitivity) && sensitivity >= 0.001 &&
                                sensitivity <= 10,
                            "mouse sensitivity must be 0.001..10 degrees per count", 0);
    }
    setting = getenv("RECOMP_MOUSE_INVERT_Y");
    vertical = setting && !strcmp(setting, "1") ? -1 : 1;
    clear();
}

void duke_input_submit(RecompMouseFrame frame) {
    if (!frame.active)
        clear();
    recomp_mouse_submit(&mouse, frame);
}

bool duke_input_poll(Runtime *rt, RecompRenderer *renderer, RecompPad *pad) {
    gamepad_active = false;
    bool view = first_person_view(rt);
    bool playable = view && player_alive(rt);
    recomp_renderer_gamepad_camera_mode(renderer, gamepad_enabled && playable);
    recomp_renderer_mouse_mode(renderer, enabled, enabled && view);
    if (!recomp_renderer_input(renderer, pad)) {
        duke_input_submit((RecompMouseFrame){0});
        return false;
    }
    RecompMouseFrame frame = recomp_renderer_mouse_frame(renderer);
    if (!playable)
        frame = (RecompMouseFrame){0}; // Discard death-camera motion and pass native respawn buttons through.
    duke_input_submit(frame);
    look_stick = recomp_renderer_camera_stick(renderer);
    gamepad = *pad;
    gamepad_active = gamepad_enabled && playable && look_stick.active && !frame.active;
    if (frame.active) {
        pad->buttons &= 0x1000; // Keep Start; the virtual map below owns gameplay actions.
        pad->stick_x = pad->stick_y = 0;
    }
    return true;
}

typedef struct DukeControls {
    uint16_t buttons, x, y, work[4];
    uint8_t aim;
} DukeControls;

static DukeControls save_controls(Runtime *rt) {
    DukeControls state = {.buttons = recomp_load16(rt, DUKE_INPUT_CONTROL_BUTTONS),
                          .x = recomp_load16(rt, DUKE_INPUT_CONTROL_X),
                          .y = recomp_load16(rt, DUKE_INPUT_CONTROL_Y),
                          .aim = recomp_load8(rt, DUKE_INPUT_PLAYER + DUKE_INPUT_AIM_MODE)};
    for (unsigned i = 0; i < 4; i++)
        state.work[i] = recomp_load16(rt, DUKE_INPUT_WORK_CONTROLS + i * 2);
    return state;
}

static void restore_controls(Runtime *rt, const DukeControls *state) {
    recomp_store16(rt, DUKE_INPUT_CONTROL_BUTTONS, state->buttons);
    recomp_store16(rt, DUKE_INPUT_CONTROL_X, state->x);
    recomp_store16(rt, DUKE_INPUT_CONTROL_Y, state->y);
    for (unsigned i = 0; i < 4; i++)
        recomp_store16(rt, DUKE_INPUT_WORK_CONTROLS + i * 2, state->work[i]);
    recomp_store8(rt, DUKE_INPUT_PLAYER + DUKE_INPUT_AIM_MODE, state->aim);
}

void duke_input_movement_hook(Runtime *rt, MipsContext *ctx, RecompFunction original) {
    if (injecting_movement && (uint32_t)mips_reg_ra(ctx) == DUKE_INPUT_MOVEMENT_RETURN) {
        // getinput has clamped digital movement and is about to rotate it using
        // the ROM's sine table. Add continuous left-stick travel at that boundary.
        int forward = (int32_t)recomp_load32(rt, DUKE_INPUT_FORWARD) + gamepad.stick_y;
        int side = (int32_t)recomp_load32(rt, DUKE_INPUT_SIDE) - gamepad.stick_x;
        forward = forward < -90 ? -90 : forward > 90 ? 90 : forward;
        side = side < -90 ? -90 : side > 90 ? 90 : side;
        recomp_store32(rt, DUKE_INPUT_FORWARD, (uint32_t)forward);
        recomp_store32(rt, DUKE_INPUT_SIDE, (uint32_t)side);
        // o32 passes each signed 64-bit multiply operand in a register pair.
        mips_reg_a0(ctx) = forward < 0 ? UINT64_MAX : 0;
        mips_reg_a1(ctx) = mips_s32((uint32_t)forward);
    }
    original(rt, ctx);
}

void duke_input_command_hook(Runtime *rt, MipsContext *ctx, RecompFunction original) {
    process_ready = false;
    if ((uint32_t)mips_reg_a0(ctx) == 0)
        mouse_pose.ready = false;
    if ((uint32_t)mips_reg_a0(ctx) != 0 || (uint32_t)mips_reg_ra(ctx) != DUKE_INPUT_COMMAND_RETURN ||
        !duke_input_playable(rt)) {
        clear();
        original(rt, ctx);
        return;
    }
    if (poll_live_input)
        recomp_on_host(rt, poll_live_input, NULL);
    RecompMouseFrame frame = recomp_mouse_consume(&mouse);
    if (gamepad_active && duke_input_playable(rt)) {
        DukeControls saved = save_controls(rt);
        recomp_store16(rt, DUKE_INPUT_CONTROL_BUTTONS, gamepad.buttons);
        recomp_store16(rt, DUKE_INPUT_CONTROL_X, (uint16_t)(int16_t)recomp_stick_axis(look_stick.x));
        // Native free-look consumes positive stick Y as downward pitch.
        recomp_store16(rt, DUKE_INPUT_CONTROL_Y, (uint16_t)(int16_t)recomp_stick_axis(look_stick.y));
        recomp_store8(rt, DUKE_INPUT_PLAYER + DUKE_INPUT_AIM_MODE, 1);
        injecting_movement = true;
        original(rt, ctx);
        injecting_movement = false;
        restore_controls(rt, &saved);
        process_ready = true;
        process_mouse = false;
        return;
    }
    if (!enabled || !frame.active || !duke_input_playable(rt) || !isfinite(frame.dx) || !isfinite(frame.dy)) {
        clear();
        original(rt, ctx);
        return;
    }
    uint16_t old_yaw = recomp_load16(rt, DUKE_INPUT_PLAYER + DUKE_INPUT_YAW);
    double unwrapped = old_yaw + yaw_remainder + frame.dx * sensitivity * (2048.0 / 360.0);
    double yaw = fmod(unwrapped, 2048.0);
    if (yaw < 0)
        yaw += 2048;
    uint16_t angle = (uint16_t)yaw;
    yaw_remainder = yaw - angle;
    // Two whole turns have the same midpoint. A single whole turn still moves
    // through a half turn even though the command ends at its original yaw.
    mouse_pose.yaw_motion = (int32_t)fmod(floor(unwrapped), 4096.0) - old_yaw;
    const double radians = 3.14159265358979323846 / 180.0;
    int32_t old_pitch = (int32_t)recomp_load32(rt, DUKE_INPUT_PLAYER + DUKE_INPUT_PITCH);
    double horizon = old_pitch + pitch_remainder;
    double pitch = atan((horizon - 100) / 128) / radians - frame.dy * sensitivity * vertical;
    pitch = fmax(-45, fmin(45, pitch));
    horizon = 100 + 128 * tan(pitch * radians);
    int32_t rounded = (int32_t)lround(horizon);
    pitch_remainder = horizon - rounded;
    mouse_pose.yaw = angle;
    mouse_pose.pitch = rounded;
    mouse_pose.pitch_motion = old_pitch >= -28 && old_pitch <= 228 ? rounded - old_pitch : 0;
    recomp_store16(rt, DUKE_INPUT_PLAYER + DUKE_INPUT_YAW, angle);
    recomp_store32(rt, DUKE_INPUT_PLAYER + DUKE_INPUT_PITCH, (uint32_t)rounded);

    // Let the ROM construct its own world-space movement, friction and action
    // bits through a temporary simple control map. No settings/save changes.
    uint32_t saved_map[16];
    for (unsigned i = 0; i < 16; i++) {
        saved_map[i] = recomp_load32(rt, DUKE_INPUT_CONTROL_MAP + i * 4);
        recomp_store32(rt, DUKE_INPUT_CONTROL_MAP + i * 4, (i == 3 || i == 4 || i == 15) ? 0 : 1u << i);
    }
    DukeControls saved = save_controls(rt);
    uint16_t buttons = 0;
    if (frame.actions & RECOMP_MOUSE_JUMP)
        buttons |= 1u << 0;
    if (frame.actions & (RECOMP_MOUSE_DEFEND | RECOMP_MOUSE_SECONDARY_ATTACK))
        buttons |= 1u << 1;
    if (frame.actions & RECOMP_MOUSE_ATTACK)
        buttons |= 1u << 2;
    if (frame.actions & RECOMP_MOUSE_USE)
        buttons |= 1u << 9;
    if (frame.actions & RECOMP_MOUSE_STATUS)
        buttons |= 1u << 10;
    if (frame.move_y > 0)
        buttons |= 1u << 11;
    if (frame.move_y < 0)
        buttons |= 1u << 12;
    if (frame.move_x < 0)
        buttons |= 1u << 13;
    if (frame.move_x > 0)
        buttons |= 1u << 14;
    if (wheel_gap) {
        mouse.pending.wheel = recomp_mouse_wheel_sum(mouse.pending.wheel, frame.wheel);
        frame.wheel = 0;
        wheel_gap = false;
    } else if (frame.wheel)
        wheel_gap = true;
    if (frame.wheel > 0 || (frame.actions & RECOMP_MOUSE_PREVIOUS_WEAPON))
        buttons |= 1u << 5;
    else if (frame.wheel < 0 || (frame.actions & RECOMP_MOUSE_NEXT_WEAPON))
        buttons |= 1u << 6;
    recomp_store16(rt, DUKE_INPUT_CONTROL_BUTTONS, buttons);
    recomp_store16(rt, DUKE_INPUT_CONTROL_X, 0);
    recomp_store16(rt, DUKE_INPUT_CONTROL_Y, 0);
    recomp_store8(rt, DUKE_INPUT_PLAYER + DUKE_INPUT_AIM_MODE, 0);
    original(rt, ctx);
    for (unsigned i = 0; i < 16; i++)
        recomp_store32(rt, DUKE_INPUT_CONTROL_MAP + i * 4, saved_map[i]);
    restore_controls(rt, &saved);
    process_ready = true;
    process_mouse = true;
}

void duke_input_process_hook(Runtime *rt, MipsContext *ctx, RecompFunction original) {
    if (!process_ready || (uint32_t)mips_reg_a0(ctx) != 0 || (uint32_t)mips_reg_ra(ctx) != DUKE_INPUT_PROCESS_RETURN ||
        !duke_input_playable(rt)) {
        clear();
        original(rt, ctx);
        return;
    }
    process_ready = false;
    uint8_t aim = recomp_load8(rt, DUKE_INPUT_PLAYER + DUKE_INPUT_AIM_MODE);
    // Native free-look suppresses slope auto-look and near-center snapping.
    // Hard landing, recoil, collision, weapons and all other effects still run.
    recomp_store8(rt, DUKE_INPUT_PLAYER + DUKE_INPUT_AIM_MODE, 1);
    recomp_store8(rt, DUKE_INPUT_PLAYER + DUKE_INPUT_CENTERING, 0);
    if (process_mouse)
        recomp_store8(rt, DUKE_INPUT_SYNC + 1, 0);
    original(rt, ctx);
    recomp_store8(rt, DUKE_INPUT_PLAYER + DUKE_INPUT_AIM_MODE, aim);
    if (!duke_input_playable(rt))
        clear();
    else if (process_mouse) {
        mouse_pose.tick = recomp_load32(rt, DUKE_INPUT_TOTALCLOCK);
        mouse_pose.ready = true;
    }
}

// The original midpoint uses floor(delta / 2). Recover its pre-mouse
// origin while keeping that same rounding for an odd native delta.
static int32_t half_offset(uint32_t native_delta, int32_t motion) {
    int32_t delta = (int32_t)(native_delta & 1) - motion;
    return delta >= 0 ? delta / 2 : -((1 - delta) / 2);
}

void duke_input_draw_half_view(Runtime *rt, MipsContext *ctx, RecompFunction original) {
    if (mouse_pose.ready && (uint32_t)mips_reg_a0(ctx) == 0 &&
        mouse_pose.tick == recomp_load32(rt, DUKE_INPUT_TOTALCLOCK) &&
        !recomp_load16(rt, DUKE_INPUT_PLAYER + DUKE_INPUT_THIRD_PERSON)) {
        // processinput snapshots the command's already-applied aim. A cut or
        // reset can replace that history; use the ROM's camera in that case.
        uint16_t old_yaw = recomp_load16(rt, DUKE_INPUT_PLAYER + DUKE_INPUT_PREVIOUS_YAW);
        int32_t old_pitch = (int32_t)recomp_load32(rt, DUKE_INPUT_PLAYER + DUKE_INPUT_PREVIOUS_PITCH);
        if (old_yaw == mouse_pose.yaw && mouse_pose.yaw_motion) {
            uint16_t yaw = recomp_load16(rt, DUKE_INPUT_PLAYER + DUKE_INPUT_YAW);
            half_yaw_offset = half_offset(yaw - old_yaw, mouse_pose.yaw_motion);
        }
        if (old_pitch == mouse_pose.pitch && mouse_pose.pitch_motion) {
            uint32_t pitch = recomp_load32(rt, DUKE_INPUT_PLAYER + DUKE_INPUT_PITCH);
            uint32_t offset = recomp_load16(rt, DUKE_INPUT_PLAYER + DUKE_INPUT_PITCH_OFFSET);
            uint32_t old_offset = recomp_load32(rt, DUKE_INPUT_PLAYER + DUKE_INPUT_PREVIOUS_PITCH_OFFSET);
            half_pitch_offset = half_offset(pitch + offset - old_pitch - old_offset, mouse_pose.pitch_motion);
        }
    }
    original(rt, ctx);
    half_yaw_offset = half_pitch_offset = 0;
}

int32_t duke_mouse_view_yaw(int32_t value) {
    return half_yaw_offset ? (int32_t)(((uint32_t)value + half_yaw_offset) & 2047) : value;
}

int32_t duke_mouse_view_pitch(int32_t value) {
    return value + half_pitch_offset;
}
