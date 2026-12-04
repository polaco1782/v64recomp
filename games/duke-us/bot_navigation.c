#include "bot_navigation.h"
#include "duke_bot_config.h"
#include "duke_input_config.h"
#include "duke_music_config.h"
#include "runtime_debug.h"
#include <math.h>
#include <stdlib.h>
#ifdef RECOMP_DEBUG
#include <stdio.h>
#endif
#include <string.h>

enum { MaxSectors = 657, MaxWalls = 3712, MaxSprites = 2000, MaxCorners = 64 };

typedef struct {
    double x, y;
} Point;

typedef struct {
    int first, count;
} WallRange;

typedef enum { NoFeature, WallSwitch, SpriteSwitch, Secret } FeatureKind;

typedef struct {
    FeatureKind kind;
    int id, sector;
    Point at;
    unsigned group;
} Feature;

typedef struct {
    FeatureKind kind;
    int id;
    unsigned group, until;
} SwitchVisit;

typedef struct {
    bool active, driving, combat;
    int sector, item, wall, door_wall, level, target;
    unsigned tick, decision, progress;
    double best_distance;
    Point waypoint;
    Feature feature;
    SwitchVisit used[8];
    unsigned next_visit, random, rest_check, crouch_until, camp_until, next_door_use;
    int camp_sector, previous_hp;
#ifdef RECOMP_DEBUG
    Feature pressed;
    int pressed_tile;
    unsigned secrets_found;
#endif
#ifdef RECOMP_DEBUG
    int destination, pickup_tile;
    unsigned sample_tick, report_tick;
    char last_report[320];
#endif
    unsigned visited[MaxSectors], retry_wall[MaxWalls], retry_item[MaxSprites];
} Navigation;

static Navigation brains[DUKE_BOT_MAX_PLAYERS];

static Point plus(Point a, Point b) {
    return (Point){a.x + b.x, a.y + b.y};
}

static Point minus(Point a, Point b) {
    return (Point){a.x - b.x, a.y - b.y};
}

static Point scale(Point a, double k) {
    return (Point){a.x * k, a.y * k};
}

static double cross(Point a, Point b) {
    return a.x * b.y - a.y * b.x;
}

static double length(Point a) {
    return hypot(a.x, a.y);
}

static Point left(Point a) {
    return (Point){-a.y, a.x};
}

static Point unit(Point a) {
    double len = length(a);
    return len > 0 ? scale(a, 1 / len) : (Point){0, 0};
}

static Point position(Runtime *rt, uint32_t addr) {
    return (Point){(int32_t)recomp_load32(rt, addr), (int32_t)recomp_load32(rt, addr + 4)};
}

static uint32_t sector_address(int sector) {
    return DUKE_BOT_SECTORS + 48u * sector;
}

static uint32_t wall_address(int wall) {
    return DUKE_BOT_WALLS + DUKE_BOT_WALL_SIZE * wall;
}

static uint32_t item_address(int item) {
    return DUKE_BOT_SPRITES + DUKE_BOT_SPRITE_SIZE * item;
}

static WallRange sector_walls(Runtime *rt, int sector) {
    uint32_t s = sector_address(sector);
    WallRange r = {recomp_load16(rt, s + DUKE_BOT_FIRST_WALL), recomp_load16(rt, s + DUKE_BOT_WALL_COUNT)};
    return r.first + r.count <= MaxWalls ? r : (WallRange){0, 0};
}

static bool endpoints(Runtime *rt, int wall, Point *a, Point *b) {
    if ((unsigned)wall >= MaxWalls)
        return false;
    uint32_t w = wall_address(wall);
    unsigned end = recomp_load16(rt, w + DUKE_BOT_WALL_END);
    if (end >= MaxWalls)
        return false;
    *a = position(rt, w);
    *b = position(rt, wall_address(end));
    return true;
}

static bool door(Runtime *rt, int sector) {
    unsigned tag = recomp_load16(rt, sector_address(sector) + 24) & 0x3fff;
    return tag == 9 || (tag >= 15 && tag <= 23) || tag == 25 || tag == 26 || tag == 29;
}

static double surface_z(Runtime *rt, int sector, Point at, bool floor) {
    uint32_t s = sector_address(sector);
    double z = (int32_t)recomp_load32(rt, s + (floor ? 4 : 0));
    Point a, b;
    if ((recomp_load16(rt, s + (floor ? 14 : 12)) & 2) &&
        endpoints(rt, recomp_load16(rt, s + DUKE_BOT_FIRST_WALL), &a, &b)) {
        int slope = (int16_t)recomp_load16(rt, s + (floor ? 22 : 18));
        z += slope * cross(unit(minus(b, a)), minus(at, a)) / 256.0;
    }
    return z;
}

static bool traversable(Runtime *rt, int sector, int dest, int wall, unsigned fuel) {
    Point a, b;
    if ((recomp_load16(rt, wall_address(wall) + 14) & 1) || !endpoints(rt, wall, &a, &b) || length(minus(a, b)) < 344)
        return false;
    if (door(rt, dest) && (recomp_load16(rt, sector_address(dest) + 24) & 0x4000))
        return false;
    if (door(rt, dest) || door(rt, sector))
        return true;
    Point mid = scale(plus(a, b), 0.5);
    double from = surface_z(rt, sector, mid, true), to = surface_z(rt, dest, mid, true);
    double rise = from - to;
    // A fueled jetpack can reach a taller ledge if both sectors share an opening.
    // Allow eight units of climb per tick and reserve fuel for takeoff and crossing.
    if (rise > 40 * 256 && fuel > 20 && rise < (fuel - 20) * (8 * 256) &&
        (recomp_load16(rt, sector_address(sector) + 24) & 0x3fff) != 2)
        return to - fmax(surface_z(rt, sector, mid, false), surface_z(rt, dest, mid, false)) >= 60 * 256;
    // At normal height Duke steps up 18 units. Higher steps require a jump,
    // which processinput only starts with more than 56 units of headroom.
    if (rise > 18 * 256 && from - surface_z(rt, sector, mid, false) <= 56 * 256)
        return false;
    int tag = recomp_load16(rt, sector_address(dest) + 24) & 0x3fff;
    return rise <= 40 * 256 && (rise >= -96 * 256 || tag == 1 || tag == 2) &&
           to - surface_z(rt, dest, mid, false) >= 28 * 256;
}

