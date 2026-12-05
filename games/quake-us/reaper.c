#include "reaper.h"
#include "game.h"
#include <stdlib.h>
#include <string.h>

static bool enabled;

bool quake_reaper_enabled(void) {
    const char *value = getenv("RECOMP_QUAKE_REAPERBOT");
    if (!value || strcmp(value, "1"))
        return false;
#ifndef QUAKE_REAPER_PROGRAM
    recomp_game_require(false, "ReaperBot requires a build configured with QUAKE_REAPER_ARCHIVE", 0);
#endif
    enabled = true;
    return true;
}

#ifndef QUAKE_REAPER_PROGRAM
bool quake_reaper_command(Runtime *rt, MipsContext *ctx, RecompFunction original) {
    (void)rt;
    (void)ctx;
    (void)original;
    return false;
}

#else
#include "quake_controls_config.h"

/* The PC mod keeps navigation nodes in edicts. They live in a separate arena
 * here, so its callbacks and private fields can never overwrite cartridge edicts. */
enum { ROM_LIMIT = 1024, ENTITY_LIMIT = ROM_LIMIT + 512, BOT = 2 };

#include "bot_world.h"

static void invoke(unsigned function);
static unsigned field_address(unsigned entity, unsigned offset, unsigned count);
static Word *field_pointer(unsigned address, unsigned count);
static const char *qstring(unsigned index);
static void set_state(float frame, unsigned think);
#include "reaper_program.inc"

static unsigned limit, depth;
static bool used[ENTITY_LIMIT], alive, attack, jump;
static float last_time, move_yaw, move_speed, aim_yaw, aim_pitch;
static unsigned seed, map_string_count;

static struct {
    uint32_t address;
    char text[256];
} map_strings[2 * ROM_LIMIT];

static float human_shot_time, last_health, up_speed;
static uint32_t class_strings[77], player_string, bot_string;
static const struct ItemBinding *class_items[77];

static Word *entity(unsigned id) {
    return fields + field_address(id, 0, Q_FIELDS);
}

static unsigned field_address(unsigned id, unsigned offset, unsigned n) {
    recomp_game_require(id < ENTITY_LIMIT && offset <= Q_FIELDS - n, "ReaperBot entity field out of bounds", id);
    return id * Q_FIELDS + offset;
}

static Word *field_pointer(unsigned address, unsigned n) {
    recomp_game_require(address < ENTITY_LIMIT * Q_FIELDS && address % Q_FIELDS <= Q_FIELDS - n,
                        "ReaperBot field store out of bounds", address);
    return fields + address;
}

static const char *qstring(unsigned i) {
    if (i >= sizeof(pool) && i - sizeof(pool) < map_string_count)
        return map_strings[i - sizeof(pool)].text;
    recomp_game_require(i < sizeof(pool), "ReaperBot string out of bounds", i);
    return (const char *)pool + i;
}

static unsigned string_id(const char *s) {
    for (unsigned i = 0; i < sizeof(pool); i += (unsigned)strlen(qstring(i)) + 1)
        if (!strcmp(qstring(i), s))
            return i;
    return 0;
}

static unsigned map_string(unsigned address) {
    if (!address)
        return 0;
    for (unsigned i = 0; i < map_string_count; i++)
        if (map_strings[i].address == address)
            return (unsigned)sizeof(pool) + i;
    recomp_game_require(address >= 0x80000000 && address - 0x80000000 < runtime->rdram_size &&
                            map_string_count < 2 * ROM_LIMIT,
                        "invalid ReaperBot map string", address);
    unsigned id = map_string_count++;
    map_strings[id].address = address;
    for (unsigned i = 0; i < sizeof(map_strings[id].text); i++) {
        char c = (char)recomp_load8(runtime, address + i);
        map_strings[id].text[i] = c;
        if (!c)
            return (unsigned)sizeof(pool) + id;
    }
    recomp_fail("unterminated ReaperBot map string", address);
    return 0;
}

static void bounds(Word *e) {
    Vec p = vec(e + E_origin), mi = vec(e + E_mins), ma = vec(e + E_maxs);
    put(e + E_absmin, add(p, mi));
    put(e + E_absmax, add(p, ma));
    put(e + E_size, sub(ma, mi));
}

