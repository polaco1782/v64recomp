#include "zeus.h"
#include "game.h"
#include <stdlib.h>
#include <string.h>

static bool enabled;
static unsigned companion;
static float retry_time;

void quake_zeus_init(void) {
    const char *value = getenv("RECOMP_QUAKE_ZEUSBOT");
    enabled = value && !strcmp(value, "1");
#ifndef QUAKE_ZEUS_PROGRAM
    recomp_game_require(!enabled, "ZeusBot requires a build configured with QUAKE_ZEUS_ARCHIVE", 0);
#endif
}

void quake_zeus_level_hook(Runtime *rt, MipsContext *ctx, RecompFunction original) {
    companion = 0;
    retry_time = 0;
    original(rt, ctx);
}

#ifndef QUAKE_ZEUS_PROGRAM
void quake_zeus_command(Runtime *rt, MipsContext *ctx) {
    (void)rt;
    (void)ctx;
}
#else
#include "bot_world.h"
#include "quake_controls_config.h"

/* Quake US cartridge ABI. SV_SpawnServer allocates 384 edicts of 0x2d0 bytes. */
enum { ENTITY_LIMIT = 384, PLAYER = 1 };

#define ED_ALLOC UINT32_C(0x80041930)
#define ED_FREE UINT32_C(0x800419d0)
#define PF_SETORIGIN UINT32_C(0x8003fb34)
#define PF_SETSIZE UINT32_C(0x8003fc3c)
#define PF_SETMODEL UINT32_C(0x8003fc5c)
#define SV_MOVESTEP UINT32_C(0x80042c14)
#define SV_LINKEDICT UINT32_C(0x80047e94)
#define SV_POINTCONTENTS UINT32_C(0x80048184)
#define T_DAMAGE UINT32_C(0x800032ac)
#define PF_SOUND UINT32_C(0x80040250)
#define SUB_NULL UINT32_C(0x8001a370)
static unsigned field_address(unsigned id, unsigned offset, unsigned n);
static Word *field_pointer(unsigned address, unsigned n);
static const char *qstring(unsigned index);
static void invoke(unsigned fn);
static void set_state(float frame, unsigned think);
#include "zeus_program.inc"

static unsigned depth, seed, class_name[77], player_name, zeus_name;
static Vec hull_min, hull_max, follow_origin;
static float follow_since;

static unsigned field_address(unsigned id, unsigned offset, unsigned n) {
    recomp_game_require(id < ENTITY_LIMIT && offset <= Q_FIELDS - n, "ZeusBot entity field out of bounds", id);
    return id * Q_FIELDS + offset;
}

static Word *field_pointer(unsigned address, unsigned n) {
    recomp_game_require(address < ENTITY_LIMIT * Q_FIELDS && address % Q_FIELDS <= Q_FIELDS - n,
                        "ZeusBot field store out of bounds", address);
    return fields + address;
}

static Word *entity(unsigned id) {
    return fields + field_address(id, 0, Q_FIELDS);
}

static const char *qstring(unsigned i) {
    recomp_game_require(i < sizeof(pool), "ZeusBot string out of bounds", i);
    return (const char *)pool + i;
}

static unsigned string_id(const char *text) {
    for (unsigned i = 0; i < sizeof(pool); i += strlen(qstring(i)) + 1)
        if (!strcmp(qstring(i), text))
            return i;
    return 0;
}

static void set_state(float frame, unsigned think) {
    Word *bot = entity(companion);
    bot[E_frame].f = frame;
    bot[E_think].u = think;
    bot[E_nextthink].f = q[G_time].f + 0.1f;
}

static float uniform(void) {
    seed = 1664525u * seed + 1013904223u;
    return (float)(seed >> 8) / 16777216.0f;
}

static bool monster(unsigned id) {
    if (id < 3 || id >= count || id == companion)
        return false;
    unsigned p = guest(id);
    return !recomp_load32(runtime, p) && (recomp_load32(runtime, p + 0x280) & 32) &&
           recomp_load16(runtime, p + 0x2a2) && real(p + Q_CTL_HEALTH) > 0;
}