// Construct only the first crossing and depth for each reachable sector. The
// board's live wall flags, lifts and door heights can change during a match.
typedef struct {
    int16_t first[MaxSectors], depth[MaxSectors], door_wall[MaxSectors];
} Routes;

static void find_routes(Runtime *rt, int start, int sectors, const Navigation *n, unsigned fuel, Routes *r) {
    int16_t queue[MaxSectors];
    memset(r->depth, -1, sizeof(r->depth));
    r->depth[start] = 0;
    r->first[start] = r->door_wall[start] = -1;
    queue[0] = start;
    int end = 1;
    for (int i = 0; i < end; i++) {
        int here = queue[i];
        WallRange range = sector_walls(rt, here);
        for (int w = range.first; w < range.first + range.count; w++) {
            unsigned next = recomp_load16(rt, wall_address(w) + DUKE_BOT_NEIGHBOR);
            if (next >= (unsigned)sectors || r->depth[next] >= 0 || n->retry_wall[w] > n->tick ||
                !traversable(rt, here, next, w, fuel))
                continue;
            r->depth[next] = r->depth[here] + 1;
            r->first[next] = here == start ? w : r->first[here];
            // A thin trim sector may fit between Duke and the door, but be
            // too narrow to stand in before pressing Use.
            r->door_wall[next] = r->door_wall[here];
            if (r->door_wall[next] < 0 && r->depth[next] <= 3 && r->first[next] >= 0 && door(rt, next))
                r->door_wall[next] = w;
            queue[end++] = (int16_t)next;
        }

        // A negative crossing below -1 identifies the source transport sprite.
        int sprite = (int16_t)recomp_load16(rt, DUKE_BOT_SECTOR_SPRITES + 2u * here);
        for (int links = 0; (unsigned)sprite < MaxSprites && links < MaxSprites; links++) {
            uint32_t src = item_address(sprite);
            if (recomp_load16(rt, src + 18) == 9 && recomp_load16(rt, src + 30) == 7 &&
                n->retry_item[sprite] <= n->tick) {
                unsigned owner = recomp_load16(rt, src + 22);
                if (owner < MaxSprites && owner != (unsigned)sprite) {
                    unsigned dest = recomp_load16(rt, item_address(owner) + DUKE_BOT_SPRITE_SECTOR);
                    if (dest < (unsigned)sectors && r->depth[dest] < 0) {
                        r->first[dest] = here == start ? -2 - sprite : r->first[here];
                        r->depth[dest] = r->depth[here] + 1;
                        r->door_wall[dest] = r->door_wall[here];
                        queue[end++] = (int16_t)dest;
                    }
                }
            }
            sprite = (int16_t)recomp_load16(rt, DUKE_BOT_NEXT_SPRITE + 2u * sprite);
        }
    }
}

typedef struct {
    int hp, weapon, ammo, armor, medkit;
    unsigned owned, steroids, fuel;
} Needs;

static int pickup_value(int tile, const Needs *n) {
    switch (tile) {
        case 51:
        case 52:
        case 100: // Cola, six-pack, atomic health.
            if (n->hp >= 90)
                return 0;
            return (100 - n->hp) * (tile == 51 ? 2 : 3);
        case 53: // Carry a first-aid kit for the next fight.
            return n->medkit < 25 ? 85 : 0;
        case 55: // Steroids, jetpack.
            return n->steroids == 0 ? 48 : 0;
        case 57:
            return n->fuel == 0 ? 80 : 0;
        case 54:
            return n->armor < 55 ? 90 - n->armor : 0;
        case 22: // Chaingun, shotgun, missile launcher, freezer, shrinker and RPG.
        case 28:
        case 23:
        case 24:
        case 25:
        case 29: {
            static const uint8_t slot[30] = {[22] = 3, [28] = 2, [23] = 4, [24] = 10, [25] = 6, [29] = 8};
            if (n->owned & (1u << slot[tile]))
                return 0;
            if (n->owned & ((1u << 2) | (1u << 3)))
                return 35;
            return tile == 22 || tile == 28 ? 200 : 125;
        }
        case 40:
        case 41:
        case 49:
        case 37:
        case 42:
        case 44:
        case 45:
        case 46:
        case 47: {
            static const uint8_t ammo_slot[50] = {[37] = 10, [40] = 1, [41] = 3, [42] = 8, [45] = 7,
                                                  [44] = 4,  [46] = 6, [47] = 5, [49] = 2};
            int slot = ammo_slot[tile];
            return slot == n->weapon && n->ammo < 12 ? 180 - 8 * n->ammo : 0;
        }
        default:
            return 0;
    }
}

// checkhitswitch accepts both wall and sprite controls. Their art changes
// when operated. A correctly set combination switch should keep its position.
static bool switch_tile(unsigned tile, unsigned hitag, unsigned palette, unsigned keys) {
    if (tile == 130 || tile == 170) {
        unsigned key = palette == 0 ? 1 : palette == 21 ? 2 : palette == 23 ? 4 : 0;
        return (keys & key) != 0;
    }
    if ((tile & ~1u) == 162 || (tile & ~1u) == 166 || (tile & ~1u) == 1142)
        return (tile & 1) != hitag;
    return (tile >= 132 && tile <= 141) || (tile >= 146 && tile <= 149) || (tile >= 164 && tile <= 165) ||
           (tile >= 168 && tile <= 169) || (tile >= 712 && tile <= 713) || (tile >= 860 && tile <= 865) ||
           (tile >= 1111 && tile <= 1112) || (tile >= 1122 && tile <= 1123);
}