static void origin(Word *e, Vec v) {
    put(e + E_origin, v);
    bounds(e);
}

static void set_state(float frame, unsigned think) {
    Word *e = entity(q[G_self].u);
    e[E_frame].f = frame;
    e[E_think].u = think;
    e[E_nextthink].f = q[G_time].f + 0.1f;
}

static bool walk(unsigned id, float angle, float distance) {
    Word *e = entity(id);
    Vec from = vec(e + E_origin), mi = vec(e + E_mins), ma = vec(e + E_maxs);
    Vec target = add(from, (Vec){cosf(angle * radians) * distance, sinf(angle * radians) * distance, 0});
    Vec step = {0, 0, 18};
    if ((int)e[E_flags].f & (1 | 2)) {
        Trace t = trace(from, target, mi, ma, id, 0);
        if (t.fraction < 1)
            return false;
        origin(e, target);
        return true;
    }
    Trace up = trace(from, add(from, step), mi, ma, id, 0);
    Trace cross = trace(up.end, add(target, sub(up.end, from)), mi, ma, id, 0);
    if (cross.fraction < 1 || cross.all)
        return false;
    Trace down = trace(cross.end, sub(target, step), mi, ma, id, 0);
    if (down.all || down.fraction == 1 || down.normal.z < 0.7f)
        return false;
    origin(e, down.end);
    return true;
}

static void turn(Word *e) {
    float current = e[E_angles_y].f, delta = remainderf(e[E_ideal_yaw].f - current, 360), max = e[E_yaw_speed].f;
    e[E_angles_y].f = heading(current + fminf(max, fmaxf(-max, delta)));
}

static void vectors(Vec a) {
    float y = a.y * radians, p = a.x * radians, r = a.z * radians;
    float cy = cosf(y), sy = sinf(y), cp = cosf(p), sp = sinf(p), cr = cosf(r), sr = sinf(r);
    put(q + G_v_forward, (Vec){cp * cy, cp * sy, -sp});
    put(q + G_v_right, (Vec){-sr * sp * cy + cr * sy, -sr * sp * sy - cr * cy, -sr * cp});
    put(q + G_v_up, (Vec){cr * sp * cy + sr * sy, cr * sp * sy - sr * cy, cr * cp});
}

static unsigned spawn(void) {
    unsigned id = ROM_LIMIT;
    while (id < ENTITY_LIMIT && used[id])
        id++;
    recomp_game_require(id < ENTITY_LIMIT, "ReaperBot navigation arena exhausted", id);
    used[id] = true;
    if (id >= limit)
        limit = id + 1;
    memset(entity(id), 0, Q_FIELDS * sizeof(Word));
    return id;
}

static void fire(void) {
    invoke(FN_botaim);
    Vec direction = vec(q + 1);
    aim_yaw = heading(yaw(direction));
    aim_pitch = -atan2f(direction.z, hypotf(direction.x, direction.y)) / radians;
    attack = true;
}

