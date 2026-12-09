#include "doom_fov_config.h"
#include "game.h"
#include "game_config.h"
#include "generated.h"
#include "rdp_commands.h"
#include "door_outline.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

enum { Floor = 1, Ceiling = 2, BothPlanes = Floor | Ceiling, TaggedDoor = 4, TaggedPlat = 8, Stairs = 16 };

enum { LineSize = 0x4c, SectorSize = 0x78, LineSecret = 0x20, SectorSecret = 0x20 };

// P_UseSpecialLine dispatches the low nine bits. The four manual door actions
// operate on the back sector. The other movers find sectors by tag. Doom 64's
// vertical doors can move both planes, including the lower half of a split door.
static bool manual_door(unsigned action) {
    return action == 1 || action == 31 || action == 117 || action == 118;
}

static uint8_t tagged_motion(unsigned action) {
    static const uint8_t planes[256] = {
        // EV_DoDoor moves the ceiling and keeps the existing sill.
        [2] = TaggedDoor,
        [3] = TaggedDoor,
        [4] = TaggedDoor,
        [16] = TaggedDoor,
        [108] = TaggedDoor,
        [109] = TaggedDoor,
        [110] = TaggedDoor,
        // Ceiling movers.
        [6] = Ceiling,
        [25] = Ceiling,
        [43] = Ceiling,
        [44] = Ceiling,
        [141] = Ceiling,
        [210] = Ceiling,
        [226] = Ceiling,
        [227] = Ceiling,
        [232] = Ceiling,
        [245] = Ceiling,
        [252] = Ceiling,
        // Walkable floor movers, native lifts (EV_DoPlat), and stair builders.
        [5] = Floor,
        [8] = Stairs,
        [10] = TaggedPlat,
        [19] = Floor,
        [22] = TaggedPlat,
        [30] = Floor,
        [36] = Floor,
        [37] = Floor,
        [38] = Floor,
        [53] = TaggedPlat,
        [56] = Floor,
        [58] = Floor,
        [59] = Floor,
        [66] = TaggedPlat,
        [67] = TaggedPlat,
        [100] = Stairs,
        [119] = Floor,
        [121] = TaggedPlat,
        [122] = TaggedPlat,
        [123] = TaggedPlat,
        [212] = Floor,
        [228] = Floor,
        [229] = Floor,
        [236] = TaggedPlat,
        [237] = TaggedPlat,
        [238] = TaggedPlat,
        [239] = TaggedPlat,
        [244] = Floor,
        [247] = Floor,
        // Elevators and split sectors.
        [214] = BothPlanes,
        [241] = BothPlanes,
    };
    return action < sizeof(planes) ? planes[action] : 0;
}

static uint32_t lines, num_lines, sectors, num_sectors;
static bool *platforms;
static const uint32_t platform_red = UINT32_C(0xff3030ff);

enum OutlineMode { Secrets, Doors, Platforms, AllOutlines, OutlinesOff, OutlineModeCount };
static enum OutlineMode outline_mode = AllOutlines;

static bool show_outline(enum OutlineMode group) {
    return outline_mode == AllOutlines || outline_mode == group;
}

void doom64_cycle_outlines(void) {
    static const char *const names[] = {"secrets", "doors", "platforms", "all", "off"};
    outline_mode = (outline_mode + 1) % OutlineModeCount;
    fprintf(stderr, "Doom 64 outlines: %s\n", names[outline_mode]);
}

static bool platform_floor(uint32_t sector) {
    uint32_t index = (sector - sectors) / SectorSize;
    return index < num_sectors && platforms[index];
}

// Both a real map line and a BSP cut may separate pieces of the same flat.
// Callers pass only real lines bounding this sector's floor.
static bool platform_edge(Runtime *rt, uint32_t sector, uint32_t line) {
    uint32_t front = recomp_load32(rt, line + 0x38), back = recomp_load32(rt, line + 0x3c);
    uint32_t other = sector == front ? back : front;
    if (other == sector)
        return false;
    return !platform_floor(other) || recomp_load32(rt, other + 0x2c) != recomp_load32(rt, sector + 0x2c) ||
           recomp_load32(rt, other) != recomp_load32(rt, sector);
}

