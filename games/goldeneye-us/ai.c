#include "game.h"
#include "generated.h"
#include "goldeneye_ai_config.h"
#include "goldeneye_input.h"

#include <float.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

/* Replace shared combat decisions, while the original VM owns mission scripts.
 * Addresses, script pointers and field operands are checked by generate.py.
 * Guest helpers keep animation, weapons, navigation and collision authoritative.
 */
enum {
    ACT_INIT = 0,
    ACT_STAND = 1,
    ACT_KNEEL = 2,
    ACT_ANIM = 3,
    ACT_DIE = 4,
    ACT_DEAD = 5,
    ACT_ARGH = 6,
    ACT_PREARGH = 7,
    ACT_ATTACK = 8,
    ACT_ATTACKWALK = 9,
    ACT_PATROL = 14,
    ACT_GOPOS = 15
};

enum { CHR_INVINCIBLE = 0x10, CHR_NEAR_MISS = 4, CHR_SHOOT_GUARDS = 0x40, PROP_CHR = 3, ATTACK_BOND = 6 };

enum { DECISION_TICKS = 3, MEMORY_TICKS = 600, REPATH_TICKS = 30 };

enum { GUARD_TARGET = 0x4004, BLAST_TARGET = 0x2004, WANDER_TIMEOUT = 1800 };

enum { BLAST_DISTANCE = 300, PROP_OBJECT = 1, PROP_WEAPON = 4 };

enum { OBJ_SCENERY = 3, OBJ_COLLECTABLE = 8, OBJ_AMMO_CRATE = 20 };

enum { PROP_ENABLED = 4, OBJ_INVINCIBLE = 0x20000, OBJ_GUARD_DAMAGE_DISABLED = 0x4000, OBJ_DESTROYED = 0x80 };

enum { WANDER_SEARCH_LIMIT = 64, WANDER_GRAPH_LIMIT = 4096, WANDER_STUCK_TICKS = 180 };

typedef struct GuardBrain {
    uint32_t chr, model, decision, routed_at, route_stimulus, threat;
    uint32_t aim_ready, last_contact, strafe_player, turn_at, stride_tick, sight_check;
    int strafe_side;
    float lateral_speed;
    uint32_t cover_check, cover_until, cover_route, cover_search;
    float cover_x, cover_z;
    uint32_t next_blast_scan, blast_prop, blast_object, blast_model, blast_player;
    uint32_t noise_serial, random;
    uint32_t sound_serial, sound_tick, sound_tile, sound_position[3], routed_sound;
    uint32_t enemy, enemy_model, enemy_prop, enemy_tick, enemy_route_tick;
    uint32_t next_sneeze;
    uint32_t next_wander, wander_tick, wander_progress_tick, wander_position[3], wander_avoid;
    uint16_t number, enemy_number;
    bool decided, pursuing, scripted, sound_done, scientist_hostile, scientist_friendly, enemy_routed, roaming;
} GuardBrain;

typedef struct Noise {
    uint32_t serial, tick, tile, source;
    float position[3], radius;
} Noise;

static GuardBrain guards[512];
static Noise noises[16];
static Runtime *owner;
static uint32_t stage, clock_tick, noise_serial, firing_guard;
static uint32_t shot_prop, shot_bounds;
static bool positional_noise_scan;

static bool enabled(Runtime *rt) {
    const char *setting = getenv("RECOMP_GOLDENEYE_AI");
    return (!setting || strcmp(setting, "0")) && goldeneye_input_playable(rt);
}

static bool valid(Runtime *rt, uint32_t address, uint32_t size) {
    return address >= 0x80000000 && address < 0x80400000 && !(address & 3) &&
           (address & 0x1fffffff) + size <= rt->rdram_size;
}

static void synchronize(Runtime *rt) {
    uint32_t now = recomp_load32(rt, GE_AI_CLOCK), level = recomp_load32(rt, GE_AI_STAGE);
    if (owner != rt || stage != level || now < clock_tick) {
        memset(guards, 0, sizeof(guards));
        memset(noises, 0, sizeof(noises));
        noise_serial = 0;
        owner = rt;
        stage = level;
    }
    clock_tick = now;
}

static float load_float(Runtime *rt, uint32_t address) {
    uint32_t bits = recomp_load32(rt, address);
    float value;
    memcpy(&value, &bits, sizeof(value));
    return value;
}

static uint32_t float_bits(float value) {
    uint32_t bits;
    memcpy(&bits, &value, sizeof(bits));
    return bits;
}

static void store_float(Runtime *rt, uint32_t address, float value) {
    recomp_store32(rt, address, float_bits(value));
}

static uint32_t random_next(GuardBrain *g) {
    uint32_t value = g->random;
    if (!value)
        value = g->chr ^ g->model ^ ((uint32_t)g->number << 16) ^ UINT32_C(0x9e3779b9);
    value ^= value << 13;
    value ^= value >> 17;
    value ^= value << 5;
    return g->random = value;
}

static bool ordinary_list(uint32_t list) {
    return list == GE_AI_STANDARD_LIST || list == GE_AI_SIMPLE_LIST || list == GE_AI_DEAF_LIST;
}

static bool adapted_list(uint32_t list) {
    return ordinary_list(list) || list == GE_AI_ATTACK_LIST || list == GE_AI_CHASE_LIST ||
           list == GE_AI_PERSISTENT_LIST;
}

static bool shared_guard(Runtime *rt, const GuardBrain *g) {
    if (!g || g->scripted || g->scientist_friendly)
        return false;
    uint32_t list = recomp_load32(rt, g->chr + GE_AI_LIST);
    if (adapted_list(list))
        return true;
    uint16_t resume = recomp_load16(rt, g->chr + GE_AI_RETURN_LIST);
    return list == GE_AI_IDLE_LIST && (resume == 2 || resume == 5 || resume == 7);
}

static bool idle_guard(Runtime *rt, const GuardBrain *g) {
    if (!shared_guard(rt, g))
        return false;
    uint32_t list = recomp_load32(rt, g->chr + GE_AI_LIST);
    return ordinary_list(list) || list == GE_AI_IDLE_LIST;
}

static bool alive(Runtime *rt, uint32_t chr) {
    uint8_t current = recomp_load8(rt, chr + GE_AI_ACTION);
    return current != ACT_INIT && current != ACT_DIE && current != ACT_DEAD;
}

static bool noise_at(Runtime *rt, uint32_t position, uint32_t tile, float radius) {
    if (!valid(rt, position, 12) || !valid(rt, tile, 4))
        return false;
    synchronize(rt);
    Noise event = {.tick = clock_tick, .tile = tile, .source = firing_guard, .radius = radius};
    for (unsigned axis = 0; axis < 3; axis++) {
        event.position[axis] = load_float(rt, position + axis * 4);
        if (!isfinite(event.position[axis]))
            return false;
    }
    event.serial = ++noise_serial;
    noises[(event.serial - 1) % (sizeof(noises) / sizeof(noises[0]))] = event;
    return true;
}

static GuardBrain *brain(Runtime *rt, uint32_t chr) {
    if (!valid(rt, chr, GE_AI_WEAPONS + 8))
        return NULL;
    uint32_t model = recomp_load32(rt, chr + GE_AI_MODEL);
    uint32_t prop = recomp_load32(rt, chr + GE_AI_PROP);
    if (!valid(rt, model, 4) || !valid(rt, prop, 0x18) || recomp_load8(rt, prop + GE_AI_PROP_TYPE) != PROP_CHR)
        return NULL;
    synchronize(rt);
    uint32_t now = clock_tick;
    uint16_t number = recomp_load16(rt, chr + GE_AI_NUMBER);
    GuardBrain *empty = NULL;
    for (size_t i = 0; i < sizeof(guards) / sizeof(guards[0]); i++) {
        GuardBrain *g = &guards[i];
        if (g->chr == chr) {
            if (g->model != model || g->number != number)
                *g = (GuardBrain){.chr = chr, .model = model, .number = number};
            g->scripted |= (recomp_load32(rt, chr + GE_AI_FLAGS) & CHR_INVINCIBLE) != 0;
            if (recomp_load32(rt, chr + GE_AI_FLAGS) & CHR_NEAR_MISS)
                g->threat = now;
            return g;
        }
        if (!g->chr && !empty)
            empty = g;
    }
    /* Optional adaptation must leave the original available if the pool fills. */
    if (empty) {
        *empty = (GuardBrain){.chr = chr, .model = model, .number = number};
        empty->scripted = (recomp_load32(rt, chr + GE_AI_FLAGS) & CHR_INVINCIBLE) != 0;
        if (recomp_load32(rt, chr + GE_AI_FLAGS) & CHR_NEAR_MISS)
            empty->threat = now;
    }
    return empty;
}