static void sample_entity(unsigned id) {
    unsigned p = guest(id);
    Word *e = entity(id);
    put(e + E_origin, read_vector(p + 0x54));
    put(e + E_velocity, read_vector(p + 0x6c));
    put(e + E_angles, read_vector(p + 0x78));
    put(e + E_view_ofs, read_vector(p + 0xc0));
    e[E_health].f = real(p + Q_CTL_HEALTH);
    e[E_flags].f = (float)recomp_load32(runtime, p + 0x280);
    e[E_takedamage].f = recomp_load16(runtime, p + 0x2a2);
    e[E_modelindex].f = recomp_load16(runtime, p + 0x2aa);
    unsigned cls = recomp_load16(runtime, p + 0x2b0);
    e[E_classname].u = id == companion ? zeus_name : id == PLAYER ? player_name : cls < 77 ? class_name[cls] : 0;
    e[E_netname].u = e[E_classname].u;
}

/* Select an unobstructed position connected to the owner's hull, with a walkable floor.
 * Delaying placement in a tight doorway avoids pushing the player or embedding the bot. */
static bool beside_player(Vec *position) {
    unsigned p = guest(PLAYER);
    Vec here = read_vector(p + 0x54);
    for (unsigned i = 0; i < 8; i++) {
        float angle = (real(p + 0x7c) + 22.5f + i * 45) * radians;
        Vec there = add(here, (Vec){80 * cosf(angle), 80 * sinf(angle), 0});
        Trace path = trace(here, there, hull_min, hull_max, PLAYER, 0);
        if (path.start || path.fraction < 1)
            continue;
        Trace floor = trace(there, sub(there, (Vec){0, 0, 96}), hull_min, hull_max, PLAYER, 0);
        if (floor.start || floor.all || floor.fraction == 1 || floor.normal.z < 0.7f)
            continue;
        *position = floor.end;
        return true;
    }
    return false;
}

static void relocate(Vec pos) {
    unsigned tmp = scratch() + 0x60;
    store_vector(tmp, pos);
    engine(PF_SETORIGIN, guest(companion), tmp, 0, 0);
    put(entity(companion) + E_origin, pos);
}

static void spawn_companion(Vec pos) {
    unsigned player = guest(PLAYER);
    unsigned p = engine(ED_ALLOC, 0, 0, 0, 0); /* ED_Alloc reserves both client slots. */
    count = recomp_load32(runtime, 0x8008e204);
    companion = entity_id(p);
    recomp_game_require(companion >= 3 && companion < ENTITY_LIMIT, "invalid ZeusBot edict", p);
    memcpy(q, initial, sizeof(q));
    memset(fields, 0, sizeof(fields));
    seed = 205;
    follow_since = 0;
    player_name = string_id("player");
    zeus_name = string_id("zeus_bot");
    for (unsigned i = 1; i < 77; i++) {
        unsigned addr = recomp_load32(runtime, 0x8006d174 + i * 8);
        char name[64] = {0};
        for (unsigned j = 0; j + 1 < sizeof(name) && addr; j++)
            if (!(name[j] = (char)recomp_load8(runtime, addr + j)))
                break;
        class_name[i] = string_id(i == 8 ? "plat" : name);
    }
    /* worldspawn precaches "player" in slot zero, which is a valid cartridge model index. */
    engine(PF_SETMODEL, p, 0x80072a98, 0, 0);
    entity(0)[E_classname].u = class_name[75];
    recomp_store16(runtime, p + 0x2a8, 4); /* MOVETYPE_STEP */
    recomp_store16(runtime, p + 0x2a6, 3); /* SOLID_SLIDEBOX */
    recomp_store16(runtime, p + 0x2a2, 2);
    recomp_store32(runtime, p + 0x1ac, SUB_NULL); /* SUB_Null, death is handled on the next host think. */
    store_real(p + Q_CTL_HEALTH, 100);
    store_real(p + 0x1c8, 100);
    store_real(p + 0x1e0, 40);
    store_vector(p + 0xc0, (Vec){0, 0, 22});
    store_real(p + 0x7c, real(player + 0x7c));
    engine(PF_SETSIZE, p, player + 0x9c, player + 0xa8, 0);
    relocate(pos);
    Word *bot = entity(companion);
    q[G_self].u = companion;
    bot[E_bot_owner].u = bot[E_goalentity].u = PLAYER;
    bot[E_bot_attack].f = 1;
    bot[E_th_stand].u = bot[E_think].u = FN_ZEUS_stand1;
    bot[E_th_follow].u = FN_ZEUS_follow1;
    bot[E_th_run].u = FN_ZEUS_run1;
    bot[E_th_missile].u = FN_ZEUS_attack;
    bot[E_ZEUS_skill].f = fminf(3, recomp_load32(runtime, Q_CTL_SKILL));
    bot[E_items].f = 4097; /* PC QuakeC IT_AXE | IT_SHOTGUN */
    bot[E_ammo_shells].f = 25;
    bot[E_weapon].f = 1;
    bot[E_movetype].f = 4;
}