// Two bits per side. A visible upper/lower band belongs to the sector behind the seg.
typedef struct {
    uint8_t secret, ordinary;
} DoorFaces;

static DoorFaces *faces;

void doom64_free_doors(void) {
    free(faces);
    faces = NULL;
    num_lines = 0;
    free(platforms);
    platforms = NULL;
    num_sectors = 0;
}

static void classify_sector(Runtime *rt, uint32_t sector, uint8_t motion) {
    int32_t height = (int32_t)recomp_load32(rt, sector);
    bool sealed = height == (int32_t)recomp_load32(rt, sector + 4);
    uint8_t door_planes = (motion & TaggedDoor) ? Ceiling : 0;
    uint32_t edges = recomp_load32(rt, sector + 0x74), count = recomp_load32(rt, sector + 0x70);
    bool counted_secret = (recomp_load32(rt, sector + 0x40) & SectorSecret) != 0;
    bool manual = false;
    bool disguised = false;
    int32_t lowest_floor = height;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t line = recomp_load32(rt, edges + 4 * i);
        uint32_t front = recomp_load32(rt, line + 0x38), back = recomp_load32(rt, line + 0x3c);
        uint32_t other = sector == back ? front : back;
        if (other) {
            int32_t floor = (int32_t)recomp_load32(rt, other);
            if (floor < lowest_floor)
                lowest_floor = floor;
            if (recomp_load32(rt, other + 0x40) & SectorSecret)
                counted_secret = true;
        }
        if (sector == back && manual_door(recomp_load32(rt, line + 0x14) & 0x1ff))
            manual = true;
        if (other && (recomp_load32(rt, line + 0x10) & LineSecret))
            disguised = true;
    }
    if (manual) {
        door_planes |= Ceiling;
        // EV_VerticalDoor targets the lowest adjoining floor plus a four-unit
        // lip when the floors differ. EV_DoDoor keeps the existing sill.
        if (lowest_floor != height && (int64_t)lowest_floor + (4 << 16) != height)
            door_planes |= Floor;
    }
    // A walkable secret lift is still a platform. A disguised panel which
    // starts sealed, such as MAP01's hidden exit, is a secret doorway.
    bool sealed_door = sealed && (counted_secret || disguised);
    platforms[(sector - sectors) / SectorSize] =
        !door_planes && !sealed_door && ((motion & TaggedPlat) || (!sealed && (motion & Floor)));
    // A secret can also be a sealed panel lowered by a floor or platform action.
    if (motion & (TaggedPlat | Stairs))
        motion |= Floor;
    uint8_t secret_planes = door_planes | (sealed ? motion & BothPlanes : 0);
    if (!secret_planes)
        return;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t line = recomp_load32(rt, edges + 4 * i);
        bool secret = counted_secret || (recomp_load32(rt, line + 0x10) & LineSecret);
        if (!secret && !door_planes)
            continue;
        uint32_t back = recomp_load32(rt, line + 0x3c);
        uint32_t other = back == sector ? recomp_load32(rt, line + 0x38) : back;
        if (!other || other == sector)
            continue;
        int32_t floor = (int32_t)recomp_load32(rt, other), ceiling = (int32_t)recomp_load32(rt, other + 4);
        if (floor >= ceiling)
            continue;
        uint8_t visible = (floor < height ? Floor : 0) | (ceiling > height ? Ceiling : 0);
        uint32_t offset = line - lines;
        recomp_game_require(offset / LineSize < num_lines && offset % LineSize == 0, "invalid Doom 64 sector line",
                            line);
        DoorFaces *face = &faces[offset / LineSize];
        unsigned shift = back == sector ? 0 : 2;
        if (secret)
            face->secret |= (visible & secret_planes) << shift;
        else
            face->ordinary |= (visible & door_planes) << shift;
    }
}