static bool enemy_valid(Runtime *rt, const GuardBrain *g) {
    if (!g->enemy || !valid(rt, g->enemy, GE_AI_WEAPONS + 8) || !valid(rt, g->enemy_prop, GE_AI_PROP_TILE + 4) ||
        recomp_load32(rt, g->enemy + GE_AI_MODEL) != g->enemy_model ||
        recomp_load16(rt, g->enemy + GE_AI_NUMBER) != g->enemy_number ||
        recomp_load32(rt, g->enemy + GE_AI_PROP) != g->enemy_prop ||
        recomp_load32(rt, g->enemy_prop + GE_AI_PROP_DATA) != g->enemy ||
        recomp_load8(rt, g->enemy_prop + GE_AI_PROP_TYPE) != PROP_CHR || !alive(rt, g->enemy))
        return false;
    return shared_guard(rt, brain(rt, g->enemy));
}

static MipsContext invoke(Runtime *rt, const MipsContext *ctx, uint32_t target, uint32_t a0, uint32_t a1, uint32_t a2,
                          uint32_t a3) {
    /* Extra guest calls use the caller's o32 outgoing area and preserve its
     * registers, including the VM's live list/offset and floating-point state. */
    MipsContext call = *ctx;
    call.gpr[4] = mips_s32(a0);
    call.gpr[5] = mips_s32(a1);
    call.gpr[6] = mips_s32(a2);
    call.gpr[7] = mips_s32(a3);
    recomp_lookup(rt, target)(rt, &call);
    return call;
}

static bool action(Runtime *rt, const MipsContext *ctx, uint32_t target, uint32_t chr) {
    return (uint32_t)invoke(rt, ctx, target, chr, 1, 0, 0).gpr[2] != 0;
}

static void scientist_reaction(Runtime *rt, const MipsContext *ctx, GuardBrain *g) {
    if (g->scientist_hostile || g->scientist_friendly)
        return;
    uint8_t body = recomp_load8(rt, g->chr + GE_AI_BODY);
    if (body != GE_AI_SCIENTIST_FEMALE_BODY && body != GE_AI_SCIENTIST_MALE_BODY)
        return;
    uint32_t list = recomp_load32(rt, g->chr + GE_AI_LIST);
    /* Preserve Doak before and after his script assigns character number 79. */
    if (stage == GE_AI_FACILITY_STAGE &&
        (g->number == 79 || list == (uint32_t)invoke(rt, ctx, GE_AI_FIND_LIST, 0x425, 0, 0, 0).gpr[2])) {
        g->scientist_friendly = true;
        return;
    }
    if (list == GE_AI_DRAW_LIST) {
        g->scientist_hostile = true;
        return;
    }
    uint8_t current = recomp_load8(rt, g->chr + GE_AI_ACTION);
    if (current == ACT_INIT || current == ACT_DIE || current == ACT_DEAD || current == ACT_ARGH ||
        current == ACT_PREARGH)
        return;
    MipsContext call = invoke(rt, ctx, GE_AI_DISTANCE, g->chr, 0, 0, 0);
    float distance;
    memcpy(&distance, &call.fpr[0], sizeof(distance));
    if (!isfinite(distance) || distance < 0 || distance > 600 || !action(rt, ctx, GE_AI_CAN_SEE, g->chr))
        return;
    bool armed = (uint32_t)invoke(rt, ctx, GE_AI_ARMED_PROP, g->chr, 0, 0, 0).gpr[2] != 0 ||
                 (uint32_t)invoke(rt, ctx, GE_AI_ARMED_PROP, g->chr, 1, 0, 0).gpr[2] != 0;
    (void)action(rt, ctx, GE_AI_STOP, g->chr);
    g->sound_serial = 0;
    g->roaming = false;
    g->decided = g->pursuing = false;
    g->scientist_hostile = true;
    /* The checked shared list owns turning, drawing and giving the TT33.
     * An already armed scientist can enter the normal attack selector directly. */
    recomp_store32(rt, g->chr + GE_AI_LIST, armed ? GE_AI_ATTACK_LIST : GE_AI_DRAW_LIST);
    recomp_store16(rt, g->chr + GE_AI_OFFSET, 0);
    recomp_store16(rt, g->chr + GE_AI_RETURN_LIST, 2);
}

static void sound_destination(Runtime *rt, const GuardBrain *g) {
    /* Keep a private snapshot: native hearing and sight share LAST_POSITION. */
    for (unsigned axis = 0; axis < 3; axis++)
        recomp_store32(rt, g->chr + GE_AI_LAST_POSITION + axis * 4, g->sound_position[axis]);
    recomp_store32(rt, g->chr + GE_AI_TARGET_TILE, g->sound_tile);
}

static bool hear_noise(Runtime *rt, const MipsContext *ctx, GuardBrain *g) {
    float scale = load_float(rt, g->chr + GE_AI_HEARING);
    if (!isfinite(scale) || scale <= 0)
        return false;
    uint32_t prop = recomp_load32(rt, g->chr + GE_AI_PROP);
    const Noise *heard = NULL;
    for (size_t i = 0; i < sizeof(noises) / sizeof(noises[0]); i++) {
        const Noise *n = &noises[i];
        if (!n->serial || n->serial <= g->noise_serial || n->source == g->chr || clock_tick - n->tick > MEMORY_TICKS)
            continue;
        double distance = 0;
        for (unsigned axis = 0; axis < 3; axis++) {
            double delta = load_float(rt, prop + GE_AI_PROP_POSITION + axis * 4) - n->position[axis];
            distance += delta * delta;
        }
        double radius = n->radius * (double)scale;
        if (distance <= radius * radius && (!heard || n->serial > heard->serial))
            heard = n;
    }
    /* A guard must be in range when the event arrives, not walk into an old
     * sound later. A fresh event can interrupt idle activity immediately. */
    g->noise_serial = noise_serial;
    if (!heard)
        return false;
    memcpy(g->sound_position, heard->position, sizeof(g->sound_position));
    g->sound_serial = heard->serial;
    g->sound_tick = heard->tick;
    g->sound_tile = heard->tile;
    g->sound_done = false;
    /* Do not raise the legacy "heard Bond" flag: its scripts run to Bond's
     * current position, rather than to the coordinates of this sound. */
    sound_destination(rt, g);
    uint8_t current = recomp_load8(rt, g->chr + GE_AI_ACTION);
    if (g->roaming || current == ACT_STAND || current == ACT_ANIM || current == ACT_PATROL)
        (void)action(rt, ctx, GE_AI_STOP, g->chr);
    g->roaming = false;
    g->decided = false;
    g->pursuing = false;
    return true;
}

static bool idle_sneeze(Runtime *rt, const MipsContext *ctx, GuardBrain *g) {
    uint8_t current = recomp_load8(rt, g->chr + GE_AI_ACTION);
    if (current != ACT_STAND && current != ACT_ANIM)
        return false;
    if (!g->next_sneeze)
        g->next_sneeze = clock_tick + 240 + random_next(g) % 240;
    if ((int32_t)(clock_tick - g->next_sneeze) < 0 || !action(rt, ctx, GE_AI_READY, g->chr))
        return false;
    /* The animation helper takes six o32 arguments. Reserve a private outgoing
     * area below the live guest stack instead of overwriting caller locals. */
    MipsContext call = *ctx;
    uint32_t stack = (uint32_t)call.gpr[29] - 32;
    recomp_game_require(valid(rt, stack, 32), "invalid GoldenEye idle animation stack", stack);
    call.gpr[29] = mips_s32(stack);
    recomp_store32(rt, stack + 16, GE_AI_SNEEZE_FLAGS);
    recomp_store32(rt, stack + 20, GE_AI_SNEEZE_INTERPOLATION);
    call =
        invoke(rt, &call, GE_AI_PLAY_ANIMATION, g->chr, GE_AI_SNEEZE_ANIMATION, GE_AI_SNEEZE_START, GE_AI_SNEEZE_END);
    bool started = (uint32_t)call.gpr[2] != 0;
    g->next_sneeze = clock_tick + (started ? 600 + random_next(g) % 300 : 60);
    return started;
}

static bool wander_progress(Runtime *rt, GuardBrain *g) {
    uint32_t position = recomp_load32(rt, g->chr + GE_AI_PROP) + GE_AI_PROP_POSITION;
    double distance = 0;
    for (unsigned axis = 0; axis < 3; axis++) {
        float previous;
        memcpy(&previous, &g->wander_position[axis], sizeof(previous));
        double delta = load_float(rt, position + axis * 4) - previous;
        distance += delta * delta;
    }
    if (distance >= 400) {
        for (unsigned axis = 0; axis < 3; axis++)
            g->wander_position[axis] = recomp_load32(rt, position + axis * 4);
        g->wander_progress_tick = clock_tick;
    }
    return isfinite(distance) && clock_tick - g->wander_progress_tick < WANDER_STUCK_TICKS;
}

