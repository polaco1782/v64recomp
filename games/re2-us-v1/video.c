/* Native RE2 bilinear resize, adapted from Mupen64Plus RSP HLE re2.c.
 * Copyright (C) 2016 Gilles Siberlin. GPL-2.0-or-later.
 * Upstream revision: 8a7a472a7172eb2c8725b305eae26818ed7b51a2.
 * This program is free software, without warranty; see LICENSES and the
 * bundled Mupen64Plus-rsp-hle license for redistribution terms.
 */
#include "video.h"
#include "game.h"
#include "video_dsp.h"
#include "hash.h"
#include <string.h>

static bool hash_matches(Runtime *rt, uint32_t address, size_t size, const char *expected) {
    uint8_t image[4096], digest[32];

    recomp_game_require(size <= sizeof(image), "RE2 video fingerprint size", address);
    recomp_copy_from_physical(rt, image, address, size);
    if (!recomp_sha256(image, size, digest))
        return false;
    static const char hex[] = "0123456789abcdef";
    for (unsigned i = 0; i < 32; i++)
        if (hex[digest[i] >> 4] != expected[i * 2] || hex[digest[i] & 15] != expected[i * 2 + 1])
            return false;
    return true;
}

static bool dsp_pointer(Runtime *rt, uint32_t field, uint32_t physical) {
    uint32_t address = recomp_ram_load32(rt->rdram, field);
    /* The task may already contain the RSP bus address. CPU virtual pointers
     * must identify the same physical buffer as the microcode's mask. */
    return address == physical || recomp_ram_address(rt, address, 1) == physical;
}

static struct re2_rsp_resize resize_plan(Runtime *rt, const RecompTask *task) {
    uint8_t data[128];
    recomp_copy_from_physical(rt, data, task->physical_words[6], sizeof(data));
    struct re2_rsp_resize r;
    recomp_game_require(re2_rsp_resize_read(data, &r), "unsupported RE2 resize parameters", task->words[6]);
    recomp_game_require(dsp_pointer(rt, task->physical_words[6], r.src) &&
                            dsp_pointer(rt, task->physical_words[6] + 4, r.dst),
                        "RE2 resize pointers do not resolve to the DSP RAM window", task->words[6]);
    /* Validate the entire plan before any output. The RSP stages two complete
     * source rows, then reads its own output DMEM for the edge beyond pixel 319. */
    uint64_t last_y = (uint64_t)r.y0 + (uint64_t)(r.rows - 1) * r.y_ratio;
    recomp_game_require(last_y <= UINT32_MAX, "RE2 resize Y coordinate overflow", r.src);
    uint64_t source_end = (uint64_t)r.src + (last_y >> 16) * RE2_RSP_SRC_ROW + 2 * RE2_RSP_SRC_ROW;
    uint64_t output_end = (uint64_t)r.dst + (uint64_t)(r.rows - 1) * r.stride + 2 * r.width;
    recomp_game_require(source_end <= rt->rdram_size && output_end <= rt->rdram_size &&
                            (source_end <= r.dst || output_end <= r.src),
                        "RE2 resize buffers overlap or exceed RAM", r.dst);
    return r;
}

static struct re2_rsp_decode decode_plan(Runtime *rt, const RecompTask *task) {
    uint8_t data[128];
    recomp_copy_from_physical(rt, data, task->physical_words[6], sizeof(data));
    struct re2_rsp_decode d;
    recomp_game_require(re2_rsp_decode_read(data, &d), "unsupported RE2 movie conversion parameters", task->words[6]);
    const uint32_t pointers[] = {d.y, d.cb, d.cr, d.dst};
    for (unsigned i = 0; i < 4; i++)
        recomp_game_require(dsp_pointer(rt, task->physical_words[6] + i * 4, pointers[i]),
                            "RE2 movie pointer does not resolve to DSP RAM", task->words[6]);
    uint64_t y_bytes = (uint64_t)d.pairs * 2 * d.width;
    uint64_t c_bytes = (uint64_t)(d.pairs - 1) * (d.width / 2) + d.width;
    uint64_t out_bytes = (uint64_t)(d.pairs - 1) * d.step + d.step / 2 + d.width * 4;
    recomp_game_require(d.y + y_bytes <= rt->rdram_size && d.cb + c_bytes <= rt->rdram_size &&
                            d.cr + c_bytes <= rt->rdram_size && d.dst + out_bytes <= rt->rdram_size,
                        "RE2 movie conversion spans exceed RAM", d.dst);
    const uint64_t input_bytes[] = {y_bytes, c_bytes, c_bytes};
    for (unsigned i = 0; i < 3; i++)
        recomp_game_require((uint64_t)pointers[i] + input_bytes[i] <= d.dst ||
                                (uint64_t)d.dst + out_bytes <= pointers[i],
                            "RE2 movie conversion buffers overlap", d.dst);
    return d;
}

