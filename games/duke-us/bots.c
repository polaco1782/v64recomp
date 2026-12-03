#include "bot_navigation.h"
#include "duke_bot_config.h"
#include "duke_input_config.h"
#include "game.h"
#include <math.h>
#include <stdlib.h>

enum {
    MaxPlayers = 4,
    MaxSprites = 2000,
    MaxSectors = 657,
    EyeHeight = 48 << 8,
    Fire = 1 << 2,
    CombatAim = 1 << 23,
    Pistol = 1,
    Shotgun = 2,
    Chaingun = 3,
    AlternatePistol = 12,
};

static uint32_t player_address(unsigned slot) {
    return DUKE_INPUT_PLAYER + slot * DUKE_BOT_PLAYER_SIZE;
}

static uint32_t sprite_address(Runtime *rt, unsigned slot) {
    unsigned index = recomp_load16(rt, player_address(slot) + DUKE_BOT_SPRITE_INDEX);
    return index < MaxSprites ? DUKE_BOT_SPRITES + index * DUKE_BOT_SPRITE_SIZE : 0;
}

static bool visible(Runtime *rt, const MipsContext *ctx, uint32_t from, uint32_t to) {
    unsigned sector = recomp_load16(rt, from + DUKE_BOT_SPRITE_SECTOR);
    unsigned other = recomp_load16(rt, to + DUKE_BOT_SPRITE_SECTOR);
    if (sector >= MaxSectors || other >= MaxSectors)
        return false;
    // Match the cartridge's eye-to-eye portal test, with a private o32 outgoing argument area.
    MipsContext call = *ctx;
    uint32_t sp = (uint32_t)mips_reg_sp(ctx) - 32;
    mips_reg_sp(&call) = mips_s32(sp);
    mips_reg_a0(&call) = mips_s32(recomp_load32(rt, from));
    mips_reg_a1(&call) = mips_s32(recomp_load32(rt, from + 4));
    mips_reg_a2(&call) = mips_s32(recomp_load32(rt, from + 8) - EyeHeight);
    mips_reg_a3(&call) = sector;
    recomp_store32(rt, sp + 16, recomp_load32(rt, to));
    recomp_store32(rt, sp + 20, recomp_load32(rt, to + 4));
    recomp_store32(rt, sp + 24, recomp_load32(rt, to + 8) - EyeHeight);
    recomp_store32(rt, sp + 28, other);
    recomp_lookup(rt, DUKE_BOT_CANSEE)(rt, &call);
    return mips_reg_v0(&call) != 0;
}

static int64_t separation(Runtime *rt, uint32_t a, uint32_t b, unsigned axis) {
    int64_t x = (int32_t)recomp_load32(rt, a + axis);
    int64_t y = (int32_t)recomp_load32(rt, b + axis);
    return llabs(x - y);
}

void duke_bot_target_hook(Runtime *rt, MipsContext *ctx, RecompFunction original) {
    uint32_t caller = (uint32_t)mips_reg_ra(ctx);
    unsigned bot = (uint32_t)mips_reg_a0(ctx);
    uint32_t out = (uint32_t)mips_reg_a1(ctx);
    original(rt, ctx);
    if (caller != DUKE_BOT_TARGET_RETURN || recomp_load8(rt, DUKE_INPUT_INACTIVE))
        return;
    unsigned count = recomp_load32(rt, DUKE_BOT_COUNT);
    unsigned closest = (uint32_t)mips_reg_v0(ctx);
    if (count < 3 || count > MaxPlayers || bot >= count || closest >= count || closest == bot)
        return;
    uint32_t from = sprite_address(rt, bot), first = sprite_address(rt, closest);
    if (!from || !first || visible(rt, ctx, from, first))
        return;

    // Keep the ROM's pursuit destination when every live opponent is out of sight.
    int64_t best = INT32_MAX;
    for (unsigned slot = 0; slot < count; slot++) {
        if (slot == bot || slot == closest || recomp_load16(rt, player_address(slot) + DUKE_BOT_DEAD))
            continue;
        uint32_t sprite = sprite_address(rt, slot);
        if (!sprite || (int16_t)recomp_load16(rt, sprite + DUKE_BOT_SPRITE_HEALTH) <= 0)
            continue;
        int64_t distance =
            separation(rt, from, sprite, 0) + separation(rt, from, sprite, 4) + (separation(rt, from, sprite, 8) >> 4);
        if (distance < best && visible(rt, ctx, from, sprite)) {
            best = distance;
            mips_reg_v0(ctx) = slot;
            recomp_store32(rt, out, (uint32_t)distance);
        }
    }
}