static void builtin(unsigned fn) {
    unsigned self = q[G_self].u, a = q[4].u;
    Word *e = entity(self);
    Vec v = vec(q + 4), zero = {0};
    switch (fn) {
        case FN_random:
            seed = 1664525u * seed + 1013904223u;
            q[1].f = (float)(seed >> 8) / 16777216.0f;
            break;
        case FN_makevectors:
            vectors(v);
            break;
        case FN_vlen:
            q[1].f = length(v);
            break;
        case FN_normalize: {
            float n = length(v);
            put(q + 1, n ? (Vec){v.x / n, v.y / n, v.z / n} : zero);
            break;
        }
        case FN_vectoyaw:
            q[1].f = (float)(int)heading(yaw(v));
            break;
        case FN_floor:
            q[1].f = floorf(v.x);
            break;
        case FN_ChangeYaw:
            turn(e);
            break;
        case FN_setorigin:
            origin(entity(a), vec(q + 7));
            break;
        case FN_setsize:
            put(entity(a) + E_mins, vec(q + 7));
            put(entity(a) + E_maxs, vec(q + 10));
            bounds(entity(a));
            break;
        case FN_setmodel:
            entity(a)[E_model].u = q[7].u;
            break;
        case FN_spawn:
            q[1].u = spawn();
            break;
        case FN_remove:
            if (a >= ROM_LIMIT && a < limit)
                used[a] = false;
            break;
        case FN_checkclient:
            q[1].u = entity(1)[E_health].f > 0 ? 1 : 0;
            break;
        case FN_find: {
            unsigned id = a + 1, field = q[7].u;
            while (id < limit &&
                   (!used[id] || strcmp(qstring(fields[field_address(id, field, 1)].u), qstring(q[10].u))))
                id++;
            q[1].u = id < limit ? id : 0;
            break;
        }
        case FN_findradius: {
            unsigned head = 0;
            for (unsigned i = 1; i < limit; i++)
                if (used[i]) {
                    Word *candidate = entity(i);
                    if (!candidate[E_solid].f)
                        continue;
                    Vec sum = add(vec(candidate + E_mins), vec(candidate + E_maxs));
                    Vec center = add(vec(candidate + E_origin), (Vec){sum.x / 2, sum.y / 2, sum.z / 2});
                    if (length(sub(v, center)) <= q[7].f) {
                        candidate[E_chain].u = head;
                        head = i;
                    }
                }
            q[1].u = head;
            break;
        }
        case FN_traceline: {
            Trace t = trace(v, vec(q + 7), zero, zero, q[13].u, (unsigned)q[10].f);
            q[G_trace_fraction].f = t.fraction;
            q[G_trace_ent].u = t.hit;
            q[G_trace_allsolid].f = t.all;
            q[G_trace_startsolid].f = t.start;
            q[G_trace_inwater].f = t.water;
            q[G_trace_inopen].f = t.open;
            q[G_trace_plane_dist].f = t.dist;
            put(q + G_trace_endpos, t.end);
            put(q + G_trace_plane_normal, t.normal);
            break;
        }
        case FN_pointcontents:
            store_vector(scratch() + 0x60, v);
            q[1].f = (float)(int32_t)engine(0x80048184, scratch() + 0x60, 0, 0, 0);
            break;
        case FN_walkmove:
            q[1].f = walk(self, v.x, q[7].f);
            break;
        case FN_movetogoal: {
            Vec delta = sub(vec(entity(e[E_goalentity].u) + E_origin), vec(e + E_origin));
            e[E_ideal_yaw].f = heading(yaw(delta));
            turn(e);
            if (!walk(self, e[E_angles_y].f, v.x)) {
                float side = (seed & 1) ? 45 : -45;
                if (!walk(self, e[E_angles_y].f + side, v.x))
                    walk(self, e[E_angles_y].f - side, v.x);
            }
            break;
        }
        case FN_droptofloor: {
            Vec start = vec(e + E_origin);
            Trace t = trace(start, sub(start, (Vec){0, 0, 256}), vec(e + E_mins), vec(e + E_maxs), self, 0);
            q[1].f = !t.all && t.fraction < 1;
            if (q[1].f)
                origin(e, t.end);
            break;
        }
        case FN_cvar: {
            const char *s = qstring(a);
            q[1].f = !strcmp(s, "sv_gravity")    ? 800
                     : !strcmp(s, "sv_maxspeed") ? 320
                     : !strcmp(s, "skill")       ? q[G_skill].f
                                                 : 0;
            break;
        }
        case FN_SelectSpawnPoint:
            q[1].u = BOT;
            break;
        case FN_W_FireAxe:
        case FN_W_FireShotgun:
        case FN_W_FireSuperShotgun:
        case FN_W_FireSpikes:
        case FN_W_FireGrenade:
        case FN_W_FireRocket:
        case FN_W_FireLightning:
        case FN_FireBullets:
            fire();
            break;
        case FN_ftos:
            q[1].u = 0;
            break;
        /* The cartridge owns score, player damage, presentation and level transitions. */
        case FN_spawn_tfog:
        case FN_spawn_tdeath:
        case FN_sound:
        case FN_dprint:
        case FN_bprint:
        case FN_sprint:
        case FN_NextLevel:
        case FN_T_Damage:
        case FN_SuperDamageSound:
        case FN_PainSound:
        case FN_DeathSound:
        case FN_button_touch:
        case FN_GibPlayer:
        case FN_CopyToBodyQue:
        case FN_DropBackpack:
        case FN_printIntro:
            break;
        case FN_error:
        case FN_objerror:
            recomp_fail(qstring(a), fn);
            break;
        default:
            recomp_fail("unbound ReaperBot native callback", fn);
    }
}