void doom64_find_doors(Runtime *rt, MipsContext *ctx, RecompFunction original) {
    original(rt, ctx);
    doom64_free_doors();
    lines = recomp_load32(rt, DOOM_DOOR_LINES);
    num_lines = recomp_load32(rt, DOOM_DOOR_NUM_LINES);
    if (!num_lines)
        return;
    faces = calloc(num_lines, sizeof(*faces));
    uint8_t *tag_planes = calloc(UINT16_MAX + 1u, sizeof(*tag_planes));
    recomp_game_require(faces && tag_planes, "could not allocate Doom 64 door data", lines);
    for (uint32_t i = 0, line = lines; i < num_lines; i++, line += LineSize) {
        uint16_t tag = (uint16_t)recomp_load32(rt, line + 0x18);
        tag_planes[tag] |= tagged_motion(recomp_load32(rt, line + 0x14) & 0x1ff);
    }
    uint32_t macros = recomp_load32(rt, DOOM_DOOR_MACROS), num_macros = recomp_load32(rt, DOOM_DOOR_NUM_MACROS);
    for (uint32_t i = 0; i < num_macros; i++) {
        uint32_t entry = recomp_load32(rt, macros + 4 * i);
        for (; recomp_load32(rt, entry) != 0; entry += 12) {
            uint16_t tag = (uint16_t)recomp_load32(rt, entry + 4);
            tag_planes[tag] |= tagged_motion(recomp_load32(rt, entry + 8) & 0x1ff);
        }
    }
    sectors = recomp_load32(rt, DOOM_DOOR_SECTORS);
    num_sectors = recomp_load32(rt, DOOM_DOOR_NUM_SECTORS);
    platforms = calloc(num_sectors, sizeof(*platforms));
    recomp_game_require(platforms || !num_sectors, "could not allocate Doom 64 platform data", sectors);
    for (uint32_t i = 0, sector = sectors; i < num_sectors; i++, sector += SectorSize)
        classify_sector(rt, sector, tag_planes[(uint16_t)recomp_load32(rt, sector + 0x2c)]);
    free(tag_planes);
}

static uint32_t door_color(Runtime *rt, uint32_t seg, uint32_t caller) {
    if (outline_mode == OutlinesOff || (caller != DOOM_DOOR_UPPER_RETURN && caller != DOOM_DOOR_LOWER_RETURN))
        return 0;
    uint32_t line = recomp_load32(rt, seg + 0x14), index = (line - lines) / LineSize;
    if (index >= num_lines)
        return 0;
    DoorFaces face = faces[index];
    uint32_t back = recomp_load32(rt, seg + 0x1c);
    bool reverse = back != recomp_load32(rt, line + 0x3c);
    unsigned plane = caller == DOOM_DOOR_UPPER_RETURN ? Ceiling : Floor;
    unsigned mask = plane << (reverse ? 2 : 0);
    if (face.secret & mask)
        return show_outline(Secrets) ? 0xffff00ff : 0; // Yellow
    if (face.ordinary & mask)
        return show_outline(Doors) ? 0x4080ffff : 0; // Blue
    if (show_outline(Platforms) && plane == Floor && platform_floor(back) && platform_edge(rt, back, line))
        return platform_red;
    return 0;
}

static void command(Runtime *rt, uint32_t *gfx, uint32_t first, uint32_t second) {
    recomp_store32(rt, *gfx, first);
    recomp_store32(rt, *gfx + 4, second);
    *gfx += 8;
}

static void vertex(Runtime *rt, uint32_t address, int x, int y, int z, uint32_t color) {
    recomp_store16(rt, address, (uint16_t)x);
    recomp_store16(rt, address + 2, (uint16_t)y);
    recomp_store16(rt, address + 4, (uint16_t)z);
    recomp_store16(rt, address + 6, 0);
    recomp_store32(rt, address + 8, 0);
    recomp_store32(rt, address + 12, color);
}

