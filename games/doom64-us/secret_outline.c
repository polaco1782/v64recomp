#include "doom_fov_config.h"
#include "game.h"
#include "game_config.h"
#include "generated.h"
#include "rdp_commands.h"
#include "secret_outline.h"
#include <math.h>
#include <stdlib.h>

enum { Floor = 1, Ceiling = 2, BothPlanes = Floor | Ceiling };

enum { LineSize = 0x4c, SectorSize = 0x78, LineSecret = 0x20, SectorSecret = 0x20 };

// P_UseSpecialLine dispatches the low nine bits. The four manual door actions
// operate on the back sector. The other movers find sectors by tag. Doom 64's
// vertical doors can move both planes, including the lower half of a split door.
static bool manual_door(unsigned action) {
    return action == 1 || action == 31 || action == 117 || action == 118;
}

static uint8_t tagged_motion(unsigned action) {
    static const uint8_t planes[256] = {
        // Tagged doors and ceiling movers.
        [2] = Ceiling,
        [3] = Ceiling,
        [4] = Ceiling,
        [6] = Ceiling,
        [16] = Ceiling,
        [25] = Ceiling,
        [43] = Ceiling,
        [44] = Ceiling,
        [108] = Ceiling,
        [109] = Ceiling,
        [110] = Ceiling,
        [141] = Ceiling,
        [210] = Ceiling,
        [226] = Ceiling,
        [227] = Ceiling,
        [232] = Ceiling,
        [245] = Ceiling,
        [252] = Ceiling,
        // Floors, stairs and platforms.
        [5] = Floor,
        [8] = Floor,
        [10] = Floor,
        [19] = Floor,
        [22] = Floor,
        [30] = Floor,
        [36] = Floor,
        [37] = Floor,
        [38] = Floor,
        [53] = Floor,
        [56] = Floor,
        [58] = Floor,
        [59] = Floor,
        [66] = Floor,
        [67] = Floor,
        [100] = Floor,
        [119] = Floor,
        [121] = Floor,
        [122] = Floor,
        [123] = Floor,
        [212] = Floor,
        [228] = Floor,
        [229] = Floor,
        [236] = Floor,
        [237] = Floor,
        [238] = Floor,
        [239] = Floor,
        [244] = Floor,
        [247] = Floor,
        // Elevators and split sectors.
        [214] = BothPlanes,
        [241] = BothPlanes,
    };
    return action < sizeof(planes) ? planes[action] : 0;
}

static uint32_t lines, num_lines;
// Two bits per side. A visible upper/lower band belongs to the sector behind the seg.
static uint8_t *faces;

void doom64_free_secret_doors(void) {
    free(faces);
    faces = NULL;
    num_lines = 0;
}

static void classify_sector(Runtime *rt, uint32_t sector, uint8_t motion) {
    int32_t height = (int32_t)recomp_load32(rt, sector);
    if (height != (int32_t)recomp_load32(rt, sector + 4))
        return;
    uint32_t edges = recomp_load32(rt, sector + 0x74), count = recomp_load32(rt, sector + 0x70);
    bool counted_secret = (recomp_load32(rt, sector + 0x40) & SectorSecret) != 0;
    bool manual = false;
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
    }
    if (manual) {
        motion |= Ceiling;
        // EV_VerticalDoor targets the lowest adjoining floor plus a four-unit
        // lip when the floors differ. EV_DoDoor keeps the existing sill.
        if (lowest_floor != height && (int64_t)lowest_floor + (4 << 16) != height)
            motion |= Floor;
    }
    if (!motion)
        return;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t line = recomp_load32(rt, edges + 4 * i);
        if (!counted_secret && !(recomp_load32(rt, line + 0x10) & LineSecret))
            continue;
        uint32_t back = recomp_load32(rt, line + 0x3c);
        uint32_t other = back == sector ? recomp_load32(rt, line + 0x38) : back;
        if (!other)
            continue;
        int32_t floor = (int32_t)recomp_load32(rt, other), ceiling = (int32_t)recomp_load32(rt, other + 4);
        if (floor >= ceiling)
            continue;
        uint8_t visible = (floor < height ? Floor : 0) | (ceiling > height ? Ceiling : 0);
        uint32_t offset = line - lines;
        recomp_game_require(offset / LineSize < num_lines && offset % LineSize == 0, "invalid Doom 64 sector line",
                            line);
        faces[offset / LineSize] |= (visible & motion) << (back == sector ? 0 : 2);
    }
}

void doom64_find_secret_doors(Runtime *rt, MipsContext *ctx, RecompFunction original) {
    original(rt, ctx);
    doom64_free_secret_doors();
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
    uint32_t sectors = recomp_load32(rt, DOOM_DOOR_SECTORS), count = recomp_load32(rt, DOOM_DOOR_NUM_SECTORS);
    for (uint32_t i = 0, sector = sectors; i < count; i++, sector += SectorSize)
        classify_sector(rt, sector, tag_planes[(uint16_t)recomp_load32(rt, sector + 0x2c)]);
    free(tag_planes);
}

