#include "duke_bot_config.h"
#include "duke_display_config.h"
#include "duke_input_config.h"
#include "game.h"
#include "rdp_commands.h"
#include <stdio.h>
#include <string.h>

enum { Menu = 1, Gameplay = 2, Paused = 3, ScreenWidth = 320, ScreenHeight = 240, InsetX = 22, InsetY = 16 };

// One line per bot keeps simultaneous deaths visible through respawn.
static struct {
    char text[32];
    uint32_t tick;
} death_messages[DUKE_BOT_MAX_PLAYERS];

void duke_death_feedback_hook(Runtime *rt, MipsContext *ctx, RecompFunction original) {
    unsigned victim = (uint32_t)mips_reg_a0(ctx);
    unsigned humans = recomp_load16(rt, DUKE_DISPLAY_PLAYERS);
    unsigned count = recomp_load32(rt, DUKE_BOT_COUNT);
    if ((uint32_t)mips_reg_ra(ctx) == DUKE_INPUT_DEATH_FEEDBACK_RETURN && !recomp_load8(rt, DUKE_INPUT_INACTIVE) &&
        victim >= humans && victim < count && count <= DUKE_BOT_MAX_PLAYERS) {
        uint32_t player = DUKE_INPUT_PLAYER + victim * DUKE_BOT_PLAYER_SIZE;
        unsigned killer = recomp_load16(rt, player + DUKE_INPUT_FRAG_PLAYER);
        char *text = death_messages[victim].text;
        if (killer < count && killer != victim)
            snprintf(text, sizeof(death_messages[victim].text), "%s %u KILLED BOT %u",
                     killer < humans ? "PLAYER" : "BOT", killer + 1, victim + 1);
        else
            snprintf(text, sizeof(death_messages[victim].text), "BOT %u DIED", victim + 1);
        death_messages[victim].tick = recomp_load32(rt, DUKE_BOT_CLOCK);
    }
    original(rt, ctx);
}

void duke_hud_messages_hook(Runtime *rt, MipsContext *ctx, RecompFunction original) {
    original(rt, ctx);
    uint32_t now = recomp_load32(rt, DUKE_BOT_CLOCK);
    unsigned row = 0;
    for (unsigned i = 0; i < DUKE_BOT_MAX_PLAYERS; i++) {
        char *text = death_messages[i].text;
        if (!*text)
            continue;
        if (now - death_messages[i].tick >= 720) {
            *text = 0;
            continue;
        }
        // Guest gametext uses the o32 argument area and reads a NUL-terminated guest string.
        MipsContext call = *ctx;
        uint32_t sp = (uint32_t)mips_reg_sp(ctx) - 48;
        recomp_copy_to_ram(rt, sp + 16, (const uint8_t *)text, strlen(text) + 1);
        mips_reg_sp(&call) = mips_s32(sp);
        mips_reg_a0(&call) = mips_s32(UINT32_MAX);
        mips_reg_a1(&call) = 46 + 11 * row++;
        mips_reg_a2(&call) = mips_s32(sp + 16);
        recomp_lookup(rt, DUKE_DISPLAY_GAME_TEXT)(rt, &call);
    }
}

// Fit the frag matrix, deaths row and wins column between the title and the winner.
void duke_score_text_hook(Runtime *rt, MipsContext *ctx, RecompFunction original) {
    uint32_t caller = (uint32_t)mips_reg_ra(ctx);
    if (caller >= DUKE_DISPLAY_SCORE_TABLE_FIRST && caller <= DUKE_DISPLAY_SCORE_WINS_RETURN) {
        int count = (int)recomp_load32(rt, DUKE_BOT_COUNT);
        if (count > 4 && count <= DUKE_BOT_MAX_PLAYERS) {
            int x = (int16_t)mips_reg_a0(ctx), y = (int16_t)mips_reg_a1(ctx);
            int relative = x - (ScreenWidth - 55 - 25 * count) / 2;
            int left = (ScreenWidth - 140 - 17 * (count - 1)) / 2;
            if (relative < 0)
                x = left;
            else if (relative == 0)
                x = left + 20;
            else
                x = left + 60 + (relative - 20) * 17 / 25;
            mips_reg_a0(ctx) = mips_s32((uint32_t)x);
            if (y >= 86) {
                int row = (y - (caller == DUKE_DISPLAY_SCORE_WINS_RETURN ? 86 : 90)) / 17;
                mips_reg_a1(ctx) = 84 + row * 8;
            }
        }
    }
    original(rt, ctx);
}

void duke_score_wins_hook(Runtime *rt, MipsContext *ctx, RecompFunction original) {
    if ((uint32_t)mips_reg_ra(ctx) == DUKE_DISPLAY_SCORE_WINS_RETURN && recomp_load32(rt, DUKE_BOT_COUNT) > 4) {
        // Use the same small digits as the other cells in the expanded matrix.
        recomp_lookup(rt, DUKE_DISPLAY_GAME_TEXT)(rt, ctx);
        return;
    }
    original(rt, ctx);
}

static inline uint64_t rdp_scissor(uint64_t left, uint64_t top, uint64_t right, uint64_t bottom) {
    /* G_SETSCISSOR stores each coordinate in unsigned 10.2 fixed point. */
    return ((uint64_t)RDP_CMD_SET_SCISSOR << 56) | (left << 46) | (top << 34) | (right << 14) | (bottom << 2);
}

void duke_display_hook(Runtime *rt, MipsContext *ctx, RecompFunction original) {
    unsigned state = recomp_load8(rt, DUKE_DISPLAY_STATE);
    if (state != Gameplay && state != Paused)
        memset(death_messages, 0, sizeof(death_messages));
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
        if ((first >> 24) != RDP_CMD_SET_SCISSOR)
            continue;
        uint64_t scissor = ((uint64_t)first << 32) | recomp_ram_load32(rt->rdram, address + 4);
        if (scissor == rdp_scissor(22, 16, 298, 224) || scissor == rdp_scissor(21, 15, 299, 225) ||
            scissor == rdp_scissor(21, 16, 299, 224))
            recomp_ram_store64(rt->rdram, address, rdp_scissor(0, 0, ScreenWidth, ScreenHeight));
    }
}

void duke_view_tint_hook(Runtime *rt, MipsContext *ctx, RecompFunction original) {
    unsigned slot = recomp_load8(rt, DUKE_DISPLAY_VIEW_PLAYER);
    if (slot < 4 && recomp_load16(rt, DUKE_INPUT_PLAYER + slot * DUKE_BOT_PLAYER_SIZE + DUKE_BOT_DEAD))
        return;
    original(rt, ctx);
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