typedef struct {
    double x, y, z;
} WirePoint;

static const double wire_width = 0.5;

// F3DEX takes signed whole coordinates. Express each batch in eighths of a
// map unit around its center, reducing precision only on unusually long axes.
typedef struct {
    int origin, units;
} WireAxis;

static WireAxis wire_axis(double low, double high) {
    int origin = (int)lround((low + high) * 0.5);
    int units = 8;
    while (units > 1 && ((low - origin) * units < INT16_MIN || (high - origin) * units > INT16_MAX))
        units /= 2;
    return (WireAxis){units == 1 ? 0 : origin, units};
}

static void wire_batch(Runtime *rt, uint32_t *gfx, const WirePoint *points, unsigned count, uint32_t color) {
    WirePoint low = points[0], high = points[0];
    for (unsigned i = 1; i < count; i++) {
        low.x = fmin(low.x, points[i].x);
        low.y = fmin(low.y, points[i].y);
        low.z = fmin(low.z, points[i].z);
        high.x = fmax(high.x, points[i].x);
        high.y = fmax(high.y, points[i].y);
        high.z = fmax(high.z, points[i].z);
    }
    WireAxis x = wire_axis(low.x, high.x), y = wire_axis(low.y, high.y), z = wire_axis(low.z, high.z);
    // Keep the temporary matrix and vertices together in the frame's vertex
    // bank. The game's four dedicated matrix slots also serve the FOV control.
    uint32_t matrix = recomp_load32(rt, DOOM_FOV_VERTEX_CURSOR), vertices = matrix + 64;
    for (unsigned offset = 0; offset < 64; offset += 4)
        recomp_store32(rt, matrix + offset, 0);
    WireAxis axes[3] = {x, y, z};
    for (unsigned i = 0; i < 3; i++) {
        unsigned scale = 65536u / axes[i].units;
        recomp_store16(rt, matrix + 10 * i, scale >> 16);
        recomp_store16(rt, matrix + 32 + 10 * i, (uint16_t)scale);
        recomp_store16(rt, matrix + 24 + 2 * i, (uint16_t)axes[i].origin);
    }
    recomp_store16(rt, matrix + 30, 1);
    for (unsigned i = 0; i < count; i++)
        vertex(rt, vertices + 16 * i, (int)lround((points[i].x - x.origin) * x.units),
               (int)lround((points[i].y - y.origin) * y.units), (int)lround((points[i].z - z.origin) * z.units), color);
    recomp_store32(rt, DOOM_FOV_VERTEX_CURSOR, vertices + 16 * count);
    command(rt, gfx, 0x01040040, matrix & 0x1fffffff); // gSPMatrix(MODELVIEW | MUL | PUSH)
    command(rt, gfx, 0x04000000 | (count << 10) | (16 * count - 1), vertices);
    command(rt, gfx, 0xbd000000, 0); // gSPPopMatrix after the vertices have been transformed
}

static void begin_wire(Runtime *rt, uint32_t *gfx) {
    command(rt, gfx, RDP_CMD_PIPE_SYNC << 24, 0);
    // Vertex RGB and constant opaque alpha in both cycles. Doom uses vertex
    // alpha for fog even on nearby walls.
    command(rt, gfx, 0xfcffffff, 0xfffe7d3e);
}

static void end_wire(Runtime *rt, uint32_t *gfx) {
    command(rt, gfx, RDP_CMD_PIPE_SYNC << 24, 0);
    command(rt, gfx, 0xfc671604, 0xfffcff78); // R_RenderPlayerView world combiner
}

static void strip(Runtime *rt, uint32_t *gfx, unsigned a, unsigned b) {
    // Corners 0..3 follow the wall clockwise. Their inset partners are 4..7.
    unsigned c = b + 4, d = a + 4;
    command(rt, gfx, 0xb1000000 | (b << 17) | (c << 9) | (d << 1), (b << 17) | (d << 9) | (a << 1));
}

