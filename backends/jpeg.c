#include "recomp_jpeg.h"
#include <string.h>

static bool physical_range(Runtime *rt, uint32_t address, uint64_t bytes) {
    return !(address & 7) && address < rt->rdram_size && bytes <= rt->rdram_size - address;
}

bool recomp_jpeg_submit(Runtime *rt, const RecompTask *task) {
    const RecompJpegProfile *profile = &game_jpeg_profile;
    if (rt->rdram_size > 0x1000000 || task->words[0] != 4 || task->words[1] || task->resumed || task->words[12] % 8 ||
        task->words[13] != 0x20 || memcmp(task->words + 2, profile->descriptor, sizeof(profile->descriptor)))
        return false;
    const uint32_t *words = task->physical_words;
    if (!physical_range(rt, words[6], profile->data_size) || !physical_range(rt, words[12], words[13]))
        return false;
    for (size_t i = 0; i < profile->data_size; i++)
        if (recomp_ram_load8(rt->rdram, words[6] + (uint32_t)i) != profile->data[i])
            return false;
    uint32_t header = words[12];
    uint32_t buffer = recomp_ram_load32(rt->rdram, header);
    uint32_t count = recomp_ram_load32(rt->rdram, header + 4);
    uint32_t mode = recomp_ram_load32(rt->rdram, header + 8);
    if ((mode != 0 && mode != 2) || !count || !physical_range(rt, buffer, (uint64_t)count * (mode + 4) * 128))
        return false;
    for (unsigned i = 0; i < 3; i++)
        if (!physical_range(rt, recomp_ram_load32(rt->rdram, header + 12 + i * 4), 128))
            return false;

    return recomp_rsp_run_sp_only(rt, task, profile->program);
}