// Probe a short step on copies of the player's coordinates. clipmove slides
// along walls, so score progress in the requested direction, including slides.
static double clearance(Runtime *rt, const MipsContext *ctx, uint32_t player, int dx, int dy) {
    double length = hypot(dx, dy);
    double nx = dx / length, ny = dy / length;
    MipsContext call = *ctx;
    uint32_t sp = (uint32_t)mips_reg_sp(ctx) - 56;
    int32_t x = (int32_t)recomp_load32(rt, player + DUKE_BOT_POS_X);
    int32_t y = (int32_t)recomp_load32(rt, player + DUKE_BOT_POS_Y);
    mips_reg_sp(&call) = mips_s32(sp);
    mips_reg_a0(&call) = mips_s32(sp + 40);
    mips_reg_a1(&call) = mips_s32(sp + 44);
    mips_reg_a2(&call) = mips_s32(sp + 48);
    mips_reg_a3(&call) = mips_s32(sp + 52);
    // 384 map units of travel in Build's 14-bit fixed-point velocity.
    recomp_store32(rt, sp + 16, (uint32_t)(int32_t)(nx * (384 << 14)));
    recomp_store32(rt, sp + 20, (uint32_t)(int32_t)(ny * (384 << 14)));
    recomp_store32(rt, sp + 24, 164);
    recomp_store32(rt, sp + 28, 4 << 8);
    recomp_store32(rt, sp + 32, 4 << 8);
    recomp_store32(rt, sp + 36, 0x10001);
    recomp_store32(rt, sp + 40, (uint32_t)x);
    recomp_store32(rt, sp + 44, (uint32_t)y);
    recomp_store32(rt, sp + 48, recomp_load32(rt, player + DUKE_BOT_POS_Z));
    recomp_store16(rt, sp + 52, recomp_load16(rt, player + DUKE_BOT_SECTOR));
    recomp_lookup(rt, DUKE_BOT_CLIPMOVE)(rt, &call);
    if (recomp_load16(rt, sp + 52) >= MaxSectors)
        return 0;
    return ((double)(int32_t)recomp_load32(rt, sp + 40) - x) * nx +
           ((double)(int32_t)recomp_load32(rt, sp + 44) - y) * ny;
}

static bool steer_around_obstacle(Runtime *rt, const MipsContext *ctx, unsigned bot, uint32_t command) {
    if (recomp_load32(rt, DUKE_BOT_BLOCKED + bot * 4) < 6)
        return false;
    int x = (int16_t)recomp_load16(rt, command + 2);
    int y = (int16_t)recomp_load16(rt, command + 4);
    uint32_t player = player_address(bot);
    if ((!x && !y) || recomp_load16(rt, player + DUKE_BOT_SECTOR) >= MaxSectors)
        return false;
    double ahead = clearance(rt, ctx, player, x, y);
    if (ahead >= 300)
        return false;
    double left = clearance(rt, ctx, player, x - 2 * y, y + 2 * x);
    double right = clearance(rt, ctx, player, x + 2 * y, y - 2 * x);
    if (fmax(left, right) <= ahead + 48)
        return false;
    int side = left == right ? ((bot & 1) ? 1 : -1) : (left > right ? 1 : -1);
    recomp_store16(rt, command + 2, (uint16_t)((x - side * 2 * y) / 3));
    recomp_store16(rt, command + 4, (uint16_t)((y + side * 2 * x) / 3));
    return true;
}