static void wander(Runtime *rt, const MipsContext *ctx, GuardBrain *g) {
    uint8_t current = recomp_load8(rt, g->chr + GE_AI_ACTION);
    if (!idle_guard(rt, g) || (current != ACT_STAND && current != ACT_ANIM))
        return; /* Existing patrols and other movement keep their assigned route. */
    if (!g->next_wander)
        g->next_wander = clock_tick + 60 + random_next(g) % 120;
    if ((int32_t)(clock_tick - g->next_wander) < 0 || !action(rt, ctx, GE_AI_READY, g->chr))
        return;
    g->next_wander = clock_tick + 60; /* Retry unavailable routes without a long idle pause. */
    uint32_t graph = recomp_load32(rt, GE_AI_WAYPOINTS), count = 0;
    /* The native table ends at a negative pad ID. Establish its bounds before
     * following any neighbour index; a malformed/oversized graph leaves the VM. */
    for (; count < WANDER_GRAPH_LIMIT; count++) {
        uint32_t waypoint = graph + count * GE_AI_WAYPOINT_SIZE;
        if (!valid(rt, waypoint, GE_AI_WAYPOINT_SIZE))
            return;
        if ((int32_t)recomp_load32(rt, waypoint + GE_AI_WAYPOINT_PAD) < 0)
            break;
    }
    if (!count || count == WANDER_GRAPH_LIMIT)
        return;
    uint32_t prop = recomp_load32(rt, g->chr + GE_AI_PROP);
    uint32_t tile = recomp_load32(rt, prop + GE_AI_PROP_TILE);
    if (!valid(rt, tile, 4))
        return;
    uint32_t nearest = (uint32_t)invoke(rt, ctx, GE_AI_NEAREST_WAYPOINT, prop + GE_AI_PROP_POSITION, tile, 0, 0).gpr[2];
    if (nearest < graph || nearest - graph >= count * GE_AI_WAYPOINT_SIZE || (nearest - graph) % GE_AI_WAYPOINT_SIZE)
        return;
    uint32_t queue[WANDER_SEARCH_LIMIT] = {nearest}, candidates[WANDER_SEARCH_LIMIT];
    unsigned queued = 1, available = 0;
    for (unsigned head = 0; head < queued; head++) {
        uint32_t waypoint = queue[head];
        int32_t pad = (int32_t)recomp_load32(rt, waypoint + GE_AI_WAYPOINT_PAD);
        if (pad < 0 || pad >= 9000)
            continue; /* Only ordinary map pads, never character-relative IDs. */
        MipsContext call = invoke(rt, ctx, GE_AI_PAD_DISTANCE, g->chr, (uint32_t)pad, 0, 0);
        float distance;
        memcpy(&distance, &call.fpr[0], sizeof(distance));
        if (!isfinite(distance) || distance > 1500)
            continue;
        if (distance >= 300 && waypoint != g->wander_avoid)
            candidates[available++] = waypoint;
        /* Search past a nearby waypoint instead of repeatedly rejecting the
         * quadrant selector's first result. The queue also breaks graph cycles. */
        uint32_t neighbours = recomp_load32(rt, waypoint + GE_AI_WAYPOINT_NEIGHBOURS);
        for (unsigned i = 0; i < WANDER_SEARCH_LIMIT && queued < WANDER_SEARCH_LIMIT; i++) {
            uint32_t entry = neighbours + i * 4;
            if (!valid(rt, entry, 4))
                break;
            int32_t index = (int32_t)recomp_load32(rt, entry);
            if (index < 0)
                break;
            if ((uint32_t)index >= count)
                continue;
            uint32_t next = graph + (uint32_t)index * GE_AI_WAYPOINT_SIZE;
            bool visited = false;
            for (unsigned j = 0; j < queued; j++)
                visited |= queue[j] == next;
            if (!visited)
                queue[queued++] = next;
        }
    }
    while (available) {
        unsigned index = random_next(g) % available;
        uint32_t waypoint = candidates[index];
        candidates[index] = candidates[--available];
        uint32_t pad = recomp_load32(rt, waypoint + GE_AI_WAYPOINT_PAD);
        if ((uint32_t)invoke(rt, ctx, GE_AI_WALK_TO_PAD, g->chr, (uint32_t)pad, 0, 0).gpr[2]) {
            g->roaming = true;
            g->wander_tick = g->wander_progress_tick = clock_tick;
            g->wander_avoid = waypoint;
            for (unsigned axis = 0; axis < 3; axis++)
                g->wander_position[axis] = recomp_load32(rt, prop + GE_AI_PROP_POSITION + axis * 4);
            g->decided = false;
            return;
        }
    }
}

static bool retaliate(Runtime *rt, const MipsContext *ctx, GuardBrain *g) {
    if (!g->enemy)
        return false;
    uint8_t current = recomp_load8(rt, g->chr + GE_AI_ACTION);
    if (!shared_guard(rt, g) || !alive(rt, g->chr) || !enemy_valid(rt, g) ||
        clock_tick - g->enemy_tick > MEMORY_TICKS) {
        if ((current == ACT_ATTACK && recomp_load32(rt, g->chr + GE_AI_ATTACK_TARGET_TYPE) == GUARD_TARGET) ||
            (current == ACT_GOPOS && g->enemy_routed))
            (void)action(rt, ctx, GE_AI_STOP, g->chr);
        g->enemy = 0;
        g->enemy_routed = g->decided = false;
        return false;
    }
    if (current == ACT_ARGH || current == ACT_PREARGH)
        return true; /* Let the original injury tick finish before returning fire. */
    if (current == ACT_ATTACK && (recomp_load32(rt, g->chr + GE_AI_ATTACK_TARGET_TYPE) != GUARD_TARGET ||
                                  recomp_load32(rt, g->chr + GE_AI_ATTACK_ENTITY) != g->enemy_prop)) {
        (void)action(rt, ctx, GE_AI_STOP, g->chr);
        current = recomp_load8(rt, g->chr + GE_AI_ACTION);
    }
    if (current != ACT_GOPOS && !action(rt, ctx, GE_AI_READY, g->chr))
        return true;
    if (g->decided && clock_tick - g->decision < DECISION_TICKS)
        return true;
    g->decision = clock_tick;
    g->decided = true;
    uint32_t self = recomp_load32(rt, g->chr + GE_AI_PROP);
    uint32_t tile = recomp_load32(rt, g->enemy_prop + GE_AI_PROP_TILE);
    double distance = 0;
    for (unsigned axis = 0; axis < 3; axis++) {
        double delta = load_float(rt, g->enemy_prop + GE_AI_PROP_POSITION + axis * 4) -
                       load_float(rt, self + GE_AI_PROP_POSITION + axis * 4);
        distance += delta * delta;
    }
    if (!isfinite(distance) || !valid(rt, tile, 4))
        return true;
    bool clear = (uint32_t)invoke(rt, ctx, GE_AI_VISIBLE_POSITION, g->chr, g->enemy_prop + GE_AI_PROP_POSITION, tile, 0)
                     .gpr[2] != 0;
    if (clear || recomp_load32(rt, GE_AI_LAST_HIT_PROP) == g->enemy_prop) {
        g->enemy_tick = clock_tick;
        if (distance <= 9000000) {
            g->enemy_routed = false;
            (void)invoke(rt, ctx, GE_AI_STAND_FIRE, g->chr, GUARD_TARGET, g->enemy_prop, 0);
            return true;
        }
    }
    if (g->enemy_routed && clock_tick - g->enemy_route_tick < REPATH_TICKS)
        return true;
    g->enemy_routed = true;
    g->enemy_route_tick = clock_tick;
    (void)invoke(rt, ctx, GE_AI_NAVIGATE, g->chr, g->enemy_prop + GE_AI_PROP_POSITION, tile, 2);
    return true;
}

static bool target_explosive(Runtime *rt, const MipsContext *ctx, GuardBrain *g);

static bool start_strafe(Runtime *rt, const MipsContext *ctx, GuardBrain *g) {
    if (!shared_guard(rt, g) || g->enemy ||
        (!(uint32_t)invoke(rt, ctx, GE_AI_ARMED_PROP, g->chr, 0, 0, 0).gpr[2] &&
         !(uint32_t)invoke(rt, ctx, GE_AI_ARMED_PROP, g->chr, 1, 0, 0).gpr[2]))
        return false;
    uint32_t player = (uint32_t)invoke(rt, ctx, GE_AI_PLAYER_PROP, 0, 0, 0, 0).gpr[2];
    if (!valid(rt, player, GE_AI_PROP_TILE + 4))
        return false;
    (void)invoke(rt, ctx, GE_AI_BEGIN_ARMED_WALK, g->chr, 0, 0, 0);
    g->strafe_player = player;
    g->strafe_side = (random_next(g) & 1) ? 1 : -1;
    g->turn_at = clock_tick + 40 + random_next(g) % 58;
    g->stride_tick = g->sight_check = clock_tick;
    g->lateral_speed = 0;
    return true;
}

static bool tick_strafe(Runtime *rt, const MipsContext *ctx, GuardBrain *g) {
    if (!g->strafe_player)
        return false;
    if (recomp_load8(rt, g->chr + GE_AI_ACTION) != ACT_ATTACKWALK || !shared_guard(rt, g) || g->enemy) {
        g->strafe_player = 0;
        return false;
    }
    if ((int32_t)(clock_tick - g->sight_check) >= 0) {
        g->sight_check = clock_tick + 8;
        if (!action(rt, ctx, GE_AI_CAN_SEE, g->chr)) {
            (void)action(rt, ctx, GE_AI_STOP, g->chr);
            g->strafe_player = 0;
            return false;
        }
        g->last_contact = clock_tick;
        if (target_explosive(rt, ctx, g)) {
            g->strafe_player = 0;
            return true;
        }
    }
    if ((int32_t)(clock_tick - g->turn_at) >= 0) {
        g->strafe_side = -g->strafe_side;
        g->turn_at = clock_tick + 40 + random_next(g) % 58;
    }
    return true;
}

