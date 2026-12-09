#include "fov.h"
#include "doom_fov_config.h"
#include "fov_control.h"
#include "frame_rate.h"
#include "game.h"
#include "rdp_commands.h"
#include "render_pose.h"
#include <math.h>

static const double radians = 0.017453292519943295; /* pi / 180 */
static RecompFov fov;
static int32_t selected_scale = 65536, world_scale = 65536, visibility_scale = 65536;
static double mouse_pitch, previous_mouse_pitch, pitch_limit = 35;
static int32_t world_pitch;
static bool live_sky;
static int sky_shift; // Screen-space horizon displacement in RDP quarter-pixels.

void doom64_adjust_pitch(double degrees) {
    mouse_pitch = fmax(-pitch_limit, fmin(pitch_limit, mouse_pitch + degrees));
}

void doom64_reset_pitch(void) {
    mouse_pitch = previous_mouse_pitch = 0;
}

void doom64_fov_begin_tick(void) {
    previous_mouse_pitch = mouse_pitch;
}

static void adjust(int steps) {
    if (recomp_fov_adjust(&fov, steps)) {
        selected_scale =
            recomp_fov_enabled(&fov) ? (int32_t)lround(65536.0 / tan(fov.horizontal * radians / 2)) : 65536;
        // Keep even the steepest corner in front of the horizontal BSP near plane,
        // allowing headroom for the native weapon kick.
        pitch_limit = fmin(35.0, 80.0 - atan(0.75 * 65536 / selected_scale) / radians);
        doom64_adjust_pitch(0);
    }
}

void doom64_fov_init(RecompRenderer *renderer) {
    // R_Init's symmetric frustum is eight units deep and sixteen units wide.
    recomp_fov_init(&fov, 2 * atan(6.0 / 8) / radians, 4.0 / 3);
    recomp_renderer_set_fov_hook(renderer, adjust);
}

void doom64_world_view(Runtime *rt, MipsContext *ctx, RecompFunction original) {
    bool midpoint = doom64_midpoint_frame() && (uint32_t)mips_reg_ra(ctx) == DOOM_FOV_WORLD_RETURN;
    if (midpoint)
        doom64_pose_apply(rt);
    double pitch = midpoint ? (previous_mouse_pitch + mouse_pitch) * 0.5 : mouse_pitch;
    live_sky = (uint32_t)mips_reg_ra(ctx) == DOOM_FOV_WORLD_RETURN && !recomp_load32(rt, DOOM_FOV_DEMO_PLAYBACK) &&
               recomp_load32(rt, DOOM_FOV_CAMERA) == recomp_load32(rt, DOOM_FOV_PLAYER);
    if (live_sky && (pitch || selected_scale != 65536)) {
        world_scale = visibility_scale = selected_scale;
        world_pitch = (int32_t)lround(pitch * (8192.0 / 360.0));
    }
    original(rt, ctx);
    if (midpoint)
        doom64_pose_restore(rt);
    world_scale = visibility_scale = 65536;
    world_pitch = 0;
    sky_shift = 0;
    live_sky = false;
}

int32_t doom64_view_pitch(int32_t recoil) {
    if (!world_pitch)
        return recoil;
    int32_t pitch = (uint32_t)(world_pitch + recoil) & 8191;
    // The nearest horizontal depth of a tilted frustum corner, relative to
    // eye-space depth, is cos(p) - tan(vertical FOV / 2) * abs(sin(p)).
    // Apply this to Doom's column tests only. The GPU uses the real rotation.
    double angle = pitch * (360.0 / 8192) * radians;
    visibility_scale = (int32_t)fmax(1, floor(world_scale * cos(angle) - (0.75 * 65536) * fabs(sin(angle))));
    // The stock sky projection has a focal length of 160 native pixels.
    // Translate its horizon by the world camera's projected pitch.
    sky_shift = (int)lround(4 * 160 * (world_scale / 65536.0) * tan(angle));
    return pitch;
}