static struct re2_rsp_fill fill_plan(Runtime *rt, const RecompTask *task) {
    uint8_t data[128];
    recomp_copy_from_physical(rt, data, task->physical_words[6], sizeof(data));
    struct re2_rsp_fill f;
    recomp_game_require(re2_rsp_fill_read(data, &f), "unsupported RE2 frame blend parameters", task->words[6]);
    recomp_game_require(dsp_pointer(rt, task->physical_words[6], f.src) &&
                            dsp_pointer(rt, task->physical_words[6] + 4, f.dst),
                        "RE2 blend pointer does not resolve to DSP RAM", task->words[6]);
    uint64_t bytes = (uint64_t)(f.iters - 1) * f.advance + (uint64_t)(f.rows - 1) * (f.len + f.skip) + f.len;
    recomp_game_require(f.src + bytes <= rt->rdram_size && f.dst + bytes <= rt->rdram_size &&
                            (f.src == f.dst || (uint64_t)f.src + bytes <= f.dst || (uint64_t)f.dst + bytes <= f.src),
                        "RE2 blend spans exceed RAM or partially overlap", f.dst);
    return f;
}

bool re2_video_validate(Runtime *rt, void *opaque, const RecompTask *task) {
    (void)opaque;
    bool resize = task->words[4] == 0x80031460;
    bool decode = task->words[4] == 0x80184470;
    bool fill = task->words[4] == 0x80184970;
    if (task->words[0] != 1 || (!resize && !decode && !fill))
        return false;
    recomp_game_require(!task->resumed && task->words[1] == RECOMP_TASK_LOADABLE && task->words[2] == 0x80018a80 &&
                            task->words[3] == 0xd0 && task->words[5] == 0x1000 &&
                            task->words[6] == (resize   ? 0x80134398
                                               : decode ? 0x80134298
                                                        : 0x80134318) &&
                            task->words[7] == 0x80,
                        "RE2 video task descriptor mismatch", task->guest_address);
    for (unsigned i = 8; i < 16; i++)
        recomp_game_require(task->words[i] == 0, "RE2 video unexpected task buffer", task->guest_address);
    uint32_t data = recomp_physical_address(rt, task->physical_words[6], 0x80);
    const uint32_t constants[][6] = {
        {0xffff7fff, 0x00030004, 0x000100f8, 0x40000008, 0x00800007, 0x800000ff},
        {0xb3755b69, 0x2c0de2d1, 0x950b1000, 0x02000080, 0x40007c00, 0x00017f80},
    };
    for (unsigned i = 0; !fill && i < 6; i++)
        recomp_game_require(recomp_ram_load32(rt->rdram, data + 0x40 + i * 4) == constants[decode][i],
                            "RE2 video vector constants mismatch", task->words[6]);
    const uint32_t blend_constants[] = {0xf80007c0, 0x003e0001, 0x80000800, 0x00400002};
    for (unsigned i = 0; fill && i < 4; i++)
        recomp_game_require(recomp_ram_load32(rt->rdram, data + 0x20 + i * 4) == blend_constants[i],
                            "RE2 blend vector constants mismatch", task->words[6]);
    /* Decode ends after its DMA helpers. The SDK's fixed 0x1000-byte size also
     * covers the fill program at 0x80184970 and CPU-owned state at 0x80184b20. */
    unsigned code_size = resize ? 0x1000 : decode ? 0x500 : 0x150;
    const char *code_hash = resize   ? "1ab144cb08ce5131b3d220bd9f87f451a19eebd0e4c2935fb817e3da270154ae"
                            : decode ? "ad1de98206b16f50105f868e9e6574d6281ecc5f8871573e63cd6d0f7f9ad7fb"
                                     : "c7d45011671405a390c3c6ec9ac9d2633d4d8a3e095110a36e46610e3d19dec7";
    recomp_game_require(hash_matches(rt, task->physical_words[2], 0xd0,
                                     "5759e9bb21f2e504bfbb3e5b75173cb81aa50c60b19e77bcee1d0f6fc34e8fa4") &&
                            hash_matches(rt, task->physical_words[4], code_size, code_hash),
                        "RE2 video microcode fingerprint mismatch", task->words[4]);
    if (resize)
        (void)resize_plan(rt, task);
    else if (decode)
        (void)decode_plan(rt, task);
    else
        (void)fill_plan(rt, task);
    return true;
}