static void invoke(unsigned fn) {
    recomp_game_require(fn && fn < Q_FUNCTIONS && depth < 96, "invalid ReaperBot callback", fn);
    depth++;
    if (code[fn])
        code[fn]();
    else
        builtin(fn);
    depth--;
}

static void reset_level(void) {
    memcpy(q, initial, sizeof(q));
    memset(fields, 0, sizeof(fields));
    memset(used, 0, sizeof(used));
    limit = ROM_LIMIT;
    alive = false;
    attack = jump = false;
    move_speed = up_speed = 0;
    seed = 81;
    map_string_count = 0;
    human_shot_time = 0;
    last_health = 0;
    q[G_deathmatch].f = 1;
    q[G_skill].f = 1;
    q[G_NUMBOTS].f = 1;
    player_string = string_id("player");
    bot_string = string_id("dmbot");
    for (unsigned i = 1; i < 77; i++) {
        unsigned p = recomp_load32(runtime, 0x8006d174 + 8 * i);
        char name[64] = {0};
        for (unsigned j = 0; j + 1 < sizeof(name); j++)
            if (!(name[j] = (char)recomp_load8(runtime, p + j)))
                break;
        class_strings[i] = string_id(i == 4 || i == 5 ? "door" : i == 8 ? "plat" : name);
        class_items[i] = NULL;
        for (unsigned j = 0; j < sizeof(items) / sizeof(*items); j++)
            if (!strcmp(items[j].name, name)) {
                class_items[i] = &items[j];
                break;
            }
    }
    invoke(FN_noisetarget);
    q[G_NOISEQUEUE].u = q[1].u;
    invoke(FN_setBotGravity);
}

static unsigned half(unsigned p, unsigned off) {
    return recomp_load16(runtime, p + off);
}

