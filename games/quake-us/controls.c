#include "controls.h"
#include "reaper.h"
#include "zeus.h"
#include "quake_controls_config.h"
#include "fov_control.h"
#include "game.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

static bool enabled, gamepad_enabled, gamepad_active, projection_valid, wide_render;
static int8_t move_x, move_y;
static double sensitivity, invert_y, matrix_scale;
static RecompFov fov;
static RecompMouseBuffer mouse;
static uint32_t native_projection[16];
static void (*poll_live_input)(Runtime *, void *);
#define radians (3.14159265358979323846 / 180)

static float from_bits(uint32_t bits) {
    float f;
    memcpy(&f, &bits, sizeof(f));
    return f;
}

static float read_float(Runtime *rt, uint32_t address) {
    return from_bits(recomp_load32(rt, address));
}

static void write_float(Runtime *rt, uint32_t address, float f) {
    uint32_t bits;
    memcpy(&bits, &f, sizeof(bits));
    recomp_store32(rt, address, bits);
}

static bool valid(Runtime *rt, uint32_t address, uint32_t size) {
    return address >= 0x80000000 && address < 0x80400000 && !(address & 3) && size <= rt->rdram_size &&
           (address & 0x1fffffff) <= rt->rdram_size - size;
}

static uint32_t live_entity(Runtime *rt, bool allow_multiplayer) {
    uint32_t players = recomp_load32(rt, Q_CTL_PLAYERS);
    if (recomp_load32(rt, Q_CTL_RUNNING) != 1 || recomp_load32(rt, Q_CTL_PHASE) ||
        (players != 1 && !(allow_multiplayer && players == 2)) || recomp_load32(rt, Q_CTL_INTERMISSION) ||
        recomp_load32(rt, Q_CTL_CLIENTS + Q_CTL_CONTROLLER))
        return 0;
    uint32_t entity = recomp_load32(rt, Q_CTL_CLIENTS + Q_CTL_ENTITY_POINTER);
    if (!valid(rt, entity, Q_CTL_MOVE_TYPE + 4) || !recomp_load16(rt, entity + Q_CTL_MOVE_TYPE))
        return 0;
    float health = read_float(rt, entity + Q_CTL_HEALTH);
    return isfinite(health) && health > 0 ? entity : 0;
}

bool quake_single_player_view(Runtime *rt) {
    return live_entity(rt, false) != 0;
}

void quake_controls_init(void (*poll)(Runtime *, void *)) {
    poll_live_input = poll;
    projection_valid = wide_render = false;
    matrix_scale = 1;
    recomp_mouse_clear(&mouse);
    const char *setting = getenv("RECOMP_QUAKE_MOUSE");
    enabled = !setting || strcmp(setting, "0");
    setting = getenv("RECOMP_QUAKE_GAMEPAD");
    gamepad_enabled = setting && !strcmp(setting, "1");
    gamepad_active = false;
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
    invert_y = setting && !strcmp(setting, "1") ? -1 : 1;
    double near_plane = from_bits(Q_CTL_NEAR_BITS), top = from_bits(Q_CTL_TOP_BITS);
    recomp_fov_init(&fov, 2 * atan(top / near_plane) / radians, near_plane / top);
}

void quake_fov_adjust(int steps) {
    recomp_fov_adjust(&fov, steps);
}

bool quake_controls_poll(Runtime *rt, RecompRenderer *renderer, RecompPad *pad) {
    bool playable = (enabled || gamepad_enabled) && live_entity(rt, enabled);
    bool dual_stick = gamepad_enabled && playable && recomp_load32(rt, Q_CTL_PLAYERS) == 1;
    gamepad_active = false;
    recomp_renderer_gamepad_camera_mode(renderer, dual_stick);
    recomp_renderer_mouse_mode(renderer, enabled, enabled && playable);
    if (!recomp_renderer_input(renderer, pad)) {
        recomp_mouse_clear(&mouse);
        return false;
    }
    RecompMouseFrame frame = recomp_renderer_mouse_frame(renderer);
    recomp_mouse_submit(&mouse, frame);
    if (frame.active) {
        // Native Start/pause remains available; the guest command owns actions.
        pad->buttons &= 0x1000;
        pad->stick_x = pad->stick_y = 0;
    } else if (dual_stick) {
        RecompCameraStick look = recomp_renderer_camera_stick(renderer);
        if (look.active) {
            gamepad_active = true;
            move_x = pad->stick_x;
            move_y = pad->stick_y;
            pad->stick_x = recomp_stick_axis(look.x);
            pad->stick_y = recomp_stick_axis(look.y); // Positive pitch looks down in Quake.
        }
    }
    return true;
}