static bool tagged_door(unsigned tile) {
    return (tile >= 150 && tile <= 159) || tile == 395 || (tile >= 447 && tile <= 449) || tile == 717 || tile == 781 ||
           tile == 1102 || tile == 1144 || tile == 1169 || tile == 1178 || tile == 1179 || tile == 4391;
}

static void defer_feature(Navigation *n, unsigned duration) {
    n->used[n->next_visit++ % 8] = (SwitchVisit){n->feature.kind, n->feature.id, n->feature.group, n->tick + duration};
}

static unsigned switch_group(unsigned tile, unsigned tag) {
    // Puzzle switches sharing a tag still have to be set individually.
    return (tile & ~1u) == 162 || (tile & ~1u) == 166 || (tile & ~1u) == 1142 ? 0 : tag;
}

static bool deferred(const Navigation *nav, Feature candidate) {
    for (unsigned b = 0; b < DUKE_BOT_MAX_PLAYERS; b++) {
        if (!brains[b].active || brains[b].level != nav->level || nav->tick - brains[b].tick > 32)
            continue;
        for (unsigned i = 0; i < 8; i++) {
            SwitchVisit v = brains[b].used[i];
            if (v.until > nav->tick &&
                ((v.kind == candidate.kind && v.id == candidate.id) || (candidate.group && candidate.group == v.group)))
                return true;
        }
    }
    return false;
}

static void consider_feature(Navigation *nav, Feature candidate, int depth, Point from, double *score, Feature *best) {
    if (deferred(nav, candidate))
        return;
    double value = candidate.kind == Secret ? 110 : 95;
    double utility = value / (1 + 0.55 * depth + length(minus(candidate.at, from)) / 4096);
    if (candidate.kind == nav->feature.kind && candidate.id == nav->feature.id)
        utility *= 1.4;
    if (utility > *score) {
        *score = utility;
        *best = candidate;
    }
}

static int choose_goal(Runtime *rt, Navigation *nav, const Routes *routes, int sectors, Point from, const Needs *needs,
                       bool healing, bool pursuing, bool use_features, unsigned keys) {
    Feature feature = {0};
    int best = -1;
    // Stay on an opponent when a distant, marginal upgrade is the only supply.
    double score = pursuing ? 14 : 0;
    for (int sect = 0; sect < sectors; sect++) {
        if (routes->depth[sect] < 0)
            continue;
        if (use_features) {
            WallRange r = sector_walls(rt, sect);
            bool secret =
                routes->depth[sect] > 0 && recomp_load16(rt, sector_address(sect) + 24) == DUKE_BOT_SECRET_TAG;
            for (int w = r.first; w < r.first + r.count; w++) {
                uint32_t addr = wall_address(w);
                unsigned tag = recomp_load16(rt, addr + DUKE_BOT_WALL_TAG);
                bool entrance = secret && w == r.first;
                if (!entrance && (!tag || tag == DUKE_BOT_EXIT_TAG))
                    continue;
                unsigned tile = recomp_load16(rt, addr + DUKE_BOT_WALL_TILE);
                if (!entrance && !tagged_door(tile) &&
                    !switch_tile(tile, recomp_load16(rt, addr + 22), recomp_load8(rt, addr + 29), keys))
                    continue;
                Point a, b;
                if (endpoints(rt, w, &a, &b))
                    consider_feature(nav,
                                     (Feature){entrance ? Secret : WallSwitch, entrance ? sect : w, sect,
                                               scale(plus(a, b), 0.5), entrance ? 0 : switch_group(tile, tag)},
                                     routes->depth[sect], from, &score, &feature);
            }
        }
        int item = (int16_t)recomp_load16(rt, DUKE_BOT_SECTOR_SPRITES + 2u * sect);
        for (int links = 0; item >= 0 && item < MaxSprites && links < MaxSprites; links++) {
            uint32_t spr = item_address(item);
            int tile = recomp_load16(rt, spr + DUKE_BOT_TILE);
            unsigned tag = recomp_load16(rt, spr + DUKE_BOT_SPRITE_TAG);
            if (use_features && tag && tag != DUKE_BOT_EXIT_TAG && !(recomp_load16(rt, spr + 12) & 0x8000) &&
                switch_tile(tile, recomp_load16(rt, spr + 32), recomp_load8(rt, spr + 37), keys))
                consider_feature(nav, (Feature){SpriteSwitch, item, sect, position(rt, spr), switch_group(tile, tag)},
                                 routes->depth[sect], from, &score, &feature);
            int value = pickup_value(tile, needs);
            if (healing && tile != 51 && tile != 52 && tile != 100)
                value = 0;
            if (value && nav->retry_item[item] <= nav->tick && !(recomp_load16(rt, spr + 12) & 0x8000) &&
                recomp_load8(rt, spr + 39) && recomp_load8(rt, spr + 40)) {
                double distance = length(minus(position(rt, spr), from));
                double utility = value / (1.0 + 0.45 * routes->depth[sect] + distance / 4096.0);
                if (item == nav->item)
                    utility *= 1.4;
                if (utility > score) {
                    score = utility;
                    best = item;
                    feature = (Feature){0};
                }
            }
            item = (int16_t)recomp_load16(rt, DUKE_BOT_NEXT_SPRITE + 2u * item);
        }
    }
    nav->feature = feature;
    return feature.kind == NoFeature ? best : -1;
}

// A sector can bend around solid scenery or contain islands. Test a corridor
// in the horizontal polygon, then route around inward corners when necessary.
typedef struct {
    Point a, b;
    bool solid;
} Edge;

enum { MaxLocalWalls = 256 };

typedef struct {
    Edge edges[MaxLocalWalls];
    int count;
} Polygon;

static bool intersects(Point a, Point b, Edge edge) {
    Point d = minus(b, a), e = minus(edge.b, edge.a);
    double den = cross(d, e);
    if (fabs(den) < 0.00001)
        return false;
    Point v = minus(edge.a, a);
    double t = cross(v, e) / den, u = cross(v, d) / den;
    return t > 0.00001 && t <= 1 && u >= 0 && u <= 1;
}