void doom64_sky_quad(Runtime *rt, MipsContext *ctx, RecompFunction original) {
    // Fire and clouds end at the horizon. The cartridge assumes the map
    // covers the lower half. Clear exposed sky below it before either pass
    // sets its own cycle and render mode, including when returning to level.
    int horizon = (120 * 4 + sky_shift) / 4;
    if (live_sky && horizon < 240) {
        uint32_t top = horizon > 0 ? (uint32_t)horizon << 2 : 0;
        const uint32_t clear[][2] = {{RDP_CMD_PIPE_SYNC << 24, 0},
                                     {0xba001402, 0x00300000}, // G_CYC_FILL
                                     {0xb900031d, 0},          // G_RM_NOOP
                                     {RDP_CMD_SET_FILL_COLOR << 24, 0},
                                     {(RDP_CMD_FILL_RECT << 24) | (319 << 14) | (239 << 2), top},
                                     {RDP_CMD_PIPE_SYNC << 24, 0}};
        uint32_t gfx = recomp_load32(rt, DOOM_FOV_GFX_CURSOR);
        for (unsigned i = 0; i < sizeof(clear) / sizeof(clear[0]); i++, gfx += 8) {
            recomp_store32(rt, gfx, clear[i][0]);
            recomp_store32(rt, gfx + 4, clear[i][1]);
        }
        recomp_store32(rt, DOOM_FOV_GFX_CURSOR, gfx);
    }
    original(rt, ctx);
    if (!sky_shift)
        return;
    uint32_t end = recomp_load32(rt, DOOM_FOV_VERTEX_CURSOR), quad = end - 4 * 16;
    // The clouds recede in depth. Moving each row proportionally to Z
    // translates the entire projected quad by the same screen distance.
    for (uint32_t v = quad; v < end; v += 16) {
        int y = (int16_t)recomp_load16(rt, v + 2), z = (int16_t)recomp_load16(rt, v + 4);
        recomp_store16(rt, v + 2, (uint16_t)lround(y + z * (sky_shift / 640.0)));
    }
    if (sky_shift < 0)
        return;

    // Looking up exposes more sky above the original top edge. Extend the
    // cloud plane and its repeating UVs to the viewport. Fire is a flat
    // picture with a finite top, so carry its uppermost texel row overhead.
    for (unsigned i = 0; i < 2; i++) {
        uint32_t top = quad + 16 * i, bottom = quad + 16 * (3 - i), extra = end + 16 * i;
        for (unsigned j = 0; j < 16; j += 4)
            recomp_store32(rt, extra + j, recomp_load32(rt, top + j));
        int y = (int16_t)recomp_load16(rt, top + 2), z = (int16_t)recomp_load16(rt, top + 4);
        int dy = y - (int16_t)recomp_load16(rt, bottom + 2), dz = z - (int16_t)recomp_load16(rt, bottom + 4);
        // The upper clipping plane is y = -0.75*z. Extend one unit past it.
        double extension = (1 - 0.75 * z - y) / (dy + 0.75 * dz);
        int new_z = (int)lround(z + extension * dz);
        recomp_store16(rt, extra + 2, (uint16_t)(int)ceil(1 - 0.75 * new_z));
        recomp_store16(rt, extra + 4, (uint16_t)new_z);
        if (dz) {
            int t = (int16_t)recomp_load16(rt, top + 10);
            int dt = t - (int16_t)recomp_load16(rt, bottom + 10);
            recomp_store16(rt, extra + 10, (uint16_t)lround(t + extension * dt));
        }
    }
    // Both checked routines end with gSPVertex followed by two triangles.
    // Load the two new vertices along with the original four.
    uint32_t gfx = recomp_load32(rt, DOOM_FOV_GFX_CURSOR);
    recomp_store32(rt, gfx - 24, 0x0400185f); // gSPVertex(quad, 6, 0)
    recomp_store32(rt, gfx, 0xb108020a);      // gSP2Triangles(4,1,5, 4,0,1)
    recomp_store32(rt, gfx + 4, 0x00080002);
    recomp_store32(rt, DOOM_FOV_GFX_CURSOR, gfx + 8);
    recomp_store32(rt, DOOM_FOV_VERTEX_CURSOR, end + 2 * 16);
}

typedef struct {
    int top, bottom;
} SkyRows;

static SkyRows draw_sky_picture(Runtime *rt, MipsContext *ctx, RecompFunction original, int shift) {
    uint32_t start = recomp_load32(rt, DOOM_FOV_GFX_CURSOR);
    bool mountain = (int32_t)mips_reg_a1(ctx) == 170;
    original(rt, ctx);
    uint32_t end = recomp_load32(rt, DOOM_FOV_GFX_CURSOR);
    SkyRows rows = {0};
    for (uint32_t gfx = start; gfx + 24 <= end; gfx += 8) {
        uint32_t rect = recomp_load32(rt, gfx);
        if ((rect >> 24) != RDP_CMD_TEX_RECT)
            continue;
        uint32_t origin = recomp_load32(rt, gfx + 4);
        // The ROM masks each signed row to the texrect's 12-bit field.
        int top = (int)(origin & 0x7ff) - (int)(origin & 0x800) + shift;
        int bottom = (int)(rect & 0x7ff) - (int)(rect & 0x800) + shift;
        if (rows.bottom == rows.top)
            rows.top = top;
        rows.bottom = bottom;
        if (mountain && gfx + 24 == end && bottom < 240 * 4) {
            // Below the foothills the ROM expects foreground geometry. Where
            // pitch exposes that edge, mirror the final TMEM strip at its
            // native density so the previous frame cannot show through.
            unsigned height = (unsigned)(bottom - top) / 4;
            if (height && !(height & (height - 1))) {
                unsigned mask = 0;
                while (height >>= 1)
                    mask++;
                uint32_t tile = gfx - 16; // SetTile, SetTileSize, TextureRectangle.
                recomp_store32(rt, tile + 4, recomp_load32(rt, tile + 4) | (1u << 18) | (mask << 14));
                bottom = 240 * 4;
            }
        }
        if (bottom <= 0 || top >= 240 * 4) {
            // Drop the complete F3DEX texrect packet, including its two halves.
            for (unsigned i = 0; i < 24; i += 8)
                recomp_store32(rt, gfx + i, 0);
        } else {
            if (top < 0) {
                // The hidden rows also advance T: 10.2 screen to 10.5 texels.
                recomp_store16(rt, gfx + 14, (uint16_t)(recomp_load16(rt, gfx + 14) - 8 * top));
                top = 0;
            }
            if (bottom > 240 * 4)
                bottom = 240 * 4;
            recomp_store32(rt, gfx, (rect & ~0xfffu) | (unsigned)bottom);
            recomp_store32(rt, gfx + 4, (origin & ~0xfffu) | (unsigned)top);
        }
        gfx += 16;
    }
    return rows;
}