static void add_stick_move(Runtime *rt, uint32_t field, int8_t axis, float speed) {
    if (axis) {
        float move = read_float(rt, field) + axis * (speed / RECOMP_STICK_MAX);
        write_float(rt, field, fmaxf(-speed, fminf(speed, move)));
    }
}

static void gamepad_command(Runtime *rt, MipsContext *ctx, RecompFunction original, uint32_t entity) {
    // The ROM applies the player's aim sensitivity, invert setting and pitch limits.
    // Temporarily give its single stick the four look actions, including in look-modifier mode.
    const uint32_t axes[] = {Q_CTL_AXIS_DOWN, Q_CTL_AXIS_UP, Q_CTL_AXIS_LEFT, Q_CTL_AXIS_RIGHT};
    const uint32_t actions[] = {8, 7, 5, 6};
    uint32_t saved[4], strafe = recomp_load32(rt, Q_CTL_LOOK_STRAFE);
    for (unsigned i = 0; i < 4; ++i) {
        saved[i] = recomp_load32(rt, Q_CTL_CONTROL_MAP + axes[i]);
        recomp_store32(rt, Q_CTL_CONTROL_MAP + axes[i], actions[i]);
    }
    recomp_store32(rt, Q_CTL_LOOK_STRAFE, 0);
    original(rt, ctx);
    for (unsigned i = 0; i < 4; ++i)
        recomp_store32(rt, Q_CTL_CONTROL_MAP + axes[i], saved[i]);
    recomp_store32(rt, Q_CTL_LOOK_STRAFE, strafe);
    if (live_entity(rt, false) != entity)
        return;

    uint32_t command = Q_CTL_CLIENTS + Q_CTL_COMMAND;
    bool speed = (recomp_load32(rt, command + Q_CTL_FLAGS) & 0x20) != 0;
    bool run = speed || recomp_load32(rt, Q_CTL_AUTORUN);
    add_stick_move(rt, command + Q_CTL_FORWARD, move_y, Q_CTL_FORWARD_SPEED * (run ? 2 : 1));
    add_stick_move(rt, command + Q_CTL_SIDE, move_x, Q_CTL_SIDE_SPEED * (speed ? 2 : 1));
}

void quake_command_hook(Runtime *rt, MipsContext *ctx, RecompFunction original) {
    quake_zeus_command(rt, ctx);
    if (quake_reaper_command(rt, ctx, original))
        return;
    uint32_t entity = live_entity(rt, enabled);
    if ((!enabled && !gamepad_enabled) || !entity) {
        recomp_mouse_clear(&mouse);
        original(rt, ctx);
        return;
    }
    // The ROM builds both players' commands in sequence. Only player one owns the mouse buffer.
    if ((uint32_t)mips_reg_ra(ctx) != Q_CTL_COMMAND_RETURN ||
        recomp_load32(rt, Q_CTL_CURRENT_CLIENT) != Q_CTL_CLIENTS || recomp_load32(rt, Q_CTL_CURRENT_ENTITY) != entity) {
        original(rt, ctx);
        return;
    }
    if (poll_live_input)
        recomp_on_host(rt, poll_live_input, NULL);
    if (gamepad_active) {
        gamepad_command(rt, ctx, original, entity);
        return;
    }
    RecompMouseFrame frame = recomp_mouse_consume(&mouse);
    uint32_t command = Q_CTL_CLIENTS + Q_CTL_COMMAND;
    bool fixed = recomp_load16(rt, entity + Q_CTL_FIX_ANGLE) != 0;
    float pitch = read_float(rt, entity + (fixed ? Q_CTL_MODEL_PITCH : Q_CTL_PITCH));
    float yaw = read_float(rt, entity + (fixed ? Q_CTL_MODEL_YAW : Q_CTL_YAW));
    uint32_t previous = recomp_load32(rt, command + Q_CTL_PREVIOUS);
    original(rt, ctx);
    if (!frame.active || live_entity(rt, true) != entity || !isfinite(pitch) || !isfinite(yaw) || !isfinite(frame.dx) ||
        !isfinite(frame.dy)) {
        recomp_mouse_clear(&mouse);
        return;
    }
    float next_yaw = (float)fmod(yaw - frame.dx * sensitivity, 360.0);
    if (next_yaw < 0)
        next_yaw += 360;
    float next_pitch =
        (float)fmax(Q_CTL_PITCH_MIN, fmin(from_bits(Q_CTL_PITCH_MAX_BITS), pitch + frame.dy * sensitivity * invert_y));
    write_float(rt, entity + Q_CTL_YAW, next_yaw);
    write_float(rt, entity + Q_CTL_PITCH, next_pitch);
    write_float(rt, command + Q_CTL_DELTA_YAW, (float)(-frame.dx * sensitivity));
    write_float(rt, command + Q_CTL_DELTA_PITCH, next_pitch - pitch);
    bool run = (recomp_load32(rt, Q_CTL_AUTORUN) != 0) != ((frame.actions & RECOMP_MOUSE_SPEED) != 0);
    write_float(rt, command + Q_CTL_FORWARD, (float)(frame.move_y * Q_CTL_FORWARD_SPEED * (run ? 2 : 1)));
    write_float(rt, command + Q_CTL_SIDE, (float)(frame.move_x * Q_CTL_SIDE_SPEED * (run ? 2 : 1)));
    write_float(rt, command + Q_CTL_UP, 0);
    uint32_t flags = run ? 0x20 : 0;
    if (frame.actions & RECOMP_MOUSE_ATTACK)
        flags |= 1;
    if (frame.actions & (RECOMP_MOUSE_JUMP | RECOMP_MOUSE_SECONDARY_ATTACK))
        flags |= 4;
    bool next = (frame.actions & RECOMP_MOUSE_NEXT_WEAPON) != 0;
    bool back = (frame.actions & (RECOMP_MOUSE_PREVIOUS_WEAPON | RECOMP_MOUSE_USE)) != 0;
    if (frame.wheel) {
        next = frame.wheel < 0;
        back = frame.wheel > 0;
        previous &= ~0x300u;
    }
    if (next)
        flags |= 0x100 | ((previous & 0x100) ? 0 : 8);
    if (back)
        flags |= 0x200 | ((previous & 0x200) ? 0 : 16);
    recomp_store32(rt, command + Q_CTL_FLAGS, flags);
    recomp_store32(rt, command + Q_CTL_PREVIOUS, flags);
    recomp_store32(rt, entity + Q_CTL_ENTITY_BUTTONS, flags & 0x1f);
}

