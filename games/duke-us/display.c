#include "duke_display_config.h"
#include "game.h"
#include <string.h>

enum { Menu = 1, Gameplay = 2, Paused = 3, ScreenWidth = 320, ScreenHeight = 240, InsetX = 22, InsetY = 16 };

static inline uint64_t rdp_scissor(uint64_t left, uint64_t top, uint64_t right, uint64_t bottom) {
    /* G_SETSCISSOR stores each coordinate in unsigned 10.2 fixed point. */
    return (UINT64_C(0xed) << 56) | (left << 46) | (top << 34) | (right << 14) | (bottom << 2);
}

void duke_display_hook(Runtime *rt, MipsContext *ctx, RecompFunction original) {
    unsigned state = recomp_load8(rt, DUKE_DISPLAY_STATE);
    if (state != Menu && ((state != Gameplay && state != Paused) || recomp_load16(rt, DUKE_DISPLAY_PLAYERS) != 1)) {
        original(rt, ctx);
        return;
    }

    uint32_t start = recomp_load32(rt, DUKE_DISPLAY_CURSOR);
    original(rt, ctx);
    uint32_t end = recomp_load32(rt, DUKE_DISPLAY_CURSOR);
    if (end == start)
        return;
    recomp_game_require(end > start && !((start | end) & 7), "invalid Duke display-list extent", start);
    uint32_t physical = recomp_ram_address(rt, start, end - start);
    /* The RSP viewport and camera already span the whole framebuffer. Only
     * widen the stock world/HUD scissors and their one-pixel UI variants. */
    for (uint32_t offset = 0; offset < end - start; offset += 8) {
        uint32_t address = physical + offset;
        uint32_t first = recomp_ram_load32(rt->rdram, address);
        if ((first >> 24) != 0xed)
            continue;
        uint64_t scissor = ((uint64_t)first << 32) | recomp_ram_load32(rt->rdram, address + 4);
        if (scissor == rdp_scissor(22, 16, 298, 224) || scissor == rdp_scissor(21, 15, 299, 225) ||
            scissor == rdp_scissor(21, 16, 299, 224))
            recomp_ram_store64(rt->rdram, address, rdp_scissor(0, 0, ScreenWidth, ScreenHeight));
    }
}

void duke_perimeter_hook(Runtime *rt, MipsContext *ctx, RecompFunction original) {
    original(rt, ctx);
    if (recomp_load16(rt, DUKE_DISPLAY_PLAYERS) == 1) {
        /* The verified single-player tail emits four texture rectangles, each
         * with two GBI half commands, after restoring the full scissor and RDP state. */
        uint32_t end = recomp_load32(rt, DUKE_DISPLAY_CURSOR);
        recomp_store32(rt, DUKE_DISPLAY_CURSOR, end - 4 * 3 * 8);
    }
}

void duke_hud_bounds_hook(Runtime *rt, MipsContext *ctx, RecompFunction original) {
    if ((uint32_t)mips_reg_ra(ctx) != DUKE_DISPLAY_HUD_BOUNDS_RETURN || recomp_load16(rt, DUKE_DISPLAY_PLAYERS) != 1) {
        original(rt, ctx);
        return;
    }
    /* getviewborder writes four output shorts. Only the status-bar caller
     * uses the revised anchors for its icons, numbers and centered crosshair. */
    uint32_t x1 = (uint32_t)mips_reg_a1(ctx), y1 = (uint32_t)mips_reg_a2(ctx), x2 = (uint32_t)mips_reg_a3(ctx);
    uint32_t y2 = recomp_load32(rt, (uint32_t)mips_reg_sp(ctx) + 0x10);
    original(rt, ctx);
    recomp_store16(rt, x1, 0);
    recomp_store16(rt, y1, 0);
    recomp_store16(rt, x2, ScreenWidth);
    recomp_store16(rt, y2, ScreenHeight);
}

void duke_weapon_position_hook(Runtime *rt, MipsContext *ctx, RecompFunction original) {
    uint32_t caller = (uint32_t)mips_reg_ra(ctx);
    /* These contiguous weapon, hand and mask draw routines submit each animated
     * component and its muzzle flash at an integer screen position. */
    if (caller > DUKE_DISPLAY_WEAPON_START && caller < DUKE_DISPLAY_WEAPON_END &&
        recomp_load16(rt, DUKE_DISPLAY_PLAYERS) == 1)
        mips_reg_a1(ctx) = mips_s32((uint32_t)mips_reg_a1(ctx) + InsetY);
    original(rt, ctx);
}

static uint32_t float_bits(float value) {
    uint32_t bits;
    memcpy(&bits, &value, sizeof(bits));
    return bits;
}

static void offset_coordinate(uint32_t *bits, float offset) {
    float value;
    memcpy(&value, bits, sizeof(value));
    *bits = float_bits(value + offset);
}

void duke_sprite_hook(Runtime *rt, MipsContext *ctx, RecompFunction original) {
    uint32_t caller = (uint32_t)mips_reg_ra(ctx);
    if (caller == DUKE_DISPLAY_TITLE_RETURN) {
        /* The title tile contains 208 rows. The sprite code advances its strip
         * edges from row 0 to 207 around an origin at row 104. Map these edges
         * to 0 and 240 while keeping the displayed picture centered. */
        mips_reg_a2(ctx) = mips_s32(float_bits(100.0f * ScreenWidth / 276.0f));
        mips_reg_a3(ctx) = mips_s32(float_bits(100.0f * ScreenHeight / 207.0f));
        ctx->fpr[14] = float_bits(ScreenHeight * 104.0f / 207.0f);
    } else if (recomp_load16(rt, DUKE_DISPLAY_PLAYERS) == 1) {
        if (caller == DUKE_DISPLAY_LEFT_PANEL_RETURN || caller == DUKE_DISPLAY_LEFT_OVERLAY_RETURN)
            offset_coordinate(&ctx->fpr[12], -InsetX);
        else if (caller == DUKE_DISPLAY_RIGHT_PANEL_RETURN || caller == DUKE_DISPLAY_RIGHT_OVERLAY_RETURN)
            offset_coordinate(&ctx->fpr[12], InsetX);
        else if (caller == DUKE_DISPLAY_FIST_RETURN)
            offset_coordinate(&ctx->fpr[14], InsetY);
    }
    original(rt, ctx);
}