static void move(float offset) {
    Word *bot = entity(companion);
    unsigned goal = bot[E_goalentity].u;
    if (!goal || goal >= count)
        return;
    unsigned p = guest(companion);
    Vec delta = sub(vec(entity(goal) + E_origin), read_vector(p + 0x54));
    float angle = yaw(delta) + offset;
    float distance = fminf(24, hypotf(delta.x, delta.y));
    static const int turns[] = {0, 45, -45, 90, -90};
    for (unsigned i = 0; i < sizeof(turns) / sizeof(*turns); i++) {
        float dir = (angle + turns[i]) * radians;
        unsigned tmp = scratch() + 0x60;
        store_vector(tmp, (Vec){distance * cosf(dir), distance * sinf(dir), 0});
        /* SV_movestep checks stairs and ledges. Relink without touching campaign triggers. */
        if (engine(SV_MOVESTEP, p, tmp, 0, 0)) {
            engine(SV_LINKEDICT, p, 0, 0, 0);
            put(bot + E_origin, read_vector(p + 0x54));
            break;
        }
    }
    store_real(p + 0x7c, heading(yaw(delta)));
    bot[E_angles_y].f = heading(yaw(delta));
}

static void shot(Vec direction, float spread, unsigned pellets, float damage, float range) {
    Word *bot = entity(companion);
    Vec from = add(vec(bot + E_origin), (Vec){0, 0, 16});
    Vec right = vec(q + G_v_right), up = vec(q + G_v_up);
    unsigned hits[6] = {0};
    for (unsigned i = 0; i < pellets; i++) {
        float x = (2 * uniform() - 1) * spread, y = (2 * uniform() - 1) * spread;
        Vec ray = {direction.x + x * right.x + y * up.x, direction.y + x * right.y + y * up.y,
                   direction.z + x * right.z + y * up.z};
        Trace t = trace(from, add(from, (Vec){range * ray.x, range * ray.y, range * ray.z}), (Vec){0}, (Vec){0},
                        companion, 0);
        hits[i] = t.hit;
    }
    for (unsigned i = 0; i < pellets; i++) {
        if (!monster(hits[i]))
            continue;
        unsigned n = 1;
        for (unsigned j = i + 1; j < pellets; j++)
            if (hits[j] == hits[i]) {
                hits[j] = 0;
                n++;
            }
        engine(T_DAMAGE, guest(hits[i]), guest(companion), guest(companion), ((Word){.f = damage * n}).u);
        entity(hits[i])[E_health].f = real(guest(hits[i]) + Q_CTL_HEALTH);
    }
}