void goldeneye_ai_walk_heading_hook(Runtime *rt, MipsContext *ctx, RecompFunction original) {
    uint32_t chr = (uint32_t)mips_reg_a0(ctx), target = (uint32_t)mips_reg_a1(ctx);
    GuardBrain *g = (uint32_t)mips_reg_ra(ctx) == GE_AI_WALK_HEADING_RETURN && enabled(rt) ? brain(rt, chr) : NULL;
    if (!g || !g->strafe_player || target != g->strafe_player + GE_AI_PROP_POSITION || !shared_guard(rt, g)) {
        original(rt, ctx);
        return;
    }
    /* Turn the hips about 21 degrees into the stride. The animation's torso
     * controller still aims at Bond and the weapon fires from the posed muzzle. */
    uint32_t pos = recomp_load32(rt, chr + GE_AI_PROP) + GE_AI_PROP_POSITION;
    float x = load_float(rt, target), z = load_float(rt, target + 8);
    float bias = g->lateral_speed * 0.38f;
    uint64_t saved_sp = ctx->gpr[29];
    uint32_t sp = (uint32_t)saved_sp - 32;
    recomp_game_require(valid(rt, sp, 32), "invalid GoldenEye stride heading stack", sp);
    ctx->gpr[29] = mips_s32(sp);
    store_float(rt, sp + 16, x + bias * (z - load_float(rt, pos + 8)));
    recomp_store32(rt, sp + 20, recomp_load32(rt, target + 4));
    store_float(rt, sp + 24, z - bias * (x - load_float(rt, pos)));
    mips_reg_a1(ctx) = mips_s32(sp + 16);
    original(rt, ctx);
    ctx->gpr[29] = saved_sp;
}

void goldeneye_ai_stride_hook(Runtime *rt, MipsContext *ctx, RecompFunction original) {
    uint32_t chr = (uint32_t)mips_reg_a0(ctx);
    GuardBrain *g = (uint32_t)mips_reg_ra(ctx) == GE_AI_STRIDE_RETURN && enabled(rt) &&
                            recomp_load8(rt, chr + GE_AI_ACTION) == ACT_ATTACKWALK
                        ? brain(rt, chr)
                        : NULL;
    if (!g || !g->strafe_player || !shared_guard(rt, g)) {
        original(rt, ctx);
        return;
    }
    uint32_t src = (uint32_t)mips_reg_a2(ctx), dst = (uint32_t)mips_reg_a3(ctx);
    float x = load_float(rt, src), z = load_float(rt, src + 8);
    float dx = load_float(rt, g->strafe_player + GE_AI_PROP_POSITION) - x;
    float dz = load_float(rt, g->strafe_player + GE_AI_PROP_POSITION + 8) - z;
    float range = hypotf(dx, dz);
    float stride = hypotf(load_float(rt, dst) - x, load_float(rt, dst + 8) - z);
    /* Keep the gait's stride length and vertical motion. The armed walk owns
     * facing, upper-body aim and weapon timing. Only its ground direction changes. */
    if (range > 1 && stride > 0 && stride < 150) {
        float ramp = fminf(1, (clock_tick - g->stride_tick) / 9.0f);
        g->lateral_speed += fminf(ramp, fmaxf(-ramp, g->strafe_side - g->lateral_speed));
        float side = stride * g->lateral_speed / range;
        float approach = stride * fminf(0.25f, fmaxf(-0.3f, (range - 1000) / 1000)) / range;
        store_float(rt, dst, x + dz * side + dx * approach);
        store_float(rt, dst + 8, z - dx * side + dz * approach);
    }
    g->stride_tick = clock_tick;
    original(rt, ctx);
    if (!(uint32_t)mips_reg_v0(ctx) && (int32_t)(g->turn_at - clock_tick) > 24)
        g->turn_at = clock_tick;
}

typedef struct CoverPoint {
    float x, y, z;
    uint32_t tile;
} CoverPoint;

static float floor_height(Runtime *rt, const MipsContext *ctx, uint32_t tile, float x, float z) {
    MipsContext call = invoke(rt, ctx, GE_AI_GROUND_Y, tile, float_bits(x), float_bits(z), 0);
    float height;
    memcpy(&height, &call.fpr[0], sizeof(height));
    return height;
}

static CoverPoint prop_floor(Runtime *rt, const MipsContext *ctx, uint32_t prop) {
    CoverPoint p = {.tile = recomp_load32(rt, prop + GE_AI_PROP_TILE),
                    .x = load_float(rt, prop + GE_AI_PROP_POSITION),
                    .z = load_float(rt, prop + GE_AI_PROP_POSITION + 8)};
    if (p.tile)
        p.y = floor_height(rt, ctx, p.tile, p.x, p.z);
    return p;
}

static void put_point(Runtime *rt, uint32_t dest, CoverPoint p) {
    store_float(rt, dest, p.x);
    store_float(rt, dest + 4, p.y);
    store_float(rt, dest + 8, p.z);
}

/* Test absolute heights from Bond's firing position to a kneeling guard.
 * Omit actors from the collision mask so another guard cannot count as cover. */
static bool cover_ray_blocked(Runtime *rt, const MipsContext *ctx, CoverPoint bond, CoverPoint point) {
    uint32_t sp = (uint32_t)ctx->gpr[29], tile = sp + 48;
    recomp_store32(rt, tile, bond.tile);
    store_float(rt, sp + 16, point.z);
    recomp_store32(rt, sp + 20, 0x13); /* scenery, doors and path blockers */
    store_float(rt, sp + 24, bond.y + 145);
    store_float(rt, sp + 28, bond.y + 145);
    store_float(rt, sp + 32, point.y + 100);
    store_float(rt, sp + 36, point.y + 100);
    return !(uint32_t)invoke(rt, ctx, GE_AI_LINE_TEST, tile, float_bits(bond.x), float_bits(bond.z),
                             float_bits(point.x))
                .gpr[2];
}

static bool shielded(Runtime *rt, const MipsContext *ctx, CoverPoint bond, CoverPoint point) {
    if (!cover_ray_blocked(rt, ctx, bond, point))
        return false;
    float dx = point.x - bond.x, dz = point.z - bond.z, range = hypotf(dx, dz);
    if (range < 1)
        return false;
    /* A corner that hides only the guard's centre leaves a shoulder exposed. */
    dx *= 18 / range;
    dz *= 18 / range;
    point.x += dz;
    point.z -= dx;
    if (!cover_ray_blocked(rt, ctx, bond, point))
        return false;
    point.x -= 2 * dz;
    point.z += 2 * dx;
    return cover_ray_blocked(rt, ctx, bond, point);
}

static bool try_cover(Runtime *rt, const MipsContext *ctx, GuardBrain *g, CoverPoint from, CoverPoint bond,
                      CoverPoint point) {
    uint32_t sp = (uint32_t)ctx->gpr[29], pos = sp + 56, tile = sp + 48;
    point.y = from.y + 100;
    put_point(rt, pos, point);
    point.tile = (uint32_t)invoke(rt, ctx, GE_AI_FLOOR_TILE, pos, 0, pos + 4, 0).gpr[2];
    point.y = load_float(rt, pos + 4);
    if (!point.tile || fabsf(from.y - point.y) > 90 || !shielded(rt, ctx, bond, point) ||
        !(uint32_t)invoke(rt, ctx, GE_AI_OUTSIDE_PROPS, pos, point.tile, 0, 0).gpr[2])
        return false;
    /* Reject the inside of a crate and positions too narrow to stand in. */
    recomp_store32(rt, tile, point.tile);
    recomp_store32(rt, sp + 16, 0x1f);
    store_float(rt, sp + 20, 160);
    store_float(rt, sp + 24, 20);
    if ((int32_t)invoke(rt, ctx, GE_AI_TEST_VOLUME, tile, float_bits(point.x), float_bits(point.z), float_bits(25))
            .gpr[2] >= 0)
        return false;
    if (!(uint32_t)invoke(rt, ctx, GE_AI_NAVIGATE, g->chr, pos, point.tile, 2).gpr[2])
        return false;
    g->cover_x = point.x;
    g->cover_z = point.z;
    return true;
}