static bool inside(const Polygon *p, Point v) {
    bool in = false;
    for (int i = 0; i < p->count; i++) {
        Edge e = p->edges[i];
        if ((e.a.y > v.y) != (e.b.y > v.y) && v.x < (e.b.x - e.a.x) * (v.y - e.a.y) / (e.b.y - e.a.y) + e.a.x)
            in = !in;
    }
    return in;
}

static bool corridor(const Polygon *p, Point a, Point b) {
    Point width = scale(left(unit(minus(b, a))), 144);
    Point l = plus(a, width), r = minus(a, width), l2 = plus(b, width), r2 = minus(b, width);
    for (int i = 0; i < p->count; i++)
        if (intersects(a, b, p->edges[i]) ||
            (p->edges[i].solid && (intersects(l, l2, p->edges[i]) || intersects(r, r2, p->edges[i]))))
            return false;
    return true;
}

static bool waypoint(Runtime *rt, int sector, Point from, Point goal, Point *out) {
    WallRange walls = sector_walls(rt, sector);
    if (!walls.count || walls.count > MaxLocalWalls)
        return false;
    Polygon poly = {.count = walls.count};
    for (int i = 0; i < walls.count; i++) {
        uint32_t wall = wall_address(walls.first + i);
        poly.edges[i].solid =
            (int16_t)recomp_load16(rt, wall + DUKE_BOT_NEIGHBOR) < 0 || (recomp_load16(rt, wall + 14) & 1);
        if (!endpoints(rt, walls.first + i, &poly.edges[i].a, &poly.edges[i].b))
            return false;
    }
    if (!inside(&poly, goal))
        return false;
    if (corridor(&poly, from, goal)) {
        *out = goal;
        return true;
    }
    Point nodes[MaxCorners + 2] = {from, goal};
    int count = 2;
    for (int i = 0; i < poly.count; i++) {
        int next = (int)recomp_load16(rt, wall_address(walls.first + i) + DUKE_BOT_WALL_END) - walls.first;
        if (next < 0 || next >= poly.count)
            continue;
        Edge a = poly.edges[i], b = poly.edges[next];
        Point u = unit(minus(a.b, a.a)), v = unit(minus(b.b, b.a));
        if (cross(u, v) >= -0.001)
            continue;
        Point bisector = unit(left(plus(u, v)));
        double projected = cross(u, bisector);
        if (projected < 0.1)
            continue;
        Point candidate = plus(a.b, scale(bisector, 260 / projected));
        if (inside(&poly, candidate)) {
            if (count == MaxCorners + 2)
                return false;
            nodes[count++] = candidate;
        }
    }
    // Dijkstra over visible corner pairs. Carry the first hop along the path.
    bool done[MaxCorners + 2] = {false};
    double cost[MaxCorners + 2];
    int first[MaxCorners + 2] = {0};
    for (int i = 0; i < count; i++)
        cost[i] = HUGE_VAL;
    cost[0] = 0;
    for (;;) {
        int at = -1;
        double best = HUGE_VAL;
        for (int i = 0; i < count; i++)
            if (!done[i] && cost[i] < best) {
                at = i;
                best = cost[i];
            }
        if (at < 0)
            return false;
        if (at == 1) {
            *out = nodes[first[1]];
            return true;
        }
        done[at] = true;
        for (int i = 1; i < count; i++) {
            if (done[i])
                continue;
            double distance = best + length(minus(nodes[i], nodes[at]));
            if (distance < cost[i] && corridor(&poly, nodes[at], nodes[i])) {
                cost[i] = distance;
                first[i] = at ? first[at] : i;
            }
        }
    }
}

void duke_bot_navigation_reset(unsigned bot) {
#ifdef RECOMP_DEBUG
    if (brains[bot].active)
        RECOMP_LOG("dukebot", "bot %u died, waiting to respawn", bot);
#endif
    brains[bot].active = false;
}

// Visit the nearest unexplored room first. Once the reachable rooms have
// been seen, return to the least recently visited one.
static int explore(const Navigation *n, const Routes *routes, int sectors) {
    int dest = -1;
    for (int s = 0; s < sectors; s++) {
        if (routes->depth[s] <= 0)
            continue;
        if (dest < 0 || n->visited[s] < n->visited[dest] ||
            (n->visited[s] == n->visited[dest] && routes->depth[s] < routes->depth[dest]))
            dest = s;
    }
    return dest;
}

static void retry_later(Navigation *n) {
    if (n->wall >= 0)
        n->retry_wall[n->wall] = n->tick + 1600;
    else if (n->wall < -1)
        n->retry_item[-2 - n->wall] = n->tick + 1600;
    else if (n->feature.kind != NoFeature)
        defer_feature(n, 1200);
    else if (n->item >= 0)
        n->retry_item[n->item] = n->tick + 1600;
}