static void sync_entity(unsigned id) {
    unsigned p = guest(id);
    Word *e = entity(id);
    if (recomp_load32(runtime, p)) {
        used[id] = false;
        return;
    }
    unsigned cls = half(p, 0x2b0);
    unsigned classname = id == BOT ? bot_string : id == 1 ? player_string : cls < 77 ? class_strings[cls] : 0;
    bool fresh = !used[id] || e[E_classname].u != classname;
    if (fresh)
        memset(e, 0, Q_FIELDS * sizeof(*e));
    used[id] = true;
    e[E_classname].u = classname;
    e[E_solid].f = half(p, 0x2a6);
    e[E_movetype].f = half(p, 0x2a8);
    e[E_flags].f = (float)recomp_load32(runtime, p + 0x280);
    e[E_spawnflags].f = (float)recomp_load32(runtime, p + 0x284);
    put(e + E_mins, read_vector(p + 0x9c));
    put(e + E_maxs, read_vector(p + 0xa8));
    Vec position = read_vector(p + 0x54);
    if (id == 1) {
        /* botaim and leadtarget use the observed displacement of the human client. */
        bool discontinuity = fresh || e[E_health].f <= 0 || e[E_teleport_time].f != real(p + 0x1cc);
        put(e + E_oldorigin, discontinuity ? position : vec(e + E_origin));
        e[E_show_hostile].f = real(p + 0x234);
    }
    origin(e, position);
    put(e + E_velocity, read_vector(p + 0x6c));
    put(e + E_angles, read_vector(p + 0x78));
    put(e + E_view_ofs, read_vector(p + 0xc0));
    put(e + E_v_angle, read_vector(p + Q_CTL_PITCH));
    e[E_health].f = real(p + Q_CTL_HEALTH);
    e[E_max_health].f = real(p + 0x1c8);
    e[E_armorvalue].f = real(p + 0x1d4);
    e[E_armortype].f = real(p + 0x1d0);
    e[E_takedamage].f = half(p, 0x2a2);
    e[E_deadflag].f = half(p, 0x2a0);
    e[E_items].f = (float)recomp_load32(runtime, p + 0x278);
    e[E_weapon].f = half(p, 0x2b4);
    e[E_currentammo].f = half(p, 0x2ba);
    e[E_ammo_shells].f = half(p, 0x2bc);
    e[E_ammo_nails].f = half(p, 0x2be);
    e[E_ammo_rockets].f = half(p, 0x2c0);
    e[E_ammo_cells].f = half(p, 0x2c2);
    e[E_invincible_finished].f = real(p + 0x204);
    e[E_invisible_finished].f = real(p + 0x208);
    e[E_radsuit_finished].f = real(p + 0x210);
    e[E_super_damage_finished].f = real(p + 0x20c);
    e[E_waterlevel].f = real(p + 0x1d8);
    e[E_watertype].f = (int16_t)half(p, 0x29c);
    e[E_air_finished].f = real(p + 0x240);
    e[E_teleport_time].f = real(p + 0x1cc);
    e[E_frags].f = (int16_t)half(p, 0x2b2);
    e[E_groundentity].u = entity_id(recomp_load32(runtime, p + 0x144));
    e[E_modelindex].f = half(p, 0x2aa);
    put(e + E_absmin, read_vector(p + 0x3c));
    put(e + E_absmax, read_vector(p + 0x48));
    if (id <= BOT)
        return;
    e[E_owner].u = entity_id(recomp_load32(runtime, p + 0x158));
    e[E_target].u = map_string(recomp_load32(runtime, p + 0x170));
    e[E_targetname].u = map_string(recomp_load32(runtime, p + 0x174));
    e[E_state].f = half(p, 0x28e);
    e[E_aflag].f = half(p, 0x292);
    e[E_healtype].f = half(p, 0x28c);
    put(e + E_pos1, read_vector(p + 0x120));
    put(e + E_pos2, read_vector(p + 0x12c));
    put(e + E_movedir, read_vector(p + 0x138));
    e[E_istrigger].f = cls == 63 || cls == 64 || cls == 65 || cls == 67 || cls == 68;
    if (cls == 5) {
        e[E_touch].u = FN_secret_touch;
        e[E_use].u = FN_fd_secret_use;
    }
    const struct ItemBinding *item = cls < 77 ? class_items[cls] : NULL;
    if (item) {
        e[E_th_weight].u = item->weight;
        e[E_th_cache].u = item->cache;
        e[E_th_update].u = item->update;
        if (cls == 24) {
            e[E_healamount].f = real(p + 0x26c);
            if (e[E_healamount].f < 100)
                e[E_th_cache].u = e[E_th_update].u = 0;
        }
    }
}

static void touch_paths(unsigned player) {
    Word *p = entity(player);
    for (unsigned i = ROM_LIMIT; i < limit; i++) {
        if (!used[i])
            continue;
        Word *node = entity(i);
        unsigned touch = node[E_touch].u;
        if (touch != FN_t_botpath && touch != FN_t_botmovetarget)
            continue;
        if (touch == FN_t_botpath && node[E_pathtype].f == q[G_CARRIED].f)
            continue;
        bool overlaps = true;
        for (int k = 0; k < 3; k++)
            if (node[E_absmin + k].f > p[E_absmax + k].f || node[E_absmax + k].f < p[E_absmin + k].f)
                overlaps = false;
        if (overlaps) {
            q[G_self].u = i;
            q[G_other].u = player;
            invoke(touch);
        }
    }
    q[G_self].u = player;
    q[G_other].u = 0;
}