static bool find_cover(Runtime *rt, const MipsContext *ctx, GuardBrain *g, CoverPoint from, CoverPoint bond) {
    /* Check the far side of nearby solid props first. Use their world-space
     * polygons so a long or rotated crate gets a destination beyond its edge. */
    uint32_t prop = (uint32_t)invoke(rt, ctx, GE_AI_ACTIVE_PROP_TAIL, 0, 0, 0, 0).gpr[2];
    CoverPoint nearest = {0};
    float best = 800 * 800;
    for (unsigned i = 0; i < 1024 && valid(rt, prop, GE_AI_PROP_PREV + 4);
         i++, prop = recomp_load32(rt, prop + GE_AI_PROP_PREV)) {
        if (recomp_load8(rt, prop + GE_AI_PROP_TYPE) != PROP_OBJECT ||
            !(recomp_load8(rt, prop + GE_AI_PROP_FLAGS) & PROP_ENABLED))
            continue;
        uint32_t obj = recomp_load32(rt, prop + GE_AI_PROP_DATA);
        if (!valid(rt, obj, GE_AI_OBJECT_COLLISION + 4))
            continue;
        uint32_t bounds = recomp_load32(rt, obj + GE_AI_OBJECT_COLLISION);
        if (!valid(rt, bounds, GE_AI_BOUND_BOTTOM + 4) || load_float(rt, bounds + GE_AI_BOUND_TOP) < from.y + 100)
            continue;
        unsigned n = recomp_load32(rt, bounds + GE_AI_BOUND_EDGES);
        if (n < 3 || n > 8)
            continue;
        float x = load_float(rt, prop + GE_AI_PROP_POSITION), z = load_float(rt, prop + GE_AI_PROP_POSITION + 8);
        float dx = x - bond.x, dz = z - bond.z, range = hypotf(dx, dz);
        if (range < 1 || hypotf(x - from.x, z - from.z) > 850)
            continue;
        dx /= range;
        dz /= range;
        float edge = 0;
        for (unsigned j = 0; j < n; j++) {
            uint32_t v = bounds + GE_AI_BOUND_POLYGON + j * 8;
            edge = fmaxf(edge, (load_float(rt, v) - x) * dx + (load_float(rt, v + 4) - z) * dz);
        }
        CoverPoint p = {.x = x + (edge + 48) * dx, .z = z + (edge + 48) * dz};
        float d = (p.x - from.x) * (p.x - from.x) + (p.z - from.z) * (p.z - from.z);
        if (d < best) {
            best = d;
            nearest = p;
        }
    }
    if (best < 800 * 800 && try_cover(rt, ctx, g, from, bond, nearest))
        return true;
    /* Map walls have no prop. Search nearby floor around corners, shortest
     * sprint first, and let the game's route planner reject disconnected tiles. */
    float angle = atan2f(from.z - bond.z, from.x - bond.x);
    for (unsigned ring = 1; ring <= 3; ring++)
        for (unsigned i = 0; i < 12; i++) {
            float a = angle + i * 0.52359878f;
            CoverPoint p = {.x = from.x + ring * 200 * cosf(a), .z = from.z + ring * 200 * sinf(a)};
            if (try_cover(rt, ctx, g, from, bond, p))
                return true;
        }
    return false;
}

static bool wounded_cover(Runtime *rt, const MipsContext *ctx, GuardBrain *g) {
    if (!g->threat && !g->cover_route && !g->cover_until)
        return false;
    uint8_t current = recomp_load8(rt, g->chr + GE_AI_ACTION);
    float limit = load_float(rt, g->chr + GE_AI_MAX_DAMAGE), damage = load_float(rt, g->chr + GE_AI_DAMAGE);
    if (!shared_guard(rt, g) || !alive(rt, g->chr) || !(limit > 0 && damage >= limit * (2.0f / 3) && damage < limit)) {
        g->cover_route = g->cover_until = 0;
        return false;
    }
    if (current == ACT_ARGH || current == ACT_PREARGH) {
        if (g->threat)
            g->threat = clock_tick;
        g->cover_route = g->cover_until = 0;
        return false;
    }
    bool threatened = g->threat && clock_tick - g->threat < 150;
    if (!threatened && !g->cover_route && !g->cover_until)
        return false;
    if (g->cover_until && !threatened && (int32_t)(clock_tick - g->cover_until) >= 0) {
        g->cover_until = 0;
        return false;
    }
    if ((int32_t)(clock_tick - g->cover_check) < 0)
        return g->cover_route || g->cover_until;
    g->cover_check = clock_tick + 12;
    uint32_t player = (uint32_t)invoke(rt, ctx, GE_AI_PLAYER_PROP, 0, 0, 0, 0).gpr[2];
    if (!valid(rt, player, GE_AI_PROP_TILE + 4))
        return false;
    MipsContext call = *ctx;
    uint32_t sp = (uint32_t)call.gpr[29] - 80;
    recomp_game_require(valid(rt, sp, 80), "invalid GoldenEye cover query stack", sp);
    call.gpr[29] = mips_s32(sp);
    CoverPoint bond = prop_floor(rt, &call, player),
               from = prop_floor(rt, &call, recomp_load32(rt, g->chr + GE_AI_PROP));
    if (!from.tile || !bond.tile)
        return false;
    bool running = g->cover_route && current == ACT_GOPOS && (int32_t)(clock_tick - g->cover_route) < 0;
    if (running && hypotf(from.x - g->cover_x, from.z - g->cover_z) > 65)
        return true;
    if (shielded(rt, &call, bond, from)) {
        if (!g->cover_until || current != ACT_KNEEL)
            (void)invoke(rt, &call, GE_AI_KNEEL, g->chr, 0, 0, 0);
        if (!g->cover_until || threatened)
            g->cover_until = clock_tick + 60 + random_next(g) % 45;
        g->strafe_player = g->cover_route = g->blast_prop = 0;
        g->decided = g->roaming = g->pursuing = false;
        return true;
    }
    if (g->cover_until) /* Bond flanked the hiding place. */
        g->threat = clock_tick;
    g->cover_until = 0;
    if (running)
        return true;
    g->cover_route = 0;
    if ((int32_t)(clock_tick - g->cover_search) < 0)
        return false;
    g->cover_search = clock_tick + 45 + random_next(g) % 16;
    if (!find_cover(rt, &call, g, from, bond))
        return false;
    g->cover_route = clock_tick + 210;
    g->strafe_player = g->blast_prop = 0;
    g->decided = g->roaming = g->pursuing = false;
    return true;
}

static float prop_distance_squared(Runtime *rt, uint32_t a, uint32_t b) {
    float distance = 0.0f;
    for (unsigned axis = 0; axis < 3; axis++) {
        uint32_t offset = GE_AI_PROP_POSITION + axis * 4;
        float delta = load_float(rt, a + offset) - load_float(rt, b + offset);
        distance += delta * delta;
    }
    return distance;
}

static uint32_t explosive_object(Runtime *rt, uint32_t prop) {
    static const uint32_t models[] = {GE_AI_BLAST_MODELS_0, GE_AI_BLAST_MODELS_1, GE_AI_BLAST_MODELS_2,
                                      GE_AI_BLAST_MODELS_3};
    if (!valid(rt, prop, GE_AI_PROP_PREV + 4) || !(recomp_load8(rt, prop + GE_AI_PROP_FLAGS) & PROP_ENABLED) ||
        recomp_load32(rt, prop + GE_AI_PROP_PARENT) || !valid(rt, recomp_load32(rt, prop + GE_AI_PROP_TILE), 4))
        return 0;
    uint8_t type = recomp_load8(rt, prop + GE_AI_PROP_TYPE);
    if (type != PROP_OBJECT && type != PROP_WEAPON)
        return 0;
    uint32_t obj = recomp_load32(rt, prop + GE_AI_PROP_DATA);
    if (!valid(rt, obj, GE_AI_WEAPON_TIMER + 2) || recomp_load32(rt, obj + GE_AI_OBJECT_PROP) != prop ||
        !valid(rt, recomp_load32(rt, obj + GE_AI_OBJECT_MODEL), 4) ||
        (recomp_load32(rt, obj + GE_AI_OBJECT_FLAGS) & OBJ_INVINCIBLE) ||
        (recomp_load32(rt, obj + GE_AI_OBJECT_FLAGS2) & OBJ_GUARD_DAMAGE_DISABLED) ||
        (recomp_load8(rt, obj + GE_AI_OBJECT_STATE) & OBJ_DESTROYED))
        return 0;
    uint8_t kind = recomp_load8(rt, obj + GE_AI_OBJECT_TYPE);
    if (kind == OBJ_COLLECTABLE && type == PROP_WEAPON) {
        /* These collectables have a native shot-to-detonate timer branch. */
        uint8_t item = recomp_load8(rt, obj + GE_AI_WEAPON_NUMBER);
        bool armed = (item >= 0x1a && item <= 0x1d) || item == 0x21 || item == 0x22 || item == 0x56 || item == 0x57;
        return armed && recomp_load16(rt, obj + GE_AI_WEAPON_TIMER) != 0 ? obj : 0;
    }
    uint16_t model = recomp_load16(rt, obj + GE_AI_OBJECT_MODEL_ID);
    if (type == PROP_OBJECT && (kind == OBJ_SCENERY || kind == OBJ_AMMO_CRATE) && model < 128 &&
        (models[model / 32] & (UINT32_C(1) << (model % 32))))
        return obj;
    return 0;
}