static bool plan(Runtime *rt, Navigation *n, int sect, int sectors, Point from, int target, uint32_t opponent,
                 const Needs *needs, bool combat, unsigned keys) {
    Routes routes;
    find_routes(rt, sect, sectors, n, needs->fuel, &routes);
    int item = choose_goal(rt, n, &routes, sectors, from, needs, combat && needs->hp <= 45,
                           target >= 0 && target < sectors && routes.depth[target] >= 0,
                           !combat && needs->hp > 45 && needs->ammo >= 6, keys);
    n->item = item;
    n->wall = -1;
#ifdef RECOMP_DEBUG
    n->destination = -1;
    n->pickup_tile = item >= 0 ? recomp_load16(rt, item_address(item) + DUKE_BOT_TILE) : -1;
#endif
    if (combat && item < 0)
        return false;
    int dest = item >= 0 ? recomp_load16(rt, item_address(item) + DUKE_BOT_SPRITE_SECTOR) : target;
    if (n->feature.kind != NoFeature)
        dest = n->feature.sector;
    if (dest < 0 || dest >= sectors || routes.depth[dest] < 0)
        dest = explore(n, &routes, sectors);
#ifdef RECOMP_DEBUG
    n->destination = dest;
#endif
    if (dest < 0)
        return false;
    int wall = routes.first[dest];
    n->wall = wall;
    n->door_wall = routes.door_wall[dest];
    Point goal;
    if (wall >= 0) {
        Point a, b;
        if (!endpoints(rt, wall, &a, &b))
            return false;
        Point mid = scale(plus(a, b), 0.5), normal = left(unit(minus(b, a)));
        goal = plus(mid, scale(normal, 240));
        if (length(minus(goal, from)) < 420) {
            n->waypoint = minus(mid, scale(normal, 340));
        } else if (!waypoint(rt, sect, from, goal, &n->waypoint) &&
                   !waypoint(rt, sect, from, plus(mid, scale(normal, 32)), &n->waypoint))
            return false;
    } else if (wall == -1 && n->feature.kind != NoFeature) {
        Point to = minus(n->feature.at, from);
        goal = length(to) <= 400 ? from : minus(n->feature.at, scale(unit(to), 320));
        if (!waypoint(rt, sect, from, goal, &n->waypoint))
            return false;
    } else {
        goal = position(rt, wall < -1   ? item_address(-2 - wall)
                            : item >= 0 ? item_address(item)
                                        : opponent + DUKE_BOT_POS_X);
        if (!waypoint(rt, sect, from, goal, &n->waypoint))
            return false;
    }
    return true;
}

static int face(Runtime *rt, uint32_t cmd, uint32_t p, Point delta) {
    int angle = (int)lround(atan2(delta.y, delta.x) * (1024.0 / 3.14159265358979323846));
    int error = (int)((unsigned)(angle - (int)recomp_load16(rt, p + DUKE_INPUT_YAW) + 1024) & 2047) - 1024;
    recomp_store8(rt, cmd, (uint8_t)(int)fmax(-127, fmin(127, error / 3)));
    return error;
}

static void stop_moving(Runtime *rt, uint32_t cmd) {
    recomp_store16(rt, cmd + 2, 0);
    recomp_store16(rt, cmd + 4, 0);
}

static unsigned random_delay(Navigation *n, unsigned minimum, unsigned range) {
    n->random = n->random * 1664525u + 1013904223u;
    return minimum + (n->random >> 8) % range;
}

static bool rest(Runtime *rt, Navigation *n, uint32_t p, uint32_t cmd, int sect, int hp, int ammo, bool combat) {
    uint32_t s = sector_address(sect);
    unsigned tile = recomp_load16(rt, s + 20);
    bool dry_ground = recomp_load8(rt, p + DUKE_INPUT_GROUNDED) && recomp_load16(rt, s + 24) == 0 && tile != 200 &&
                      tile != 859 && tile != 1082 && tile != 4240 && tile != 4250;
    bool safe = dry_ground && !combat && hp >= 55 && hp >= n->previous_hp && ammo >= 6 && n->feature.kind == NoFeature;
    n->previous_hp = hp;
    if (n->camp_until && (!safe || sect != n->camp_sector || n->tick >= n->camp_until)) {
        n->camp_until = 0;
        n->decision = 0;
    }
    if (n->tick >= n->rest_check) {
        n->rest_check = n->tick + random_delay(n, 780, 1100);
        if (safe && n->sector == sect && random_delay(n, 0, 3) == 0) {
            n->camp_sector = sect;
            n->camp_until = n->tick + random_delay(n, 280, 380);
            n->driving = false;
        } else if (dry_ground) {
            n->crouch_until = n->tick + random_delay(n, 64, 120);
        }
    }
    if (n->camp_until) {
        stop_moving(rt, cmd);
        recomp_store8(rt, cmd, 0);
        uint32_t bits = recomp_load32(rt, cmd + 8);
        recomp_store32(rt, cmd + 8, (bits & ~(1u | (1u << 29))) | 2u);
        return true;
    }
    if (dry_ground && n->tick < n->crouch_until && !(recomp_load32(rt, cmd + 8) & 1))
        recomp_store32(rt, cmd + 8, recomp_load32(rt, cmd + 8) | 2);
    return false;
}

#ifdef RECOMP_DEBUG
static unsigned control_tile(Runtime *rt, Feature f) {
    return f.kind == WallSwitch ? recomp_load16(rt, wall_address(f.id) + DUKE_BOT_WALL_TILE)
                                : recomp_load16(rt, item_address(f.id) + DUKE_BOT_TILE);
}
#endif