void doom64_outline_wall(Runtime *rt, MipsContext *ctx, RecompFunction original) {
    uint32_t seg = (uint32_t)mips_reg_a0(ctx);
    // Texture 16 is the cartridge's invisible wall, which emits no vertices.
    uint32_t color = (uint32_t)mips_reg_a2(ctx) == 16 ? 0 : door_color(rt, seg, (uint32_t)mips_reg_ra(ctx));
    if (!color) {
        original(rt, ctx);
        return;
    }

    uint32_t wall = recomp_load32(rt, DOOM_FOV_VERTEX_CURSOR);
    original(rt, ctx);
    int x1 = (int16_t)recomp_load16(rt, wall), z1 = (int16_t)recomp_load16(rt, wall + 4);
    int x2 = (int16_t)recomp_load16(rt, wall + 16), z2 = (int16_t)recomp_load16(rt, wall + 20);
    int top = (int16_t)recomp_load16(rt, wall + 2), bottom = (int16_t)recomp_load16(rt, wall + 34);
    if (top <= bottom || (x1 == x2 && z1 == z2))
        return;

    // A BSP split introduces extra seg vertices along the same linedef. Draw
    // caps only at the two original map vertices so the wire has no crossbars.
    uint32_t line = recomp_load32(rt, seg + 0x14);
    uint32_t start = recomp_load32(rt, line), end = recomp_load32(rt, line + 4);
    uint32_t v1 = recomp_load32(rt, seg), v2 = recomp_load32(rt, seg + 4);
    bool left = v1 == start || v1 == end, right = v2 == start || v2 == end;
    double inset = fmin(wire_width / hypot(x2 - x1, z2 - z1), 0.5);
    double dx = (x2 - x1) * inset, dz = (z2 - z1) * inset;
    double left_x = left ? x1 + dx : x1, left_z = left ? z1 + dz : z1;
    double right_x = right ? x2 - dx : x2, right_z = right ? z2 - dz : z2;
    double dy = fmin(wire_width, (top - bottom) * 0.5);
    const WirePoint corners[8] = {
        {x1, top, z1},
        {x2, top, z2},
        {x2, bottom, z2},
        {x1, bottom, z1},
        {left_x, top - dy, left_z},
        {right_x, top - dy, right_z},
        {right_x, bottom + dy, right_z},
        {left_x, bottom + dy, left_z},
    };

    // I_CheckGFX rolls over the frame-owned command and vertex banks when
    // either reaches its reserve. Give both our mesh and the following native
    // draws the same headroom that Doom reserves at the start of a subsector.
    MipsContext scratch = *ctx;
    recomp_s0_800060e8(rt, &scratch);
    uint32_t gfx = recomp_load32(rt, DOOM_FOV_GFX_CURSOR);
    begin_wire(rt, &gfx);
    wire_batch(rt, &gfx, corners, 8, color);
    strip(rt, &gfx, 0, 1);
    if (right)
        strip(rt, &gfx, 1, 2);
    strip(rt, &gfx, 2, 3);
    if (left)
        strip(rt, &gfx, 3, 0);
    end_wire(rt, &gfx);
    recomp_store32(rt, DOOM_FOV_GFX_CURSOR, gfx);
    recomp_s0_800060e8(rt, &scratch);
}

// Slide along the neighboring edge to keep each end of the strip inside the
// convex leaf. A collinear neighbor shares this wire and uses the same inset.
static WirePoint floor_inset(WirePoint corner, WirePoint adjacent, WirePoint center, double nx, double nz) {
    double distance = (adjacent.x - corner.x) * nx + (adjacent.z - corner.z) * nz;
    if (distance < 1e-6) {
        adjacent = center;
        distance = (adjacent.x - corner.x) * nx + (adjacent.z - corner.z) * nz;
    }
    double fraction = fmin(1.0, wire_width / distance);
    corner.x += (adjacent.x - corner.x) * fraction;
    corner.z += (adjacent.z - corner.z) * fraction;
    return corner;
}