static bool blast_target_valid(Runtime *rt, const GuardBrain *g, uint32_t prop) {
    return prop && prop == g->blast_prop && explosive_object(rt, prop) == g->blast_object &&
           recomp_load32(rt, g->blast_object + GE_AI_OBJECT_MODEL) == g->blast_model &&
           valid(rt, g->blast_player, GE_AI_PROP_TILE + 4) &&
           prop_distance_squared(rt, prop, g->blast_player) <= BLAST_DISTANCE * BLAST_DISTANCE;
}

static bool assigned_target_valid(Runtime *rt, const GuardBrain *g, uint32_t target, uint32_t prop) {
    if (target == BLAST_TARGET)
        return blast_target_valid(rt, g, prop);
    return prop == g->enemy_prop && enemy_valid(rt, g);
}

static bool needs_shot_bounds(Runtime *rt, uint32_t prop, uint32_t obj) {
    return recomp_load8(rt, prop + GE_AI_PROP_TYPE) == PROP_WEAPON || !recomp_load32(rt, obj + GE_AI_OBJECT_COLLISION);
}

static bool target_explosive(Runtime *rt, const MipsContext *ctx, GuardBrain *g) {
    if ((int32_t)(clock_tick - g->next_blast_scan) < 0 || !shared_guard(rt, g))
        return false;
    g->next_blast_scan = clock_tick + 30;
    uint32_t player = (uint32_t)invoke(rt, ctx, GE_AI_PLAYER_PROP, 0, 0, 0, 0).gpr[2];
    if (!valid(rt, player, GE_AI_PROP_TILE + 4))
        return false;
    uint32_t prop = (uint32_t)invoke(rt, ctx, GE_AI_ACTIVE_PROP_TAIL, 0, 0, 0, 0).gpr[2];
    uint32_t best = 0, object = 0;
    float nearest = BLAST_DISTANCE * BLAST_DISTANCE;
    for (unsigned i = 0; i < 1024 && valid(rt, prop, GE_AI_PROP_PREV + 4);
         i++, prop = recomp_load32(rt, prop + GE_AI_PROP_PREV)) {
        float distance = prop_distance_squared(rt, prop, player);
        if (!(distance <= nearest))
            continue;
        uint32_t obj = explosive_object(rt, prop);
        if (!obj ||
            (recomp_load8(rt, prop + GE_AI_PROP_TYPE) == PROP_OBJECT && !action(rt, ctx, GE_AI_OBJECT_MORTAL, obj)))
            continue;
        if (needs_shot_bounds(rt, prop, obj) && !(uint32_t)invoke(rt, ctx, GE_AI_OBJECT_BBOX, obj, 0, 0, 0).gpr[2])
            continue;
        uint32_t tile = recomp_load32(rt, prop + GE_AI_PROP_TILE);
        bool clear =
            (uint32_t)invoke(rt, ctx, GE_AI_VISIBLE_POSITION, g->chr, prop + GE_AI_PROP_POSITION, tile, 0).gpr[2] != 0;
        if (clear || recomp_load32(rt, GE_AI_LAST_HIT_PROP) == prop) {
            nearest = distance;
            best = prop;
            object = obj;
        }
    }
    if (!best)
        return false;
    g->blast_player = player;
    g->blast_prop = best;
    g->blast_object = object;
    g->blast_model = recomp_load32(rt, object + GE_AI_OBJECT_MODEL);
    if ((uint32_t)invoke(rt, ctx, GE_AI_STAND_FIRE, g->chr, BLAST_TARGET, best, 0).gpr[2])
        return true;
    g->blast_prop = 0;
    return false;
}

/* False means the last known position was reached, expired or is unreachable.
 * Decisions use the 60 Hz simulation clock, independently of presentation FPS. */
static bool combat(Runtime *rt, const MipsContext *ctx, GuardBrain *g) {
    uint32_t chr = g->chr, now = clock_tick;
    uint8_t current = recomp_load8(rt, chr + GE_AI_ACTION);
    if (current != ACT_GOPOS && !action(rt, ctx, GE_AI_READY, chr))
        return true; /* Finish firing, injuries and animation transitions. */
    if (g->decided && now - g->decision < DECISION_TICKS)
        return true;
    g->decision = now;
    g->decided = true;

    if (action(rt, ctx, GE_AI_CAN_SEE, chr)) {
        (void)invoke(rt, ctx, GE_AI_REMEMBER, chr, 0, 0, 0);
        g->sound_serial = 0; /* Actual sight can replace an audible clue. */
        g->pursuing = false;
        MipsContext call = invoke(rt, ctx, GE_AI_DISTANCE, chr, 0, 0, 0);
        float distance;
        memcpy(&distance, &call.fpr[0], sizeof(distance));
        recomp_game_require(isfinite(distance) && distance >= 0, "invalid GoldenEye combat distance", chr);
        if (distance <= 3000) {
            if (!g->last_contact || now - g->last_contact > 75)
                g->aim_ready = now + 9 + random_next(g) % 13;
            g->last_contact = now;
            if ((int32_t)(now - g->aim_ready) < 0)
                return true;
            if (target_explosive(rt, ctx, g))
                return true;
            if (distance >= 440 && distance <= 2000 && start_strafe(rt, ctx, g))
                return true;
            if (distance > 1100 && action(rt, ctx, GE_AI_RUN_FIRE, chr))
                return true;
            if (distance > 1100 && action(rt, ctx, GE_AI_WALK_FIRE, chr))
                return true;
            if (distance > 600 && g->number % 3 == 0 && action(rt, ctx, GE_AI_KNEEL_FIRE, chr))
                return true;
            return action(rt, ctx, GE_AI_STAND_FIRE, chr);
        }
    }

    bool sound = g->sound_serial != 0;
    if (sound && g->sound_done)
        return false; /* Wait here for another sound or a visible target. */
    uint32_t seen = recomp_load32(rt, chr + GE_AI_LAST_SEEN);
    uint32_t heard = recomp_load32(rt, chr + GE_AI_LAST_HEARD);
    uint32_t stimulus = sound ? g->sound_tick : (seen > heard ? seen : heard);
    uint32_t tile = sound ? g->sound_tile : recomp_load32(rt, chr + GE_AI_TARGET_TILE);
    if ((!sound && !stimulus) || now - stimulus > MEMORY_TICKS || !valid(rt, tile, 4)) {
        g->pursuing = false;
        return false;
    }
    bool same_route = sound ? g->routed_sound == g->sound_serial : (!g->routed_sound && g->route_stimulus == stimulus);
    if (current == ACT_GOPOS && (same_route || now - g->routed_at < REPATH_TICKS))
        return true; /* Keep the route instead of restarting it every tick. */
    if (g->pursuing && same_route) {
        if (sound) {
            g->sound_done = true;
            g->pursuing = false;
        }
        return false;
    }
    if (sound)
        sound_destination(rt, g);
    g->pursuing = true;
    g->route_stimulus = stimulus;
    g->routed_sound = sound ? g->sound_serial : 0;
    g->routed_at = now;
    bool running = (uint32_t)invoke(rt, ctx, GE_AI_NAVIGATE, chr, chr + GE_AI_LAST_POSITION, tile, 2).gpr[2] != 0;
    if (sound && !running) {
        g->sound_done = true;
        g->pursuing = false;
    }
    return running;
}

static uint32_t return_list(Runtime *rt, const MipsContext *ctx, uint32_t chr) {
    int32_t id = (int16_t)recomp_load16(rt, chr + GE_AI_RETURN_LIST);
    if (id < 0 || id == ATTACK_BOND || id == 8 || id == 13)
        return 0; /* Leave unusual/self-returning scripts with the original VM. */
    return (uint32_t)invoke(rt, ctx, GE_AI_FIND_LIST, (uint32_t)id, 0, 0, 0).gpr[2];
}