void quake_frustum_hook(Runtime *rt, MipsContext *ctx, RecompFunction original) {
    bool world =
        (uint32_t)mips_reg_ra(ctx) == Q_CTL_FRUSTUM_RETURN && (uint32_t)mips_reg_a0(ctx) == Q_CTL_PROJECTION_MATRIX;
    original(rt, ctx);
    if (world) {
        for (unsigned i = 0; i < 16; i++)
            native_projection[i] = recomp_load32(rt, Q_CTL_PROJECTION_MATRIX + i * 4);
        projection_valid = true;
        matrix_scale = 1;
    }
}

static void projection(Runtime *rt, double scale) {
    if (!projection_valid || scale == matrix_scale)
        return;
    uint32_t matrix = Q_CTL_PROJECTION_MATRIX;
    for (unsigned i = 0; i < 16; i++)
        recomp_store32(rt, matrix + i * 4, native_projection[i]);
    if (scale != 1) {
        const unsigned diagonal[] = {0, 5};
        for (unsigned i = 0; i < 2; i++) {
            unsigned offset = diagonal[i] * 2;
            int32_t fixed = (int32_t)((int16_t)recomp_load16(rt, matrix + offset) * 65536.0 +
                                      recomp_load16(rt, matrix + 32 + offset));
            int32_t adjusted = (int32_t)(fixed / scale);
            recomp_store16(rt, matrix + offset, (uint16_t)((uint32_t)adjusted >> 16));
            recomp_store16(rt, matrix + 32 + offset, (uint16_t)adjusted);
        }
    }
    matrix_scale = scale;
}

void quake_render_hook(Runtime *rt, MipsContext *ctx, RecompFunction original) {
    bool previous = wide_render;
    wide_render = projection_valid && recomp_fov_enabled(&fov) && quake_single_player_view(rt) &&
                  recomp_load32(rt, Q_CTL_CURRENT_CLIENT) == Q_CTL_CLIENTS;
    projection(rt, wide_render ? tan(fov.horizontal * radians / 2) : 1);
    original(rt, ctx);
    wide_render = previous;
    // Keep the selected matrix in RAM: the RSP task reads it after this returns.
}