static void tick(float time) {
    Word *bot = entity(BOT);
    q[G_time].f = time;
    q[G_frametime].f = fmaxf(0, time - last_time);
    last_time = time;
    q[G_self].u = BOT;
    if (!alive) {
        bot[E_skil].f = q[G_skill].f;
        invoke(FN_PutBotInServer);
        sync_entity(BOT);
        aim_yaw = bot[E_v_angle_y].f;
        aim_pitch = bot[E_v_angle_x].f;
        last_health = bot[E_health].f;
        alive = true;
    }
    if (bot[E_health].f < last_health) {
        q[4].u = 1;
        q[7].f = last_health - bot[E_health].f;
        invoke(FN_bot_pain);
    }
    last_health = bot[E_health].f;
    Word *human = entity(1);
    Word *noise = entity(q[G_NOISEQUEUE].u);
    if (noise[E_nextthink].f > 0 && time >= noise[E_nextthink].f) {
        q[G_self].u = q[G_NOISEQUEUE].u;
        noise[E_nextthink].f = 0;
        invoke(FN_removenoise);
    }
    if (human[E_health].f > 0) {
        q[G_self].u = 1;
        float shot_time = real(guest(1) + 0x1fc);
        if (shot_time > human_shot_time && (recomp_load32(runtime, guest(1) + Q_CTL_ENTITY_BUTTONS) & 1)) {
            q[4].u = 1;
            q[7].u = 1;
            invoke(FN_signalnoise);
        }
        human_shot_time = shot_time;
        if (!human[E_movetarget].u)
            invoke(FN_NewCarriedPath);
        invoke(FN_CheckDropPath);
        if (q[1].f)
            invoke(FN_DropBotPath);
        Word *path = entity(human[E_movetarget].u);
        path[E_flags] = human[E_flags];
        origin(path, vec(human + E_origin));
        touch_paths(1);
    }
    touch_paths(BOT);
    unsigned think = bot[E_think].u;
    if (!think || time < bot[E_nextthink].f)
        return;
    Vec start = vec(bot + E_origin);
    bot[E_nextthink].f = 0;
    attack = false;
    jump = false;
    invoke(think);
    Vec delta = sub(vec(bot + E_origin), start);
    float dt = fmaxf(0.05f, bot[E_nextthink].f - time);
    move_yaw = yaw(delta);
    move_speed = fminf(320, hypotf(delta.x, delta.y) / dt);
    Vec velocity = vec(bot + E_velocity);
    jump = velocity.z > 100 && ((int)bot[E_flags].f & 512);
    if (jump && move_speed == 0) {
        move_speed = fminf(320, hypotf(velocity.x, velocity.y));
        move_yaw = yaw(velocity);
    }
    up_speed = bot[E_waterlevel].f >= 2 ? fminf(320, fmaxf(-320, delta.z / dt + velocity.z)) : 0;
    if (!attack) {
        aim_yaw = bot[E_angles_y].f;
        aim_pitch = 0;
    }
}