void doom64_sky_picture(Runtime *rt, MipsContext *ctx, RecompFunction original) {
    int anchor = (int32_t)mips_reg_a1(ctx);
    if (!live_sky) {
        original(rt, ctx);
        return;
    }
    MipsContext args = *ctx;
    SkyRows rows = draw_sky_picture(rt, ctx, original, sky_shift);
    int height = rows.bottom - rows.top;
    if (anchor == 170 || height <= 0)
        return;
    // The first sheet reaches upward. The evil sky draws a second sheet
    // at row 240, over the lower part of the first field.
    for (int offset = 0; anchor == 128 && rows.top + offset > 0;) {
        offset -= height;
        MipsContext copy = args;
        draw_sky_picture(rt, &copy, original, sky_shift + offset);
    }
    for (int offset = 0; rows.bottom + offset < 240 * 4;) {
        offset += height;
        MipsContext copy = args;
        draw_sky_picture(rt, &copy, original, sky_shift + offset);
    }
}

int32_t doom64_fov_lateral(int32_t x) {
    // BSP extents, cached wall endpoints and actor side tests keep their native
    // depth. This maps a wider view onto Doom's same 320 occlusion columns.
    return visibility_scale == 65536 ? x : (int32_t)((int64_t)x * visibility_scale / 65536);
}

void doom64_world_geometry(Runtime *rt, MipsContext *ctx, RecompFunction original) {
    if (world_scale != 65536 && (uint32_t)mips_reg_ra(ctx) == DOOM_FOV_GEOMETRY_RETURN) {
        // Each bank holds four matrices. Doom just advanced past the three
        // model matrices and has drawn its sky using the stock projection.
        uint32_t matrix = recomp_load32(rt, DOOM_FOV_MATRIX_CURSOR);
        recomp_game_require(matrix == DOOM_FOV_MATRIX_POOL + 3 * 64 || matrix == DOOM_FOV_MATRIX_POOL + 7 * 64,
                            "unexpected Doom 64 world matrix cursor", matrix);
        uint32_t gfx = recomp_load32(rt, DOOM_FOV_GFX_CURSOR);
        uint32_t base = recomp_load32(rt, DOOM_FOV_GFX_BASE);
        recomp_game_require(gfx >= base && gfx - base < 5120 * 8 && !(gfx & 7),
                            "unexpected Doom 64 world display list cursor", gfx);
        for (unsigned i = 0; i < 64; i += 4)
            recomp_store32(rt, matrix + i, recomp_load32(rt, DOOM_FOV_PROJECTION + i));
        // N64 Mtx stores the integer halves first, followed by the fractions.
        for (unsigned diagonal = 0; diagonal <= 5; diagonal += 5) {
            uint32_t word = (uint32_t)recomp_load16(rt, matrix + 2 * diagonal) << 16 |
                            recomp_load16(rt, matrix + 32 + 2 * diagonal);
            uint32_t scaled = ((uint64_t)word * (uint32_t)world_scale + 32768) >> 16;
            recomp_store16(rt, matrix + 2 * diagonal, scaled >> 16);
            recomp_store16(rt, matrix + 32 + 2 * diagonal, (uint16_t)scaled);
        }
        recomp_store32(rt, gfx, 0x01030040); // gSPMatrix(PROJECTION | LOAD | NOPUSH)
        recomp_store32(rt, gfx + 4, matrix & 0x1fffffff);
        recomp_store32(rt, DOOM_FOV_GFX_CURSOR, gfx + 8);
        recomp_store32(rt, DOOM_FOV_MATRIX_CURSOR, matrix + 64);
    }
    original(rt, ctx);
}