static void choose_movement(Runtime *rt, unsigned bot, uint32_t cmd, bool combat, int sect, int sectors,
                            unsigned steroids, unsigned fuel) {
    Navigation *n = brains + bot;
    uint32_t p = DUKE_INPUT_PLAYER + bot * DUKE_BOT_PLAYER_SIZE;
    unsigned tick = recomp_load32(rt, DUKE_BOT_CLOCK);
    int level = (int)recomp_load32(rt, DUKE_MUSIC_LOADED_LEVEL);
    if (!n->active || n->level != level || tick < n->tick || tick - n->tick > 32) {
        memset(n, 0, sizeof(*n));
        n->active = true;
        n->sector = n->item = n->wall = -1;
        n->level = level;
        n->random = 0x9e3779b9u * (bot + 1) ^ (unsigned)level ^ tick ^ (unsigned)sect;
        n->rest_check = tick + random_delay(n, 400, 900);
#ifdef RECOMP_DEBUG
        n->secrets_found = recomp_load8(rt, p + DUKE_BOT_SECRETS_FOUND);
#endif
    }
    n->tick = tick;
    n->visited[sect] = tick + 1;
#ifdef RECOMP_DEBUG
    if (n->pressed.kind != NoFeature) {
        unsigned tile = control_tile(rt, n->pressed);
        if (tile != (unsigned)n->pressed_tile)
            RECOMP_LOG("dukebot", "bot %u observed switch %d change from tile %d to %u", bot, n->pressed.id,
                       n->pressed_tile, tile);
        n->pressed.kind = NoFeature;
    }
    unsigned found = recomp_load8(rt, p + DUKE_BOT_SECRETS_FOUND);
    if (found > n->secrets_found)
        RECOMP_LOG("dukebot", "bot %u discovered a secret in sector %d", bot, sect);
    n->secrets_found = found;
#endif
    int hp = (int16_t)recomp_load16(rt, p + DUKE_INPUT_HEALTH);
    if (n->combat != combat) {
        n->decision = 0;
        n->combat = combat;
    }
    unsigned slot = recomp_load32(rt, DUKE_BOT_GOALS + 4 * bot);
    uint32_t opponent = slot < recomp_load32(rt, DUKE_BOT_COUNT) && slot < DUKE_BOT_MAX_PLAYERS && slot != bot
                            ? DUKE_INPUT_PLAYER + slot * DUKE_BOT_PLAYER_SIZE
                            : 0;
    int target =
        opponent && !recomp_load16(rt, opponent + DUKE_BOT_DEAD) ? recomp_load16(rt, opponent + DUKE_BOT_SECTOR) : -1;
    Point from = position(rt, p + DUKE_BOT_POS_X);
    unsigned weapon = recomp_load16(rt, p + DUKE_BOT_WEAPON);
    int ammo = weapon < 15 ? recomp_load16(rt, p + DUKE_BOT_AMMO + 2 * weapon) : 0;
    bool distant = opponent && length(minus(position(rt, opponent + DUKE_BOT_POS_X), from)) > 6000;
    if (rest(rt, n, p, cmd, sect, hp, ammo, combat))
        return;
    if (combat && hp > 45 && ammo >= 6 && !(distant && (weapon == 0 || weapon == 1))) {
        n->driving = false;
        n->feature.kind = NoFeature;
        n->decision = 0;
#ifdef RECOMP_DEBUG
        n->destination = -1;
#endif
        return;
    }
    double distance = length(minus(n->waypoint, from));
    if (n->driving && n->sector == sect && distance + 96 < n->best_distance) {
        n->best_distance = distance;
        n->progress = tick;
    }
    if (n->driving && n->sector == sect && tick - n->progress >= 320) {
        RECOMP_LOG("dukebot", "bot %u stuck in sector %d, %.0f units from waypoint (%.0f, %.0f), replanning", bot, sect,
                   distance, n->waypoint.x, n->waypoint.y);
        // Try another crossing; if the pickup itself is out of reach, choose another supply.
        retry_later(n);
        n->decision = 0;
        n->driving = false;
    }
    if (n->sector != sect || tick >= n->decision || (n->driving && distance < 120) ||
        (n->item < 0 && n->target != target)) {
        Needs needs = {
            hp, (int)weapon, ammo, recomp_load16(rt, p + DUKE_BOT_ARMOR), recomp_load16(rt, p + DUKE_BOT_MEDKIT),
            0,  steroids,    fuel};
        for (int i = 0; i < 15; i++)
            if (recomp_load8(rt, p + DUKE_BOT_WEAPONS + i))
                needs.owned |= 1u << i;
        Point old = n->waypoint;
        int old_item = n->item, old_wall = n->wall;
        Feature previous = n->feature;
        bool was_driving = n->driving;
        n->driving =
            plan(rt, n, sect, sectors, from, target, opponent, &needs, combat, recomp_load16(rt, p + DUKE_BOT_KEYS));
        if (!n->driving)
            retry_later(n);
        if (!was_driving || old_item != n->item || old_wall != n->wall || previous.kind != n->feature.kind ||
            previous.id != n->feature.id || n->sector != sect || length(minus(old, n->waypoint)) > 96) {
            n->progress = tick;
            n->best_distance = length(minus(n->waypoint, from));
        }
        n->sector = sect;
        n->target = target;
        n->decision = tick + (n->driving ? 128 : 32);
    }
    if (!n->driving)
        return;
    Point delta = minus(n->waypoint, from), move = scale(unit(delta), 2047);
    recomp_store16(rt, cmd + 2, (uint16_t)(int)move.x);
    recomp_store16(rt, cmd + 4, (uint16_t)(int)move.y);
    if (!combat)
        face(rt, cmd, p, delta);
    if (n->wall == -1 && (n->feature.kind == WallSwitch || n->feature.kind == SpriteSwitch)) {
        Point toward = minus(n->feature.at, from);
        uint32_t bits = recomp_load32(rt, cmd + 8) & ~((1u << 29) | (1u << 31));
        if (length(toward) < 700 && length(delta) < 450) {
            stop_moving(rt, cmd);
            int error = face(rt, cmd, p, toward);
            if (deferred(n, n->feature))
                n->decision = 0;
            else if (error >= -12 && error <= 12 && !recomp_load8(rt, p + DUKE_BOT_USE_HELD)) {
                bits |= 1u << 29;
                defer_feature(n, 7200);
#ifdef RECOMP_DEBUG
                n->pressed = n->feature;
                n->pressed_tile = control_tile(rt, n->feature);
#endif
                RECOMP_LOG("dukebot", "bot %u pressing %s switch %d in sector %d", bot,
                           n->feature.kind == WallSwitch ? "wall" : "sprite", n->feature.id, sect);
                n->decision = 0;
            }
        }
        recomp_store32(rt, cmd + 8, bits);
    }
    if (n->wall < -1) {
        int tag = recomp_load16(rt, sector_address(sect) + 24);
        if (tag == 1 || tag == 2)
            recomp_store32(rt, cmd + 8, recomp_load32(rt, cmd + 8) | (tag == 1 ? 2u : 1u));
    }
    if (n->door_wall >= 0 && !combat) {
        Point a, b;
        int next = recomp_load16(rt, wall_address(n->door_wall) + DUKE_BOT_NEIGHBOR);
        if (next < sectors && endpoints(rt, n->door_wall, &a, &b)) {
            Point mid = scale(plus(a, b), 0.5), toward = minus(mid, from);
            unsigned tag = recomp_load16(rt, sector_address(next) + 24);
            double gap = surface_z(rt, next, mid, true) - surface_z(rt, next, mid, false);
            if (length(toward) < 960 && !(tag & 0x4000)) {
                uint32_t bits = recomp_load32(rt, cmd + 8) & ~(1u << 29);
                bool closed = !(tag & 0x8000);
                if (closed && tick >= n->next_door_use && abs(face(rt, cmd, p, toward)) < 48 &&
                    !recomp_load8(rt, p + DUKE_BOT_USE_HELD)) {
                    bits |= 1u << 29;
                    n->next_door_use = tick + 240;
                    RECOMP_LOG("dukebot", "bot %u pressing use at door to sector %d", bot, next);
                }
                if (gap < 28 * 256 && length(toward) < 680) {
                    stop_moving(rt, cmd);
                    recomp_store32(rt, cmd + 8, bits & ~3u);
                    return;
                }
                recomp_store32(rt, cmd + 8, bits);
            }
        }
    }
    if (n->wall >= 0 && length(delta) < 800) {
        int next = recomp_load16(rt, wall_address(n->wall) + DUKE_BOT_NEIGHBOR);
        if (next >= sectors)
            return;
        uint32_t bits = recomp_load32(rt, cmd + 8);
        double floor = surface_z(rt, next, n->waypoint, true);
        double rise = surface_z(rt, sect, n->waypoint, true) - floor;
        if (floor - surface_z(rt, next, n->waypoint, false) < 38 * 256)
            bits |= 2;
        if (rise > 12 * 256 && (tick / 8) % 12 < 5)
            bits = (bits & ~2u) | 1u;
        recomp_store32(rt, cmd + 8, bits);
    }
}