static void floor_quads(Runtime *rt, uint32_t *gfx, WirePoint *points, unsigned count) {
    wire_batch(rt, gfx, points, count, platform_red);
    for (unsigned a = 0; a < count; a += 4)
        command(rt, gfx, 0xb1000000 | (a << 17) | ((a + 1) << 9) | ((a + 2) << 1),
                (a << 17) | ((a + 2) << 9) | ((a + 3) << 1));
}

void doom64_outline_platform(Runtime *rt, MipsContext *ctx, RecompFunction original) {
    uint32_t caller = (uint32_t)mips_reg_ra(ctx);
    uint32_t leaf = (uint32_t)mips_reg_a0(ctx);
    int count = (int32_t)mips_reg_a1(ctx);
    uint32_t vertices = recomp_load32(rt, DOOM_FOV_VERTEX_CURSOR);
    original(rt, ctx);
    if (!show_outline(Platforms) || (caller != DOOM_DOOR_FLOOR_RETURN && caller != DOOM_DOOR_LIQUID_FLOOR_RETURN))
        return;
    uint32_t sector = recomp_load32(rt, DOOM_DOOR_FRONT_SECTOR);
    if (!platform_floor(sector) || count < 3)
        return;

    // R_RenderPlane uses at most 32 leaf vertices. A truncated polygon closes
    // with an artificial edge between the last rendered point and the first.
    int drawn = count > 32 ? 32 : count;
    uint32_t edges = 0;
    int edge_count = count > drawn ? drawn - 1 : drawn;
    for (int i = 0; i < edge_count; i++) {
        uint32_t seg = recomp_load32(rt, leaf + 8 * i + 4);
        if (seg && platform_edge(rt, sector, recomp_load32(rt, seg + 0x14)))
            edges |= UINT32_C(1) << i;
    }
    if (!edges)
        return;

    WirePoint polygon[32], center = {0};
    for (int i = 0; i < drawn; i++) {
        uint32_t v = vertices + 16 * i;
        polygon[i] = (WirePoint){(int16_t)recomp_load16(rt, v), (int16_t)recomp_load16(rt, v + 2),
                                 (int16_t)recomp_load16(rt, v + 4)};
        center.x += polygon[i].x;
        center.z += polygon[i].z;
    }
    center.x /= drawn;
    center.z /= drawn;

    MipsContext scratch = *ctx;
    recomp_s0_800060e8(rt, &scratch);
    uint32_t gfx = recomp_load32(rt, DOOM_FOV_GFX_CURSOR);
    begin_wire(rt, &gfx);
    WirePoint points[32];
    unsigned used = 0;
    for (int i = 0; i < drawn; i++) {
        if (!(edges & (UINT32_C(1) << i)))
            continue;
        WirePoint a = polygon[i], b = polygon[(i + 1) % drawn];
        double nx = a.z - b.z, nz = b.x - a.x;
        double towards_center = (center.x - a.x) * nx + (center.z - a.z) * nz;
        if (towards_center == 0)
            continue;
        double length = copysign(hypot(nx, nz), towards_center);
        nx /= length;
        nz /= length;
        points[used++] = a;
        points[used++] = b;
        points[used++] = floor_inset(b, polygon[(i + 2) % drawn], center, nx, nz);
        points[used++] = floor_inset(a, polygon[(i + drawn - 1) % drawn], center, nx, nz);
        if (used == 32) {
            floor_quads(rt, &gfx, points, used);
            used = 0;
        }
    }
    if (used)
        floor_quads(rt, &gfx, points, used);
    end_wire(rt, &gfx);
    recomp_store32(rt, DOOM_FOV_GFX_CURSOR, gfx);
    recomp_s0_800060e8(rt, &scratch);
}