void goldeneye_ai_hook(Runtime *rt, MipsContext *ctx, RecompFunction original) {
    uint32_t chr = (uint32_t)mips_reg_a0(ctx);
    GuardBrain *g = enabled(rt) && (uint32_t)mips_reg_a1(ctx) == PROP_CHR ? brain(rt, chr) : NULL;
    if (g && !g->scripted) {
        if (g->blast_prop && recomp_load8(rt, chr + GE_AI_ACTION) == ACT_ATTACK &&
            (recomp_load32(rt, chr + GE_AI_ATTACK_TARGET_TYPE) & (GUARD_TARGET | BLAST_TARGET)) == BLAST_TARGET &&
            !blast_target_valid(rt, g, recomp_load32(rt, chr + GE_AI_ATTACK_ENTITY))) {
            (void)action(rt, ctx, GE_AI_STOP, chr);
            g->blast_prop = 0;
            g->decided = false;
        }
        if (wounded_cover(rt, ctx, g) || tick_strafe(rt, ctx, g))
            return;
        if (g->last_contact && g->aim_ready && shared_guard(rt, g) && !g->enemy) {
            if ((int32_t)(clock_tick - g->aim_ready) < 0)
                return;
            g->aim_ready = 0;
            if (combat(rt, ctx, g))
                return;
        }
        if (retaliate(rt, ctx, g))
            return;
        scientist_reaction(rt, ctx, g);
        uint32_t list = recomp_load32(rt, chr + GE_AI_LIST);
        if (shared_guard(rt, g))
            (void)hear_noise(rt, ctx, g);
        else {
            g->noise_serial = noise_serial;
            if (g->sound_serial) {
                g->sound_serial = 0;
                g->pursuing = false; /* Hand mission-owned movement back intact. */
            }
        }
        if (g->sound_serial && clock_tick - g->sound_tick > MEMORY_TICKS) {
            if (g->pursuing && g->routed_sound == g->sound_serial && recomp_load8(rt, chr + GE_AI_ACTION) == ACT_GOPOS)
                (void)action(rt, ctx, GE_AI_STOP, chr);
            g->sound_serial = 0;
            g->pursuing = false;
            g->decided = false;
        }
        uint8_t current = recomp_load8(rt, chr + GE_AI_ACTION);
        uint32_t seen = recomp_load32(rt, chr + GE_AI_LAST_SEEN);
        uint32_t heard = recomp_load32(rt, chr + GE_AI_LAST_HEARD);
        bool investigating = g->sound_serial || (heard && clock_tick - heard <= MEMORY_TICKS) || g->pursuing;
        if (g->roaming) {
            bool interrupted = current == ACT_GOPOS;
            if (idle_guard(rt, g) && current == ACT_GOPOS) {
                bool near_miss = (recomp_load32(rt, chr + GE_AI_FLAGS) & CHR_NEAR_MISS) != 0;
                if (!investigating && !near_miss && clock_tick - g->wander_tick < WANDER_TIMEOUT &&
                    wander_progress(rt, g)) {
                    /* The ordinary VM waits for GoPos to finish before seeing
                     * Bond. Check during owned walks so roaming stays alert. */
                    if (!g->decided || clock_tick - g->decision >= DECISION_TICKS) {
                        g->decision = clock_tick;
                        g->decided = true;
                        if (action(rt, ctx, GE_AI_CAN_SEE, chr)) {
                            (void)action(rt, ctx, GE_AI_STOP, chr);
                            g->roaming = g->decided = false;
                            (void)combat(rt, ctx, g);
                            return;
                        }
                    }
                    return;
                }
                (void)action(rt, ctx, GE_AI_STOP, chr);
                current = recomp_load8(rt, chr + GE_AI_ACTION);
            }
            g->roaming = g->decided = false;
            g->next_wander = clock_tick + (interrupted ? 60 : 120 + random_next(g) % 180);
        }
        /* Own the whole sound investigation, including waiting on arrival.
         * Running the ordinary VM afterward can replace the route with RunToBond.
         * Mission-owned movement and alarm scripts keep their interpreter. */
        if (current != ACT_DIE && current != ACT_DEAD && investigating && idle_guard(rt, g)) {
            bool sound = g->sound_serial != 0;
            bool running = combat(rt, ctx, g);
            if (sound || running) {
                if (sound && g->sound_done && !running)
                    (void)idle_sneeze(rt, ctx, g);
                return;
            }
        }
        bool attack = list == GE_AI_ATTACK_LIST, chase = list == GE_AI_CHASE_LIST;
        bool persistent = list == GE_AI_PERSISTENT_LIST;
        if (current != ACT_DIE && current != ACT_DEAD &&
            (attack || ((chase || persistent) && (seen || heard || g->sound_serial)))) {
            uint32_t resume = persistent ? 0 : return_list(rt, ctx, chr);
            if (persistent || resume) {
                bool running = combat(rt, ctx, g);
                if (persistent || (chase && running))
                    return;
                recomp_store32(rt, chr + GE_AI_LIST, resume);
                recomp_store16(rt, chr + GE_AI_OFFSET, 0);
                if (attack)
                    recomp_store8(rt, chr + GE_AI_FLAGS2, recomp_load8(rt, chr + GE_AI_FLAGS2) | 1);
            }
        }
    }
    original(rt, ctx);
    if (idle_guard(rt, g)) {
        uint32_t seen = recomp_load32(rt, chr + GE_AI_LAST_SEEN);
        uint32_t heard = recomp_load32(rt, chr + GE_AI_LAST_HEARD);
        if ((!seen || clock_tick - seen > MEMORY_TICKS) && (!heard || clock_tick - heard > MEMORY_TICKS) &&
            !g->pursuing && !g->sound_serial) {
            if (!idle_sneeze(rt, ctx, g))
                wander(rt, ctx, g);
        }
    }
}

void goldeneye_ai_spotting_hook(Runtime *rt, MipsContext *ctx, RecompFunction original) {
    uint32_t chr = (uint32_t)mips_reg_a0(ctx);
    bool spotting = (uint32_t)mips_reg_ra(ctx) == GE_AI_SPOTTING_RETURN;
    original(rt, ctx);
    if (spotting && enabled(rt) && shared_guard(rt, brain(rt, chr))) {
        int32_t delay = (int32_t)mips_reg_v0(ctx);
        if (delay > 0)
            mips_reg_v0(ctx) = mips_s32(delay / 2);
    }
}

void goldeneye_ai_alert_hook(Runtime *rt, MipsContext *ctx, RecompFunction original) {
    /* The original weapon scan calls this helper to copy Bond's current
     * coordinates into every listener. Our event already captured the shot's
     * position. Keep legacy alerts only for actors outside the replacement. */
    if (positional_noise_scan && (uint32_t)mips_reg_ra(ctx) == GE_AI_NOISE_ALERT_RETURN && enabled(rt)) {
        uint32_t chr = (uint32_t)mips_reg_a0(ctx);
        GuardBrain *g = brain(rt, chr);
        if (g && !g->scripted && adapted_list(recomp_load32(rt, chr + GE_AI_LIST)))
            return;
    }
    original(rt, ctx);
}

void goldeneye_ai_noise_hook(Runtime *rt, MipsContext *ctx, RecompFunction original) {
    uint32_t saved = ctx->fpr[12];
    bool previous_scan = positional_noise_scan;
    positional_noise_scan = false;
    float noise;
    memcpy(&noise, &saved, sizeof(noise));
    if (enabled(rt) && (uint32_t)mips_reg_ra(ctx) == GE_AI_NOISE_RETURN && isfinite(noise) && noise > 0 &&
        (double)noise * 2.5 + 8 <= FLT_MAX / 100) {
        /* The old 1.75x multiplier left a suppressed PP7 audible at only about
         * two metres. Add a nearby-shot radius while retaining relative loudness. */
        noise = 8 + noise * 2.5f;
        memcpy(&ctx->fpr[12], &noise, sizeof(noise));
        uint32_t player = (uint32_t)invoke(rt, ctx, GE_AI_PLAYER_PROP, 0, 0, 0, 0).gpr[2];
        if (valid(rt, player, GE_AI_PROP_TILE + 4))
            positional_noise_scan =
                noise_at(rt, player + GE_AI_PROP_POSITION, recomp_load32(rt, player + GE_AI_PROP_TILE), noise * 100);
    }
    original(rt, ctx);
    positional_noise_scan = previous_scan;
    ctx->fpr[12] = saved;
}

void goldeneye_ai_impact_hook(Runtime *rt, MipsContext *ctx, RecompFunction original) {
    uint32_t prop = (uint32_t)mips_reg_a1(ctx);
    if (enabled(rt) && valid(rt, prop, GE_AI_PROP_TILE + 4))
        noise_at(rt, prop + GE_AI_PROP_POSITION, recomp_load32(rt, prop + GE_AI_PROP_TILE), 1400);
    original(rt, ctx);
}

void goldeneye_ai_explosion_hook(Runtime *rt, MipsContext *ctx, RecompFunction original) {
    if (enabled(rt)) {
        uint32_t type = (uint32_t)mips_reg_a3(ctx);
        float radius = type == 1 || type == 16 ? 1400 : 4500;
        noise_at(rt, (uint32_t)mips_reg_a1(ctx), (uint32_t)mips_reg_a2(ctx), radius);
    }
    original(rt, ctx);
}

void goldeneye_ai_target_hook(Runtime *rt, MipsContext *ctx, RecompFunction original) {
    /* An assigned target must keep resolving during watch/pause transitions,
     * until the firing adapter cancels that burst. */
    uint32_t target = (uint32_t)mips_reg_a1(ctx) & (GUARD_TARGET | BLAST_TARGET);
    if (target == GUARD_TARGET || target == BLAST_TARGET) {
        uint32_t chr = (uint32_t)mips_reg_a0(ctx), prop = (uint32_t)mips_reg_a2(ctx);
        uint32_t tile_out = (uint32_t)mips_reg_a3(ctx);
        GuardBrain *g = brain(rt, chr);
        if (g && valid(rt, tile_out, 4)) {
            /* Death or reuse can happen before the next firing tick. Resolve
             * to self until the firing wrapper cancels the obsolete burst. */
            if (!assigned_target_valid(rt, g, target, prop))
                prop = recomp_load32(rt, chr + GE_AI_PROP);
            recomp_store32(rt, tile_out, recomp_load32(rt, prop + GE_AI_PROP_TILE));
            mips_reg_v0(ctx) = mips_s32(prop + GE_AI_PROP_POSITION);
            return;
        }
        recomp_fail("GoldenEye combat target lost its owner", chr);
    }
    original(rt, ctx);
}