static void builtin(unsigned fn) {
    Word *bot = entity(companion);
    Vec a = vec(q + 4);

    switch (fn) {
        case FN_findradius: {
            unsigned head = 0;
            for (unsigned i = 3; i < count; i++) {
                if (!monster(i))
                    continue;
                sample_entity(i);
                Word *e = entity(i);
                if (length(sub(vec(e + E_origin), a)) > q[7].f)
                    continue;
                e[E_chain].u = head;
                head = i;
            }
            q[1].u = head;
            break;
        }
        case FN_traceline: {
            Trace t = trace(a, vec(q + 7), (Vec){0}, (Vec){0}, q[13].u, (unsigned)q[10].f);
            q[G_trace_ent].u = t.hit;
            q[G_trace_fraction].f = t.fraction;
            q[G_trace_inwater].f = t.water;
            q[G_trace_inopen].f = t.open;
            put(q + G_trace_endpos, t.end);
            break;
        }
        case FN_pointcontents:
            store_vector(scratch() + 0x60, a);
            q[1].f = (int32_t)engine(SV_POINTCONTENTS, scratch() + 0x60, 0, 0, 0);
            break;
        case FN_vectoyaw:
            q[1].f = heading(yaw(a));
            break;
        case FN_vectoangles:
            put(q + 1, (Vec){heading(atan2f(a.z, hypotf(a.x, a.y)) / radians), heading(yaw(a)), 0});
            break;
        case FN_makevectors: {
            float y = a.y * radians, p = a.x * radians;
            put(q + G_v_forward, (Vec){cosf(p) * cosf(y), cosf(p) * sinf(y), -sinf(p)});
            put(q + G_v_right, (Vec){sinf(y), -cosf(y), 0});
            put(q + G_v_up, (Vec){sinf(p) * cosf(y), sinf(p) * sinf(y), cosf(p)});
            break;
        }
        case FN_normalize: {
            float n = length(a);
            put(q + 1, n ? (Vec){a.x / n, a.y / n, a.z / n} : (Vec){0});
            break;
        }
        case FN_vlen:
            q[1].f = length(a);
            break;
        case FN_random:
            q[1].f = uniform();
            break;
        case FN_ZEUS_ai_face: {
            Vec delta = sub(vec(entity(bot[E_goalentity].u) + E_origin), vec(bot + E_origin));
            bot[E_angles_y].f = heading(yaw(delta));
            store_real(guest(companion) + 0x7c, bot[E_angles_y].f);
            put(q + 4, vec(bot + E_angles));
            builtin(FN_makevectors);
            break;
        }
        case FN_ZEUS_movetogoal:
            move(0);
            break;
        case FN_ZEUS_movefromgoal:
            move(180);
            break;
        case FN_ZEUS_circle_strafe:
            move(90);
            break;
        case FN_ZEUS_TeleportToOwner: {
            Vec pos;
            if (beside_player(&pos))
                relocate(pos);
            break;
        }
        case FN_ZEUS_runtaunt1:
        case FN_ZEUS_SetLastKnown:
            bot[E_enemy].u = 0;
            bot[E_goalentity].u = PLAYER;
            set_state(bot[E_frame].f, bot[E_th_stand].u);
            break;
        case FN_sound:
            engine(PF_SOUND, guest(companion), 0xda, 127, 1);
            break;
        case FN_FireBullets:
            shot(vec(q + 7), q[10].f, 6, 4, 2048);
            break;
        case FN_ZEUS_AxeHack: {
            Vec delta = sub(vec(entity(bot[E_enemy].u) + E_origin), vec(bot + E_origin));
            float n = length(delta);
            if (n > 0)
                shot((Vec){delta.x / n, delta.y / n, delta.z / n}, 0, 1, 20, 75);
            break;
        }
        /* The companion's search list contains hostile actors. Map items and PC
     * chat, taunts and ordnance hints are outside the cartridge adapter. */
        case FN_ZEUS_FrameStart:
            q[4].u = companion;
            invoke(FN_ZEUS_WaterLevel);
            break;
        case FN_setorigin:
            if (q[4].u == companion)
                relocate(vec(q + 7));
            break;
        case FN_ZEUS_MakeUnreachable:
        case FN_bprint:
        case FN_SuperDamageSound:
        case FN_ZEUS_SightComment:
        case FN_ZEUS_SightSound:
        case FN_Debug_Msg:
        case FN_Debug_Msgln:
        case FN_ZEUS_Cl_Msg:
        case FN_ZEUS_sprint:
            break;
        case FN_ZEUS_combat_search:
        case FN_ZEUS_ordinance_search:
        case FN_ZEUS_JumpAI:
        case FN_ZEUS_IsReachable:
        case FN_ZEUS_IsURItem:
        case FN_ZEUS_NeedItem:
        case FN_ftos:
            q[1].u = 0;
            break;
        default:
            recomp_fail("unbound ZeusBot companion callback", fn);
    }
}

static void invoke(unsigned fn) {
    recomp_game_require(fn && fn < Q_FUNCTIONS && depth < 96, "invalid ZeusBot callback", fn);
    depth++;
    if (code[fn])
        code[fn]();
    else
        builtin(fn);
    depth--;
}