static void aim_weapon(Runtime *rt, unsigned bot, uint32_t command, uint32_t bits, unsigned target, unsigned count) {
    if (target == bot || target >= count) {
        recomp_store32(rt, command + 8, bits & ~Fire);
        return;
    }
    unsigned weapon = recomp_load16(rt, player_address(bot) + DUKE_BOT_WEAPON);
    if (weapon != Pistol && weapon != Shotgun && weapon != Chaingun && weapon != AlternatePistol)
        return;

    // The signed turn request is half the remaining heading error before the
    // outer computerinput routine applies the selected difficulty's turn speed.
    int turn = (int8_t)recomp_load8(rt, command);
    uint32_t sprite = sprite_address(rt, target);
    unsigned skill = recomp_load32(rt, DUKE_BOT_SKILL);
    if (skill > 4 || !sprite)
        return;
    unsigned burst_tick = recomp_load32(rt, DUKE_BOT_CLOCK) / 4;
    bool aligned = abs(turn) <= (weapon == Shotgun ? 32 : 20);
    bool burst = (burst_tick + 3 * bot) % 12 < 3 + 2 * skill;
    bool shoot = aligned && burst && recomp_load8(rt, sprite + DUKE_BOT_SPRITE_HEIGHT) >= 32;
    recomp_store32(rt, command + 8, shoot ? bits | Fire : bits & ~Fire);
}

void duke_bot_command_hook(Runtime *rt, MipsContext *ctx, RecompFunction original) {
    unsigned bot = (uint32_t)mips_reg_a0(ctx);
    uint32_t command = (uint32_t)mips_reg_a1(ctx);
    if ((uint32_t)mips_reg_ra(ctx) != DUKE_BOT_COMMAND_RETURN || recomp_load8(rt, DUKE_INPUT_INACTIVE)) {
        original(rt, ctx);
        return;
    }
    unsigned count = recomp_load32(rt, DUKE_BOT_COUNT);
    if (count > MaxPlayers || bot >= count) {
        original(rt, ctx);
        return;
    }
    uint32_t goal = DUKE_BOT_GOALS + bot * 4;
    // A new match may have fewer slots than the last one.
    if (recomp_load32(rt, goal) >= count)
        recomp_store32(rt, goal, bot);
    original(rt, ctx);
    if (recomp_load16(rt, player_address(bot) + DUKE_BOT_DEAD)) {
        duke_bot_navigation_reset(bot);
        return;
    }
    uint32_t bits = recomp_load32(rt, command + 8);
    // Pulse the normal next-weapon input until the selector reaches a loaded
    // upgrade. The ROM commits that selection after the button is released.
    uint32_t player = player_address(bot);
    unsigned held = recomp_load16(rt, player + DUKE_BOT_WEAPON);
    unsigned selected = recomp_load16(rt, player + DUKE_BOT_SELECTED_WEAPON);
    unsigned tick = recomp_load32(rt, DUKE_BOT_CLOCK) / 8;
    if ((held == Pistol || held == AlternatePistol || held == 0) && !(bits & 0xf00) && (tick + bot) % 6 == 0) {
        static const uint8_t upgrades[] = {Shotgun, Chaingun, 4, 10, 6, 8};
        for (unsigned i = 0; i < sizeof(upgrades) / sizeof(upgrades[0]); i++) {
            unsigned slot = upgrades[i];
            if (!recomp_load8(rt, player + DUKE_BOT_WEAPONS + slot) ||
                !recomp_load16(rt, player + DUKE_BOT_AMMO + slot * 2))
                continue;
            if (selected != slot && !(slot == Shotgun && selected == 13) && !(slot == 8 && selected == 14))
                recomp_store32(rt, command + 8, bits | 0xc00);
            break;
        }
    }
    duke_bot_navigate(rt, bot, command, (bits & CombatAim) != 0);
    bits = recomp_load32(rt, command + 8);
    bool sidestep = false;
    if (bits & CombatAim)
        aim_weapon(rt, bot, command, bits, recomp_load32(rt, goal), count);
    else
        sidestep = steer_around_obstacle(rt, ctx, bot, command);
#ifdef RECOMP_DEBUG
    duke_bot_trace_command(rt, bot, command, sidestep);
#else
    (void)sidestep;
#endif
}