void goldeneye_ai_shot_aim_hook(Runtime *rt, MipsContext *ctx, RecompFunction original) {
    uint32_t sp = (uint32_t)ctx->gpr[29], muzzle = (uint32_t)mips_reg_a1(ctx);
    bool aim_at_bounds = shot_bounds && (uint32_t)mips_reg_ra(ctx) == GE_AI_SHOT_AIM_RETURN &&
                         (uint32_t)mips_reg_a0(ctx) == firing_guard;
    original(rt, ctx);
    if (!aim_at_bounds)
        return;
    /* The ordinary aim point assumes a character-sized target. A floor mine's
     * prop origin can sit outside its thin model. Aim through its centre. */
    unsigned edges = recomp_load32(rt, shot_bounds + GE_AI_BOUND_EDGES);
    if (edges < 3 || edges > 8)
        return;
    float x = 0, z = 0;
    for (unsigned i = 0; i < edges; ++i) {
        uint32_t vertex = shot_bounds + GE_AI_BOUND_POLYGON + 8 * i;
        x += load_float(rt, vertex);
        z += load_float(rt, vertex + 4);
    }
    float dx = x / edges - load_float(rt, muzzle), dz = z / edges - load_float(rt, muzzle + 8);
    float dy =
        (load_float(rt, shot_bounds + GE_AI_BOUND_TOP) + load_float(rt, shot_bounds + GE_AI_BOUND_BOTTOM)) * 0.5f -
        load_float(rt, muzzle + 4);
    store_float(rt, sp + GE_AI_SHOT_PITCH, atan2f(dy, hypotf(dx, dz)));
    store_float(rt, sp + GE_AI_SHOT_YAW, atan2f(dx, dz));
}

void goldeneye_ai_bounds_hook(Runtime *rt, MipsContext *ctx, RecompFunction original) {
    uint32_t sp = (uint32_t)ctx->gpr[29];
    if (shot_bounds && (uint32_t)mips_reg_a0(ctx) == shot_prop &&
        (uint32_t)mips_reg_ra(ctx) == GE_AI_LINE_BOUNDS_RETURN &&
        recomp_load32(rt, sp + GE_AI_LINE_SAVED_RA) == GE_AI_BULLET_LINE_RETURN) {
        recomp_store32(rt, (uint32_t)mips_reg_a1(ctx), shot_bounds + GE_AI_BOUND_POLYGON);
        recomp_store32(rt, (uint32_t)mips_reg_a2(ctx), recomp_load32(rt, shot_bounds + GE_AI_BOUND_EDGES));
        recomp_store32(rt, (uint32_t)mips_reg_a3(ctx), recomp_load32(rt, shot_bounds + GE_AI_BOUND_TOP));
        recomp_store32(rt, recomp_load32(rt, sp + 16), recomp_load32(rt, shot_bounds + GE_AI_BOUND_BOTTOM));
        return;
    }
    original(rt, ctx);
}

static void fire_at_prop(Runtime *rt, MipsContext *ctx, RecompFunction original, const GuardBrain *g) {
    /* Loose weapons have no movement collision polygon. Build the game's own
     * model footprint and height bounds in the firing call's private stack
     * area. Only this bullet ray sees them, so they cannot obstruct movement. */
    uint64_t saved_sp = ctx->gpr[29];
    uint32_t sp = (uint32_t)saved_sp - 224, obj = sp + 16, bounds = obj + 128;
    recomp_game_require(valid(rt, sp, 224), "invalid GoldenEye bullet bounds stack", sp);
    ctx->gpr[29] = mips_s32(sp);
    for (unsigned offset = 0; offset < GE_AI_OBJECT_COLLISION; offset += 4)
        recomp_store32(rt, obj + offset, recomp_load32(rt, g->blast_object + offset));
    recomp_store32(rt, obj + GE_AI_OBJECT_COLLISION, bounds);
    (void)invoke(rt, ctx, GE_AI_BUILD_OBJECT_BOUNDS, obj, 0, 0, 0);
    shot_prop = g->blast_prop;
    shot_bounds = bounds;
    original(rt, ctx);
    ctx->gpr[29] = saved_sp;
}

void goldeneye_ai_fire_hook(Runtime *rt, MipsContext *ctx, RecompFunction original) {
    uint32_t previous = firing_guard, previous_prop = shot_prop, previous_bounds = shot_bounds;
    shot_bounds = 0;
    firing_guard = (uint32_t)mips_reg_a0(ctx);
    GuardBrain *g = brain(rt, firing_guard);
    uint32_t target = g && recomp_load8(rt, g->chr + GE_AI_ACTION) == ACT_ATTACK
                          ? recomp_load32(rt, g->chr + GE_AI_ATTACK_TARGET_TYPE) & (GUARD_TARGET | BLAST_TARGET)
                          : 0;
    bool assigned = target == GUARD_TARGET || target == BLAST_TARGET;
    if (assigned && (!enabled(rt) || !shared_guard(rt, g) ||
                     !assigned_target_valid(rt, g, target, recomp_load32(rt, g->chr + GE_AI_ATTACK_ENTITY)))) {
        (void)action(rt, ctx, GE_AI_STOP, g->chr);
    } else {
        bool friendly_fire = enabled(rt) && shared_guard(rt, g);
        uint32_t previous_flag = friendly_fire ? recomp_load32(rt, g->chr + GE_AI_FLAGS) & CHR_SHOOT_GUARDS : 0;
        if (friendly_fire)
            recomp_store32(rt, g->chr + GE_AI_FLAGS, recomp_load32(rt, g->chr + GE_AI_FLAGS) | CHR_SHOOT_GUARDS);
        if (target == BLAST_TARGET && needs_shot_bounds(rt, g->blast_prop, g->blast_object))
            fire_at_prop(rt, ctx, original, g);
        else
            original(rt, ctx);
        if (friendly_fire)
            recomp_store32(rt, g->chr + GE_AI_FLAGS,
                           (recomp_load32(rt, g->chr + GE_AI_FLAGS) & ~CHR_SHOOT_GUARDS) | previous_flag);
    }
    firing_guard = previous;
    shot_prop = previous_prop;
    shot_bounds = previous_bounds;
}

void goldeneye_ai_hit_hook(Runtime *rt, MipsContext *ctx, RecompFunction original) {
    uint32_t chr = (uint32_t)mips_reg_a0(ctx);
    bool guard_shot = (uint32_t)mips_reg_ra(ctx) == GE_AI_GUARD_HIT_RETURN && firing_guard != chr;
    bool player_shot = recomp_load32(rt, (uint32_t)ctx->gpr[29] + 16) != 0;
    GuardBrain *g = enabled(rt) ? brain(rt, chr) : NULL;
    bool watches_hit = shared_guard(rt, g) && alive(rt, chr);
    GuardBrain *shooter = watches_hit && guard_shot ? brain(rt, firing_guard) : NULL;
    bool retaliates = shared_guard(rt, shooter) && alive(rt, firing_guard);
    float damage = watches_hit ? load_float(rt, chr + GE_AI_DAMAGE) : 0;
    original(rt, ctx);
    if (!watches_hit || !alive(rt, chr) || !(load_float(rt, chr + GE_AI_DAMAGE) > damage))
        return;
    if (player_shot)
        g->threat = clock_tick;
    if (retaliates && (uint32_t)mips_reg_v0(ctx)) {
        g->enemy = shooter->chr;
        g->enemy_model = shooter->model;
        g->enemy_number = shooter->number;
        g->enemy_prop = recomp_load32(rt, shooter->chr + GE_AI_PROP);
        g->enemy_tick = clock_tick;
        g->sound_serial = 0;
        g->enemy_routed = g->pursuing = g->decided = g->roaming = false;
    }
}

void goldeneye_ai_list_hook(Runtime *rt, MipsContext *ctx, RecompFunction original) {
    /* A list can change inside one VM invocation, before any yield. Intercept
     * only SetChrAiList(SELF, ATTACK_BOND), never lookups used to spawn another
     * guard, switch another character, run an aircraft or install a mission list.
     * The checked caller keeps ChrRecord in s7 and resets its offset to zero. */
    if ((uint32_t)mips_reg_ra(ctx) == GE_AI_SET_SELF_RETURN && (uint32_t)mips_reg_a0(ctx) == ATTACK_BOND &&
        enabled(rt)) {
        uint32_t chr = (uint32_t)mips_reg_s7(ctx);
        GuardBrain *g = brain(rt, chr);
        uint32_t resume = g && !g->scripted ? return_list(rt, ctx, chr) : 0;
        if (resume) {
            (void)combat(rt, ctx, g);
            /* Equivalent to the shared attack list's Return, including its
             * awareness flag, without changing the stored return-list ID. */
            recomp_store8(rt, chr + GE_AI_FLAGS2, recomp_load8(rt, chr + GE_AI_FLAGS2) | 1);
            mips_reg_v0(ctx) = mips_s32(resume);
            return;
        }
    }
    original(rt, ctx);
}