void quake_planes_hook(Runtime *rt, MipsContext *ctx, RecompFunction original) {
    if (!wide_render || (uint32_t)mips_reg_ra(ctx) != Q_CTL_PLANES_RETURN) {
        original(rt, ctx);
        return;
    }
    uint32_t saved[6];
    double view = tan(fov.horizontal * radians / 2);
    double horizontal = tan((fov.horizontal / 2 + 1) * radians);
    double vertical = fmax(1, tan(atan(view * from_bits(Q_CTL_TOP_BITS) / from_bits(Q_CTL_NEAR_BITS)) + radians));
    for (unsigned i = 0; i < 6; i++) {
        uint32_t address = (i < 3 ? Q_CTL_RIGHT : Q_CTL_UP_VECTOR) + (i % 3) * 4;
        saved[i] = recomp_load32(rt, address);
        write_float(rt, address, (float)(from_bits(saved[i]) / (i < 3 ? horizontal : vertical)));
    }
    // Original plane normals, distances, types and sign bits remain guest code.
    original(rt, ctx);
    for (unsigned i = 0; i < 6; i++)
        recomp_store32(rt, (i < 3 ? Q_CTL_RIGHT : Q_CTL_UP_VECTOR) + (i % 3) * 4, saved[i]);
}

/* Quake omits the first-person player model from the world draw. Fit a
 * standing body to the local server entity's origin and collision hull. */
static void quake_player_shadow(Runtime *rt, uint32_t entity, const RecompTorchCamera *camera,
                                RecompTorchLights *lights) {
    float x = read_float(rt, entity + 0x54), y = read_float(rt, entity + 0x58), z = read_float(rt, entity + 0x5c);
    float bottom = read_float(rt, entity + 0xa4), top = read_float(rt, entity + 0xb0);
    float width = read_float(rt, entity + 0xa8) - read_float(rt, entity + 0x9c), height = top - bottom;
    if (!(width > 0 && width < 100 && height > 0 && height < 150))
        return;
    /* The first-person weapon uses its own 0..255 viewport Z range. Its
     * fragments cannot be reconstructed using the world camera's depth. */
    uint32_t weapon_viewport = 0x8006c2e0;
    lights->player_min_depth =
        ((int16_t)recomp_load16(rt, weapon_viewport + 4) + (int16_t)recomp_load16(rt, weapon_viewport + 12)) / 1024.0f;
    float yaw = read_float(rt, entity + Q_CTL_MODEL_YAW) * radians;
    float foot = z + bottom, hip = foot + height * 0.46f;
    float waist[3] = {x, y, hip}, shoulder[3] = {x, y, foot + height * 0.75f};
    float head[3] = {x, y, z + top - height * 0.105f};
    recomp_torch_player_capsule(lights, camera, waist, shoulder, width * 0.31f);
    recomp_torch_player_capsule(lights, camera, head, head, height * 0.105f);
    for (int side = -1; side <= 1; side += 2) {
        float offset = side * width * 0.16f;
        float thigh[3] = {x - sinf(yaw) * offset, y + cosf(yaw) * offset, hip};
        float ankle[3] = {thigh[0], thigh[1], foot + width * 0.14f};
        recomp_torch_player_capsule(lights, camera, thigh, ankle, width * 0.15f);
    }
}

void quake_torch_lights(Runtime *rt, RecompTorchLights *lights) {
    /* 8004119c copies model, flags, frame and origin into up to 40 static entities.
     * The flame spawn functions at 800109a4..80010aec set flag 0x10. */
    uint32_t count = recomp_load32(rt, 0x8008a028);
    RecompTorchCamera camera;
    uint32_t player = live_entity(rt, false);
    if (!count || count > 40 || !player ||
        !recomp_torch_camera(rt, Q_CTL_PROJECTION_MATRIX, 0x800781a0, 0x8006c2d0, &camera, lights))
        return;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t ent = 0x8008a030 + i * 0x38;
        uint32_t model = recomp_load32(rt, ent + 0x18);
        if (!(recomp_load32(rt, ent + 0x24) & 0x10) || !valid(rt, model, 8) ||
            recomp_load32(rt, model) != 0x666c616d) // "flam"
            continue;
        uint32_t suffix = recomp_load32(rt, model + 4);
        bool wall_torch = (suffix >> 16) == 0x6500;   // "flame"
        if (!wall_torch && (suffix >> 8) != 0x653200) // "flame2"
            continue;
        bool large = !wall_torch && recomp_load32(rt, ent + 0x20) == 1;
        recomp_torch_add(lights, &camera, read_float(rt, ent), read_float(rt, ent + 4),
                         read_float(rt, ent + 8) + (wall_torch ? 16 : 10), large ? 160 : 112, 255, 143, 60);
    }
    if (lights->count)
        quake_player_shadow(rt, player, &camera, lights);
}