bool re2_video_submit(Runtime *rt, const RecompTask *task) {
    if (!re2_video_validate(rt, NULL, task))
        return false;
    uint32_t *sp_status = recomp_task_rsp_status(rt, task->token);
    if (task->words[4] == 0x80184970) {
        struct re2_rsp_fill f = fill_plan(rt, task);
        uint8_t source[2048], destination[2048];
        for (uint32_t iteration = 0; iteration < f.iters; iteration++) {
            for (uint32_t row = 0; row < f.rows; row++) {
                uint32_t offset = iteration * f.advance + row * (f.len + f.skip);
                recomp_copy_from_physical(rt, source, f.src + offset, f.len);
                recomp_copy_from_physical(rt, destination, f.dst + offset, f.len);
                re2_rsp_fill_row(source, destination, f.len);
                recomp_copy_to_physical(rt, f.dst + offset, destination, f.len);
            }
        }
        /* Fill ends with status command 0x5200: clear yield and set yielded
         * as well as task done. Decode and resize write only task done. */
        *sp_status = (*sp_status & ~UINT32_C(0x80)) | UINT32_C(0x100);
        goto complete;
    }
    if (task->words[4] == 0x80184470) {
        struct re2_rsp_decode d = decode_plan(rt, task);
        uint8_t y[480], cb[240], cr[240], out0[960], out1[960];
        for (uint32_t pair = 0; pair < d.pairs; pair++) {
            recomp_copy_from_physical(rt, y, d.y + pair * d.width * 2, d.width * 2);
            recomp_copy_from_physical(rt, cb, d.cb + pair * (d.width / 2), d.width);
            recomp_copy_from_physical(rt, cr, d.cr + pair * (d.width / 2), d.width);
            re2_rsp_decode_pair(&d, y, cb, cr, out0, out1);
            recomp_copy_to_physical(rt, d.dst + pair * d.step, out0, d.width * 4);
            recomp_copy_to_physical(rt, d.dst + pair * d.step + d.step / 2, out1, d.width * 4);
        }
        goto complete;
    }
    struct re2_rsp_resize r = resize_plan(rt, task);
    uint8_t dmem[4096] = {0};
    struct re2_rsp_dither state;
    re2_rsp_resize_begin(&state, task->words[8], task->words[9]);
    for (uint32_t row = 0; row < r.rows; row++) {
        uint32_t source = r.src + ((r.y0 + row * r.y_ratio) >> 16) * RE2_RSP_SRC_ROW;
        recomp_copy_from_physical(rt, dmem, source, 2 * RE2_RSP_SRC_ROW);
        re2_rsp_resize_row(dmem, &r, &state, row);
        recomp_copy_to_physical(rt, r.dst + row * r.stride, dmem + RE2_RSP_OUT_BASE, r.width * 2);
    }
complete:
    *sp_status |= UINT32_C(0x203); /* All three programs set task done and execute BREAK. */
    recomp_game_require(recomp_task_complete(rt, task->token, RECOMP_SP_DONE) &&
                            recomp_task_finish_without_dp(rt, task->token),
                        "RE2 video completion rejected", task->guest_address);
    return true;
}