bool quake_reaper_command(Runtime *rt, MipsContext *ctx, RecompFunction original) {
    unsigned client = Q_CTL_CLIENTS + Q_CTL_CLIENT_STRIDE;
    if (!enabled || (uint32_t)mips_reg_ra(ctx) != Q_CTL_COMMAND_RETURN)
        return false;
    if (recomp_load32(rt, Q_CTL_PLAYERS) != 2) {
        base = 0;
        return false;
    }
    if (recomp_load32(rt, Q_CTL_PHASE) || recomp_load32(rt, Q_CTL_INTERMISSION))
        return false;
    if (recomp_load32(rt, Q_CTL_CURRENT_CLIENT) != client)
        return false;
    unsigned p = recomp_load32(rt, client + Q_CTL_ENTITY_POINTER), pool_base = recomp_load32(rt, 0x8008e20c);
    unsigned n = recomp_load32(rt, 0x8008e204);
    if (n < 3 || n > ROM_LIMIT || pool_base < 0x80000000 || pool_base > 0x80000000u + rt->rdram_size - n * 0x2d0 ||
        p != pool_base + BOT * 0x2d0 || recomp_load32(rt, Q_CTL_CURRENT_ENTITY) != p)
        return false;
    original(rt, ctx);
    runtime = rt;
    context = ctx;
    float time = real(0x8008d08c);
    if (!isfinite(time))
        return true;
    if (pool_base != base || time + 0.1f < last_time) {
        base = pool_base;
        reset_level();
        last_time = time;
    }
    count = n;
    for (unsigned i = 0; i < count; i++)
        sync_entity(i);
    Word *bot = entity(BOT);
    unsigned cmd = client + Q_CTL_COMMAND, flags = 0;
    if (bot[E_health].f <= 0 || bot[E_deadflag].f) {
        if (alive) {
            unsigned carried = bot[E_movetarget].u;
            if (carried >= ROM_LIMIT && carried < limit && entity(carried)[E_pathtype].f == q[G_CARRIED].f)
                used[carried] = false;
            bot[E_movetarget].u = 0;
        }
        alive = false;
        move_speed = up_speed = 0;
        attack = jump = false;
        flags = ((unsigned)(time * 4) & 1) ? 1 : 0;
    } else {
        tick(time);
        float angle = (move_yaw - aim_yaw) * radians;
        store_real(cmd + Q_CTL_FORWARD, move_speed * cosf(angle));
        store_real(cmd + Q_CTL_SIDE, -move_speed * sinf(angle));
        store_real(cmd + Q_CTL_UP, up_speed);
        float pitch = fmaxf(-70, fminf(80, aim_pitch));
        store_real(cmd + Q_CTL_DELTA_YAW, remainderf(aim_yaw - real(p + Q_CTL_YAW), 360));
        store_real(cmd + Q_CTL_DELTA_PITCH, pitch - real(p + Q_CTL_PITCH));
        store_real(p + Q_CTL_YAW, aim_yaw);
        store_real(p + Q_CTL_PITCH, pitch);
        if (attack)
            flags |= 1;
        if (jump)
            flags |= 4;
        unsigned weapon = (unsigned)bot[E_weapon].f, held = half(p, 0x2b4);
        if (weapon != held && weapon && (weapon & (unsigned)bot[E_items].f)) {
            /* The cartridge selects the view model and ammo from its current player. */
            uint32_t saved = recomp_load32(rt, 0x8008d060);
            recomp_store32(rt, 0x8008d060, p);
            recomp_store16(rt, p + 0x2b4, weapon);
            engine(0x80020f60, 0, 0, 0, 0);
            recomp_store32(rt, 0x8008d060, saved);
        }
    }
    recomp_store32(rt, cmd + Q_CTL_FLAGS, flags);
    recomp_store32(rt, cmd + Q_CTL_PREVIOUS, flags);
    recomp_store32(rt, p + Q_CTL_ENTITY_BUTTONS, flags);
    return true;
}
#endif

/* The ROM calls these touch routines even when a full inventory prevents a pickup.
 * Feed its accepted pickups into the original carried-path and item cache callbacks. */
void quake_reaper_pickup_hook(Runtime *rt, MipsContext *ctx, RecompFunction original) {
#ifdef QUAKE_REAPER_PROGRAM
    if (enabled && alive && rt == runtime && base && base == recomp_load32(rt, 0x8008e20c) &&
        recomp_load32(rt, Q_CTL_PLAYERS) == 2) {
        unsigned pickup = entity_id(recomp_load32(rt, 0x8008d060)), player = entity_id(recomp_load32(rt, 0x8008d064));
        if (pickup > BOT && player && player <= BOT && used[pickup] && half(guest(pickup), 0x2a6)) {
            original(rt, ctx);
            if (half(guest(pickup), 0x2a6) && !recomp_load32(rt, guest(pickup)))
                return;
            MipsContext *saved = context;
            context = ctx;
            q[G_self].u = pickup;
            q[G_other].u = player;
            if (player == BOT)
                invoke(FN_bot_toucheditem);
            unsigned carried = entity(player)[E_movetarget].u;
            unsigned upstream = entity(carried)[E_movetarget].u;
            if (carried && upstream && entity(pickup)[E_th_cache].u) {
                q[4].u = carried;
                q[7].u = upstream;
                q[10].f = 0;
                q[13].u = pickup;
                invoke(FN_cacheRoute);
            }
            q[G_other].u = 0;
            q[G_self].u = BOT;
            context = saved;
            return;
        }
    }
#endif
    original(rt, ctx);
}