// Choose a flight height in Build Z coordinates (smaller values are higher).
static bool flight_target(Runtime *rt, const Navigation *n, int sect, Point from, double floor, double ceiling,
                          unsigned steroids, double *z) {
    if (n->driving && n->wall >= 0) {
        Point a, b;
        unsigned next = recomp_load16(rt, wall_address(n->wall) + DUKE_BOT_NEIGHBOR);
        if (next < recomp_load16(rt, DUKE_BOT_NUMSECTORS) && endpoints(rt, n->wall, &a, &b)) {
            Point mid = scale(plus(a, b), 0.5);
            double ledge = surface_z(rt, next, mid, true);
            if (length(minus(mid, from)) < 1100 && surface_z(rt, sect, mid, true) - ledge > 40 * 256) {
                *z = ledge - 40 * 256;
                return true;
            }
        }
    }
    if (n->combat && !n->driving && !steroids && floor - ceiling >= 100 * 256) {
        *z = floor - 72 * 256;
        return true;
    }
    return false;
}

void duke_bot_navigate(Runtime *rt, unsigned bot, uint32_t cmd, bool combat) {
    uint32_t p = DUKE_INPUT_PLAYER + bot * DUKE_BOT_PLAYER_SIZE;
    int sect = recomp_load16(rt, p + DUKE_BOT_SECTOR), sectors = recomp_load16(rt, DUKE_BOT_NUMSECTORS);
    if (sect >= sectors || sectors > MaxSectors)
        return;
    unsigned steroids = recomp_load16(rt, p + DUKE_BOT_STEROIDS);
    unsigned fuel = recomp_load16(rt, p + DUKE_BOT_JETPACK_FUEL);
    choose_movement(rt, bot, cmd, combat, sect, sectors, steroids, fuel);
    if ((!fuel && steroids != DUKE_BOT_STEROIDS_READY) || (int16_t)recomp_load16(rt, p + DUKE_BOT_CAMERA_OWNER) != -1)
        return;

    Navigation *n = &brains[bot];
    uint32_t bits = recomp_load32(rt, cmd + 8);
    // cheatkeys consumes this command on the following tick after decrementing its shared input delay.
    bool ready = recomp_load16(rt, p + DUKE_BOT_INTERFACE_DELAY) <= 1 && !(bits & ((1u << 16) | 0xf00));
    bool underwater = (recomp_load16(rt, sector_address(sect) + 24) & 0x3fff) == 2;
    if (fuel && underwater && recomp_load8(rt, p + DUKE_BOT_JETPACK_ON) && ready) {
        recomp_store32(rt, cmd + 8, bits | (1u << 25));
        RECOMP_LOG("dukebot", "bot %u switching off jetpack underwater", bot);
        return;
    }
    if (fuel && !underwater) {
        Point from = position(rt, p + DUKE_BOT_POS_X);
        double floor = surface_z(rt, sect, from, true), ceiling = surface_z(rt, sect, from, false);
        double z = (int32_t)recomp_load32(rt, p + DUKE_BOT_POS_Z), target = floor - 40 * 256;
        bool flying = recomp_load8(rt, p + DUKE_BOT_JETPACK_ON) != 0;
        bool want = flight_target(rt, n, sect, from, floor, ceiling, steroids, &target);
        if (flying || want) {
            if (ready && flying != want && (want || floor - z <= 56 * 256)) {
                bits |= 1u << 25;
                RECOMP_LOG("dukebot", "bot %u %s jetpack (%u fuel)", bot, want ? "starting" : "switching off", fuel);
            }
            if (flying) {
                target = fmax(target, ceiling + 18 * 256);
                bits &= ~3u;
                if (z > target + 4 * 256)
                    bits |= 1u;
                else if (z < target - 4 * 256)
                    bits |= 2u;
            }
            recomp_store32(rt, cmd + 8, bits);
            return;
        }
    }
    if (ready && !underwater && steroids == DUKE_BOT_STEROIDS_READY && !n->camp_until &&
        recomp_load8(rt, p + DUKE_INPUT_GROUNDED) && (recomp_load16(rt, cmd + 2) || recomp_load16(rt, cmd + 4))) {
        recomp_store32(rt, cmd + 8, bits | (1u << 12));
        RECOMP_LOG("dukebot", "bot %u using steroids for ground movement", bot);
    }
}