static bool secret_door(Runtime *rt, uint32_t seg, uint32_t caller) {
    if (caller != DOOM_DOOR_UPPER_RETURN && caller != DOOM_DOOR_LOWER_RETURN)
        return false;
    uint32_t line = recomp_load32(rt, seg + 0x14), index = (line - lines) / LineSize;
    if (index >= num_lines || !faces[index])
        return false;
    bool reverse = recomp_load32(rt, seg + 0x1c) != recomp_load32(rt, line + 0x3c);
    unsigned plane = caller == DOOM_DOOR_UPPER_RETURN ? Ceiling : Floor;
    return (faces[index] & (plane << (reverse ? 2 : 0))) != 0;
}

static void command(Runtime *rt, uint32_t *gfx, uint32_t first, uint32_t second) {
    recomp_store32(rt, *gfx, first);
    recomp_store32(rt, *gfx + 4, second);
    *gfx += 8;
}

static void vertex(Runtime *rt, uint32_t address, int x, int y, int z) {
    recomp_store16(rt, address, (uint16_t)x);
    recomp_store16(rt, address + 2, (uint16_t)y);
    recomp_store16(rt, address + 4, (uint16_t)z);
    recomp_store16(rt, address + 6, 0);
    recomp_store32(rt, address + 8, 0);
    recomp_store32(rt, address + 12, 0xffff00ff); // Yellow RGBA
}

static void strip(Runtime *rt, uint32_t *gfx, unsigned a, unsigned b) {
    // Corners 0..3 follow the wall clockwise. Their inset partners are 4..7.
    unsigned c = b + 4, d = a + 4;
    command(rt, gfx, 0xb1000000 | (b << 17) | (c << 9) | (d << 1), (b << 17) | (d << 9) | (a << 1));
}

void doom64_outline_wall(Runtime *rt, MipsContext *ctx, RecompFunction original) {
    uint32_t seg = (uint32_t)mips_reg_a0(ctx);
    // Texture 16 is the cartridge's invisible wall, which emits no vertices.
    if ((uint32_t)mips_reg_a2(ctx) == 16 || !secret_door(rt, seg, (uint32_t)mips_reg_ra(ctx))) {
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
    double inset = fmin(2.0 / hypot(x2 - x1, z2 - z1), 0.5);
    int left_x = left ? (int)lround(x1 + (x2 - x1) * inset) : x1;
    int left_z = left ? (int)lround(z1 + (z2 - z1) * inset) : z1;
    int right_x = right ? (int)lround(x2 - (x2 - x1) * inset) : x2;
    int right_z = right ? (int)lround(z2 - (z2 - z1) * inset) : z2;
    int inset_top = top - 2, inset_bottom = bottom + 2;
    if (inset_top < inset_bottom)
        inset_top = inset_bottom = bottom + (top - bottom) / 2;

    // I_CheckGFX rolls over the frame-owned command and vertex banks when
    // either reaches its reserve. Give both our mesh and the following native
    // draws the same headroom that Doom reserves at the start of a subsector.
    MipsContext scratch = *ctx;
    recomp_s0_800060e8(rt, &scratch);
    uint32_t vertices = recomp_load32(rt, DOOM_FOV_VERTEX_CURSOR);
    vertex(rt, vertices, x1, top, z1);
    vertex(rt, vertices + 16, x2, top, z2);
    vertex(rt, vertices + 32, x2, bottom, z2);
    vertex(rt, vertices + 48, x1, bottom, z1);
    vertex(rt, vertices + 64, left_x, inset_top, left_z);
    vertex(rt, vertices + 80, right_x, inset_top, right_z);
    vertex(rt, vertices + 96, right_x, inset_bottom, right_z);
    vertex(rt, vertices + 112, left_x, inset_bottom, left_z);
    recomp_store32(rt, DOOM_FOV_VERTEX_CURSOR, vertices + 128);

    uint32_t gfx = recomp_load32(rt, DOOM_FOV_GFX_CURSOR);
    command(rt, &gfx, RDP_CMD_PIPE_SYNC << 24, 0);
    // Use vertex RGB and constant opaque alpha in both cycles. Doom uses
    // interpolated vertex alpha for fog, even close enough to see the door.
    command(rt, &gfx, 0xfcffffff, 0xfffe7d3e);
    command(rt, &gfx, 0x0400207f, vertices); // F3DEX gSPVertex(v, 8, 0)
    strip(rt, &gfx, 0, 1);
    if (right)
        strip(rt, &gfx, 1, 2);
    strip(rt, &gfx, 2, 3);
    if (left)
        strip(rt, &gfx, 3, 0);
    command(rt, &gfx, RDP_CMD_PIPE_SYNC << 24, 0);
    command(rt, &gfx, 0xfc671604, 0xfffcff78); // R_RenderPlayerView wall combiner
    recomp_store32(rt, DOOM_FOV_GFX_CURSOR, gfx);
    recomp_s0_800060e8(rt, &scratch);
}