void quake_zeus_command(Runtime *rt, MipsContext *ctx) {
    if (!enabled || (uint32_t)mips_reg_ra(ctx) != Q_CTL_COMMAND_RETURN || recomp_load32(rt, Q_CTL_PLAYERS) != 1 ||
        recomp_load32(rt, Q_CTL_RUNNING) != 1 || recomp_load32(rt, Q_CTL_PHASE) ||
        recomp_load32(rt, Q_CTL_INTERMISSION) || recomp_load32(rt, Q_CTL_CURRENT_CLIENT) != Q_CTL_CLIENTS)
        return;
    runtime = rt;
    context = ctx;
    base = recomp_load32(rt, 0x8008e20c);
    count = recomp_load32(rt, 0x8008e204);
    unsigned capacity = recomp_load32(rt, 0x8008e208);
    if (count < 3 || count > capacity || capacity > ENTITY_LIMIT || base < 0x80000000u ||
        base - 0x80000000u > rt->rdram_size - count * 0x2d0 ||
        guest(PLAYER) != recomp_load32(rt, Q_CTL_CURRENT_ENTITY) ||
        guest(PLAYER) != recomp_load32(rt, Q_CTL_CLIENTS + Q_CTL_ENTITY_POINTER))
        return;
    unsigned player = guest(PLAYER);
    if (real(player + Q_CTL_HEALTH) <= 0 || !recomp_load16(rt, player + Q_CTL_MOVE_TYPE))
        return;
    float now = real(0x8008d08c);
    if (!isfinite(now))
        return;
    if (!companion) {
        if (now < retry_time)
            return;
        if (count == capacity) {
            unsigned slot = 3;
            while (slot < count && !recomp_load32(rt, guest(slot)))
                slot++;
            if (slot == count)
                return;
        }
        hull_min = read_vector(player + 0x9c);
        hull_max = read_vector(player + 0xa8);
        Vec pos;
        if (!beside_player(&pos)) {
            retry_time = now + 0.25f;
            return;
        }
        spawn_companion(pos);
    }
    unsigned p = guest(companion);
    if (!p || recomp_load32(rt, p) || recomp_load32(rt, p + 0x1ac) != SUB_NULL) {
        companion = 0;
        return;
    }
    if (real(p + Q_CTL_HEALTH) <= 0) {
        engine(ED_FREE, p, 0, 0, 0);
        companion = 0;
        retry_time = now + 3;
        return;
    }
    Word *bot = entity(companion);
    if (now < bot[E_nextthink].f)
        return;
    q[G_time].f = now;
    sample_entity(PLAYER);
    sample_entity(companion);
    /* A companion stranded below a lift or across a gap can rejoin on a tested hull. */
    Vec location = vec(bot + E_origin);
    if (bot[E_enemy].u || length(sub(location, vec(entity(PLAYER) + E_origin))) < 160 ||
        length(sub(location, follow_origin)) > 48 || !follow_since) {
        follow_since = now;
        follow_origin = location;
    } else if (now - follow_since > 3) {
        Vec pos;
        if (beside_player(&pos))
            relocate(pos);
        follow_since = now;
    }
    unsigned enemy = bot[E_enemy].u;
    if (enemy) {
        if (monster(enemy))
            sample_entity(enemy);
        else {
            bot[E_enemy].u = 0;
            bot[E_goalentity].u = PLAYER;
            bot[E_think].u = bot[E_th_stand].u;
        }
    }
    Vec previous_velocity = vec(bot + E_velocity);
    /* Native damage and touch routines consult the cartridge self/other globals. */
    unsigned old_self = recomp_load32(rt, 0x8008d060), old_other = recomp_load32(rt, 0x8008d064);
    recomp_store32(rt, 0x8008d060, p);
    recomp_store32(rt, 0x8008d064, base);
    invoke(bot[E_think].u);
    recomp_store32(rt, 0x8008d060, old_self);
    recomp_store32(rt, 0x8008d064, old_other);
    recomp_store16(rt, p + 0x2a8, (unsigned)bot[E_movetype].f);
    Vec velocity = vec(bot + E_velocity);
    if (velocity.x != previous_velocity.x || velocity.y != previous_velocity.y || velocity.z != previous_velocity.z)
        store_vector(p + 0x6c, velocity);
    recomp_store16(rt, p + 0x2ae, (unsigned)bot[E_frame].f);
}
#endif