#ifdef RECOMP_DEBUG
void duke_bot_trace_command(Runtime *rt, unsigned bot, uint32_t command, bool sidestep) {
    Navigation *n = &brains[bot];
    uint32_t p = DUKE_INPUT_PLAYER + bot * DUKE_BOT_PLAYER_SIZE;
    int sector = recomp_load16(rt, p + DUKE_BOT_SECTOR);
    if (!n->active || sector >= recomp_load16(rt, DUKE_BOT_NUMSECTORS))
        return;
    // Sample short button pulses and repeat sustained decisions occasionally.
    if (*n->last_report && n->tick - n->sample_tick < 48)
        return;
    n->sample_tick = n->tick;
    unsigned opponent = recomp_load32(rt, DUKE_BOT_GOALS + 4 * bot);
    uint32_t bits = recomp_load32(rt, command + 8);
    bool engaged = (bits & (1u << 23)) && opponent != bot && opponent < recomp_load32(rt, DUKE_BOT_COUNT);
    char goal[96], route[96] = "", aim[48] = "";
    if (n->camp_until) {
        snprintf(goal, sizeof(goal), "camping here, crouched");
    } else if (n->feature.kind == Secret) {
        snprintf(goal, sizeof(goal), "seeking secret sector %d", n->feature.sector);
    } else if (n->feature.kind != NoFeature) {
        snprintf(goal, sizeof(goal), "approaching %s switch %d in sector %d",
                 n->feature.kind == WallSwitch ? "wall" : "sprite", n->feature.id, n->feature.sector);
    } else if (n->destination >= 0 && n->item >= 0) {
        static const char *const pickups[] = {
            [22] = "submachine guns", [23] = "grenade launcher", [24] = "plasma cannon",  [25] = "shrinker/expander",
            [28] = "shotgun",         [29] = "missile launcher", [37] = "plasma ammo",    [40] = "pistol ammo",
            [41] = "SMG ammo",        [42] = "missiles",         [44] = "grenades",       [45] = "expander ammo",
            [46] = "shrinker ammo",   [47] = "pipe bombs",       [49] = "shotgun shells", [51] = "small medkit",
            [52] = "large medkit",    [53] = "first-aid kit",    [54] = "armor",          [55] = "steroids",
            [57] = "jetpack",         [100] = "atomic health"};
        unsigned tile = n->pickup_tile;
        const char *name = tile < sizeof(pickups) / sizeof(*pickups) && pickups[tile] ? pickups[tile] : "pickup";
        snprintf(goal, sizeof(goal), "seeking %s #%d in sector %d", name, n->item, n->destination);
    } else if (n->destination >= 0 && n->destination == n->target) {
        snprintf(goal, sizeof(goal), "pursuing player %u in sector %d", opponent, n->destination);
    } else if (n->destination >= 0) {
        snprintf(goal, sizeof(goal), "exploring sector %d", n->destination);
    } else {
        snprintf(goal, sizeof(goal), "%s", engaged ? "in combat" : "no planned route");
    }
    if (n->driving && n->wall >= 0)
        snprintf(route, sizeof(route), ", heading for wall opening %d", n->wall);
    else if (n->driving && n->wall < -1)
        snprintf(route, sizeof(route), ", heading for transporter %d", -2 - n->wall);
    else if (n->driving)
        snprintf(route, sizeof(route), ", moving toward waypoint (%.0f, %.0f)", n->waypoint.x, n->waypoint.y);
    else if (!n->camp_until && (n->destination >= 0 || !engaged)) {
        bool moving = recomp_load16(rt, command + 2) || recomp_load16(rt, command + 4);
        snprintf(route, sizeof(route), ", %s", moving ? "using original movement" : "standing still");
    }
    if (engaged)
        snprintf(aim, sizeof(aim), ", %s player %u", bits & 4 ? "pressing fire at" : "aiming at", opponent);
    else if (bits & 4)
        snprintf(aim, sizeof(aim), ", pressing fire");
    char report[sizeof(n->last_report)];
    snprintf(report, sizeof(report), "sector %d: %s%s%s%s%s%s%s%s", sector, goal, route, aim,
             sidestep ? ", sidestepping obstacle" : "", bits & 1 ? ", pressing jump" : "",
             bits & 2 ? ", pressing crouch" : "", bits & (1u << 29) ? ", pressing use" : "",
             (bits & 0xf00) == 0xc00 ? ", selecting next weapon" : "");
    if (strcmp(report, n->last_report) == 0 && n->tick - n->report_tick < 960)
        return;
    strcpy(n->last_report, report);
    n->report_tick = n->tick;
    unsigned weapon = recomp_load16(rt, p + DUKE_BOT_WEAPON);
    static const char *const weapons[] = {
        "kick",          "pistol",    "shotgun",          "submachine guns",   "grenade launcher",
        "pipe bomb",     "shrinker",  "expander",         "missile launcher",  "tripbomb",
        "plasma cannon", "detonator", "alternate pistol", "explosive shotgun", "alternate missile launcher"};
    const char *held = weapon < sizeof(weapons) / sizeof(*weapons) ? weapons[weapon] : "unknown weapon";
    RECOMP_LOG("dukebot", "bot %u %s (HP %d, armor %u, %s, ammo %u)", bot, report,
               (int16_t)recomp_load16(rt, p + DUKE_INPUT_HEALTH), (unsigned)recomp_load16(rt, p + DUKE_BOT_ARMOR), held,
               weapon < 15 ? (unsigned)recomp_load16(rt, p + DUKE_BOT_AMMO + 2 * weapon) : 0u);
}
#endif
