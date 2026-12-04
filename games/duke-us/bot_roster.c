#include "bot_navigation.h"
#include "duke_bot_config.h"
#include "duke_input_config.h"
#include "runtime_debug.h"

enum { RetailSlots = 4, MaxSprites = 2000, QuoteBytes = 32 };

void duke_bot_init_quotes(Runtime *rt) {
    // The HUD reads the retail buffers for local players. The translated death
    // handler also needs a writable destination for each additional bot.
    for (unsigned i = 0; i < DUKE_BOT_MAX_PLAYERS; i++) {
        uint32_t text = i < RetailSlots ? recomp_load32(rt, DUKE_BOT_ROM_QUOTES + 4 * i)
                                        : DUKE_BOT_QUOTES + 4 * DUKE_BOT_MAX_PLAYERS + QuoteBytes * (i - RetailSlots);
        recomp_store32(rt, DUKE_BOT_QUOTES + 4 * i, text);
    }
}

static unsigned bot_count(unsigned choice) {
    return choice > 0 && choice < RetailSlots ? 1u << choice : choice;
}

void duke_bot_label_hook(Runtime *rt, MipsContext *ctx, RecompFunction original) {
    if ((uint32_t)mips_reg_ra(ctx) == DUKE_BOT_LABEL_RETURN)
        mips_reg_a2(ctx) = bot_count((uint32_t)mips_reg_a2(ctx));
    original(rt, ctx);
}

void duke_bot_match_hook(Runtime *rt, MipsContext *ctx, RecompFunction original) {
    if ((uint32_t)mips_reg_ra(ctx) == DUKE_BOT_MATCH_RETURN) {
        unsigned humans = recomp_load16(rt, DUKE_INPUT_PLAYERS);
        unsigned total = recomp_load32(rt, DUKE_BOT_COUNT);
        if (humans && humans <= total && total <= RetailSlots) {
            unsigned bots = bot_count(total - humans);
            recomp_store32(rt, DUKE_BOT_COUNT, humans + bots);
            RECOMP_LOG("dukebot", "starting match with %u local players and %u bots", humans, bots);
        }
    }
    original(rt, ctx);
}

static DukeBotPosition extra_start(Runtime *rt, const MipsContext *ctx, const DukeBotPosition *starts,
                                   unsigned authored, unsigned used) {
    static const int steps[][2] = {{512, 0},   {0, 512},    {-512, 0},    {0, -512},
                                   {384, 384}, {-384, 384}, {-384, -384}, {384, -384}};
    for (unsigned i = 0; i < authored; i++) {
        // Search around a multiplayer marker before using the human's primary start.
        DukeBotPosition base = starts[(used + i + 1) % authored];
        for (unsigned j = 0; j < 8; j++) {
            const int *step = steps[(used + j) % 8];
            DukeBotPosition pos = duke_bot_clip_step(rt, ctx, base, step[0] * 16384, step[1] * 16384);
            if (pos.sector != base.sector)
                continue;
            unsigned k = 0;
            for (; k < used; k++) {
                double dx = (double)pos.x - starts[k].x, dy = (double)pos.y - starts[k].y;
                if (pos.sector == starts[k].sector && dx * dx + dy * dy < 320 * 320)
                    break;
            }
            if (k == used)
                return pos;
        }
    }
    return starts[used % authored];
}

void duke_bot_spawn_hook(Runtime *rt, MipsContext *ctx, RecompFunction original) {
    unsigned count = recomp_load32(rt, DUKE_BOT_COUNT);
    if ((uint32_t)mips_reg_ra(ctx) == DUKE_BOT_SPAWN_RETURN && count > RetailSlots && count <= DUKE_BOT_MAX_PLAYERS) {
        // Preserve the player's primary start. Add missing markers before the original
        // inserts it at the head of the list and initializes all participants.
        DukeBotPosition starts[DUKE_BOT_MAX_PLAYERS] = {{(int32_t)mips_reg_a1(ctx), (int32_t)mips_reg_a2(ctx),
                                                         (int32_t)mips_reg_a3(ctx), (int16_t)mips_reg_a0(ctx)}};
        unsigned found = 1;
        int id = (int16_t)recomp_load16(rt, DUKE_BOT_START_HEAD);
        while ((unsigned)id < MaxSprites && found < count) {
            uint32_t sprite = DUKE_BOT_SPRITES + (unsigned)id * DUKE_BOT_SPRITE_SIZE;
            starts[found++] = (DukeBotPosition){
                (int32_t)recomp_load32(rt, sprite), (int32_t)recomp_load32(rt, sprite + 4),
                (int32_t)recomp_load32(rt, sprite + 8), (int16_t)recomp_load16(rt, sprite + DUKE_BOT_SPRITE_SECTOR)};
            id = (int16_t)recomp_load16(rt, DUKE_BOT_START_NEXT + 2u * id);
        }
        uint32_t sp = (uint32_t)mips_reg_sp(ctx);
        for (unsigned i = found; i < count; i++) {
            starts[i] = extra_start(rt, ctx, starts, found, i);
            MipsContext call = *ctx;
            uint32_t frame = sp - 56;
            mips_reg_sp(&call) = mips_s32(frame);
            for (unsigned off = 16; off <= 48; off += 4)
                recomp_store32(rt, frame + off, recomp_load32(rt, sp + off));
            mips_reg_a0(&call) = (uint16_t)starts[i].sector;
            mips_reg_a1(&call) = mips_s32((uint32_t)starts[i].x);
            mips_reg_a2(&call) = mips_s32((uint32_t)starts[i].y);
            mips_reg_a3(&call) = mips_s32((uint32_t)starts[i].z);
            original(rt, &call);
        }
    }
    original(rt, ctx);
}
