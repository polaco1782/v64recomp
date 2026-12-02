#include "game.h"

// Keep empty and out-of-range reads from reaching the stock blocking DMA wrapper.
void mm_flash_read(Runtime *rt, MipsContext *ctx, RecompFunction original) {
    uint32_t page = mips_reg_a1(ctx), pages = mips_reg_a2(ctx);
    if (!recomp_load32(rt, 0x801fbe2c) || !recomp_flash_valid_range(page, pages)) {
        mips_reg_v0(ctx) = mips_s32(-1);
    } else if (pages) {
        original(rt, ctx);
    } else {
        mips_reg_v0(ctx) = 0;
    }
}

// Commit the game's sector erase and page programming as one save update.
void mm_flash_program(Runtime *rt, MipsContext *ctx, RecompFunction original) {
    (void)original;
    bool saved = recomp_load32(rt, 0x801fbe2c) &&
                 recomp_flash_program_sector(rt, mips_reg_a1(ctx), mips_reg_a0(ctx), mips_reg_a2(ctx));
    mips_reg_v0(ctx) = mips_s32(saved ? 0 : -1);
}
