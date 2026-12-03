#include "rsp.h"
#include "runtime.h"
#include <stdlib.h>
#include <string.h>

void recomp_rsp_vector_tables_init(void);

void recomp_rsp_fault(RecompRspState *s, const char *message, uint32_t address, uint32_t word) {
    if (!s->error) {
        s->error = message;
        s->error_address = address;
        s->error_word = word;
    }
    s->halted = true;
}

static bool ram_span(RecompRspState *s, uint32_t address, size_t bytes) {
    if (address > s->ram_size || bytes > s->ram_size - address) {
        recomp_rsp_fault(s, "RSP DMA outside RDRAM", address, (uint32_t)bytes);
        return false;
    }
    return true;
}

static uint32_t ram_word(const RecompRspState *s, uint32_t address) {
    if (!(address & 3))
        return recomp_ram_load32(s->ram, address);
    uint32_t value = 0;
    for (unsigned i = 0; i < 4; i++)
        value = (value << 8) | recomp_ram_load8(s->ram, address + i);
    return value;
}

static uint32_t imem_word(const RecompRspState *s, uint32_t address) {
    const uint8_t *word = s->imem + address;
    return (uint32_t)word[0] << 24 | (uint32_t)word[1] << 16 | (uint32_t)word[2] << 8 | word[3];
}

/* An exact word from the current compiled program can be restored at a new PC. */
static uint16_t compiled_word_entry(const RecompRspProgram *program, uint32_t word) {
    if (!word)
        return RECOMP_RSP_ZERO_NOP;
    if (program)
        for (size_t i = 0; i < program->image_count; i++) {
            const RecompRspCode *image = &program->images[i];
            for (size_t j = 0; j < image->count; j++)
                if (image->words[j] == word && image->entries[j] < program->entry_count)
                    return image->entries[j];
        }
    return UINT16_MAX;
}

uint32_t recomp_rsp_load(RecompRspState *s, uint32_t address, unsigned bytes) {
    uint32_t value = 0;
    for (unsigned i = 0; i < bytes; i++)
        value = (value << 8) | s->dmem[(address + i) & 4095];
    return value;
}

void recomp_rsp_store(RecompRspState *s, uint32_t address, uint32_t value, unsigned bytes) {
    for (unsigned i = 0; i < bytes; i++)
        s->dmem[(address + i) & 4095] = (uint8_t)(value >> ((bytes - 1 - i) * 8));
}

/* A partial/overlapping DMA can truncate an earlier block. Rebuild the small
 * IMEM map after binding so a compiled fall-through never crosses changed or
 * untranslated words. Blocks stop at the IMEM wrap boundary. */
static void bind_blocks(RecompRspState *s) {
    for (unsigned i = 1024; i-- > 0;) {
        uint16_t entry = s->native[i];
        unsigned length = 0;
        if (entry < s->program->entry_count) {
            length = 1;
            unsigned remaining = s->program->block_lengths[entry];
            if (remaining > 1 && i + 1 < 1024 && s->native[i + 1] == entry + 1) {
                length += s->blocks[i + 1];
                if (length > remaining)
                    length = remaining;
            }
        }
        s->blocks[i] = (uint8_t)length;
    }
}

static bool bind_imem(RecompRspState *s, uint32_t dram, uint32_t target, unsigned bytes) {
    if (!s->program) {
        recomp_rsp_fault(s, "RSP IMEM DMA has no compiled program", dram, bytes);
        return false;
    }
    for (size_t image = 0; image < s->program->image_count; image++) {
        const RecompRspCode *code = &s->program->images[image];
        unsigned words = bytes / 4;
        if (code->dma_size == bytes && bytes > code->count * 4)
            words = (unsigned)code->count;
        if (!words || words > code->count)
            continue;
        for (size_t offset = 0; offset <= code->count - words; offset++) {
            if (ram_word(s, dram) != code->words[offset])
                continue;
            unsigned i = 1;
            while (i < words && ram_word(s, dram + i * 4) == code->words[offset + i])
                i++;
            if (i != words)
                continue;
            for (i = 0; i < words; i++)
                s->native[((target + i * 4) & 4095) / 4] = code->entries[offset + i];
            for (i = words; i < bytes / 4; i++)
                s->native[((target + i * 4) & 4095) / 4] = UINT16_MAX;
            for (i = 0; i < bytes; i++)
                s->imem[(target + i) & 4095] = recomp_ram_load8(s->ram, dram + i);
            return true;
        }
    }
    recomp_rsp_fault(s, "RSP IMEM DMA has no verified native translation", dram, bytes);
    return false;
}

/* SP_DRAM_ADDR is 24 bits. Missing RDRAM supplies zeroes on a read, including
 * transfers that straddle installed RAM or wrap from 0xffffff to address 0. */
static bool dma_read_row(RecompRspState *s, uint32_t dram, uint32_t mem, unsigned bytes, bool raw) {
    bool imem = (mem & 4096) != 0;
    while (bytes) {
        bool populated = dram < s->ram_size;
        unsigned count = 0x1000000 - dram;
        if (populated && s->ram_size - dram < count)
            count = (unsigned)(s->ram_size - dram);
        if (count > bytes)
            count = bytes;

        if (imem && !raw && populated) {
            if (!bind_imem(s, dram, mem, count))
                return false;
        } else if (imem && !raw) {
            for (unsigned i = 0; i < count; i += 4)
                s->native[((mem + i) & 4095) / 4] = RECOMP_RSP_ZERO_NOP;
            for (unsigned i = 0; i < count; i++)
                s->imem[(mem + i) & 4095] = 0;
        } else {
            uint8_t *bank = imem ? s->imem : s->dmem;
            for (unsigned i = 0; i < count; i++)
                bank[(mem + i) & 4095] = populated ? recomp_ram_load8(s->ram, dram + i) : 0;
        }
        bytes -= count;
        mem += count;
        dram = (dram + count) & 0xffffff;
    }
    return true;
}

static bool journal(RecompRspState *s, uint32_t address, unsigned bytes) {
    if (s->write_count) {
        RecompRspWrite *last = &s->writes[s->write_count - 1];
        if (address <= last->address + last->bytes && address + bytes >= last->address) {
            uint32_t end =
                address + bytes > last->address + last->bytes ? address + bytes : last->address + last->bytes;
            if (address < last->address)
                last->address = address;
            last->bytes = end - last->address;
            return true;
        }
    }
    if (s->write_count == s->write_capacity) {
        size_t capacity = s->write_capacity ? s->write_capacity * 2 : 64;
        RecompRspWrite *writes = capacity <= 65536 ? realloc(s->writes, capacity * sizeof(*writes)) : NULL;
        if (!writes) {
            recomp_rsp_fault(s, "RSP write journal exhausted", address, bytes);
            return false;
        }
        s->writes = writes;
        s->write_capacity = capacity;
    }
    s->writes[s->write_count++] = (RecompRspWrite){address, bytes};
    return true;
}

static void dma(RecompRspState *s, uint32_t value, bool write, bool raw) {
    unsigned bytes = (value & 0xff8) + 8, rows = ((value >> 12) & 255) + 1, skip = (value >> 20) & 0xff8;
    uint32_t mem = s->cp0[0] & 0x1ff8, dram = s->cp0[1] & 0xfffff8;
    bool imem = (mem & 4096) != 0;
    for (unsigned row = 0; row < rows && !s->error; row++) {
        if (write) {
            if (!ram_span(s, dram, bytes) || !journal(s, dram, bytes))
                return;
            const uint8_t *source = imem ? s->imem : s->dmem;
            for (unsigned i = 0; i < bytes; i++)
                recomp_ram_store8(s->ram, dram + i, source[(mem + i) & 4095]);
        } else {
            if (!dma_read_row(s, dram, mem, bytes, raw))
                return;
            if (imem && raw && s->program) {
                /* A CPU upload can store arbitrary bytes. Execution still
                 * requires a verified native entry. */
                for (unsigned i = 0; i < bytes; i += 4) {
                    unsigned offset = (mem + i) & 4095;
                    s->native[offset / 4] = compiled_word_entry(s->program, imem_word(s, offset));
                }
            }
        }
        mem = (mem & 4096) | ((mem + bytes) & 4095);
        dram = (dram + bytes + (row + 1 < rows ? skip : 0)) & 0xffffff;
    }
    if (imem && !write && s->program)
        bind_blocks(s);
    s->cp0[0] = mem;
    s->cp0[1] = dram;
    s->cp0[write ? 3 : 2] = 0xff8;
}

void recomp_rsp_raw_dma(RecompRspState *s, uint32_t sp, uint32_t physical, uint32_t encoded_length, bool write) {
    s->cp0[0] = sp & 0x1fff;
    s->cp0[1] = physical & 0xffffff;
    dma(s, encoded_length, write, true);
}

static void rdp_append(RecompRspState *s, uint32_t end) {
    bool xbus = (s->cp0[11] & 1) != 0;
    uint32_t start = s->cp0[10], bytes;
    if ((start | end) & 7) {
        recomp_rsp_fault(s, "RSP submitted an unaligned RDP buffer", start, end);
        return;
    }
    if (xbus)
        bytes = (end - start) & 4095;
    else {
        if (end < start || !ram_span(s, start, end - start)) {
            recomp_rsp_fault(s, "RSP submitted an invalid RDP buffer", start, end);
            return;
        }
        bytes = end - start;
    }
    size_t count = bytes / 4, required = s->rdp_count + count;
    if (required > s->rdp_capacity) {
        size_t capacity = s->rdp_capacity ? s->rdp_capacity : 4096;
        while (capacity < required && capacity <= 4 * 1024 * 1024)
            capacity *= 2;
        uint32_t *words = capacity <= 4 * 1024 * 1024 ? realloc(s->rdp, capacity * sizeof(*words)) : NULL;
        if (!words) {
            recomp_rsp_fault(s, "RSP RDP output limit exceeded", start, bytes);
            return;
        }
        s->rdp = words;
        s->rdp_capacity = capacity;
    }
    for (size_t i = 0; i < count; i++)
        s->rdp[s->rdp_count++] =
            xbus ? recomp_rsp_load(s, start + (uint32_t)i * 4, 4) : ram_word(s, start + (uint32_t)i * 4);
    s->cp0[10] = end;
}

uint32_t recomp_rsp_cp0_read(RecompRspState *s, unsigned reg) {
    reg &= 15;
    if (reg == 5 || reg == 6 || reg >= 12)
        return 0;
    if (reg == 7) {
        uint32_t previous = s->cp0[7];
        s->cp0[7] = 1;
        return previous;
    }
    return s->cp0[reg];
}

void recomp_rsp_cp0_write(RecompRspState *s, unsigned reg, uint32_t value) {
    reg &= 15;
    switch (reg) {
        case 0:
            s->cp0[0] = value & 8191;
            break;
        case 1:
            s->cp0[1] = value & 0xffffff;
            break;
        case 2:
        case 3:
            dma(s, value, reg == 3, false);
            break;
        case 4:
            if (value & 1)
                s->cp0[4] &= ~1u;
            if (value & 2) {
                s->cp0[4] |= 1;
                s->halted = true;
            }
            if (value & 4)
                s->cp0[4] &= ~2u;
            if ((value & 0x18) == 0x08)
                s->interrupt_pending = false;
            else if ((value & 0x18) == 0x10)
                s->interrupt_pending = true;
            for (unsigned i = 0; i < 10; i++) {
                unsigned status_bit = i + 5;
                unsigned command_bit = i * 2 + 5;
                if (value & (1u << command_bit))
                    s->cp0[4] &= ~(1u << status_bit);
                if (value & (1u << (command_bit + 1)))
                    s->cp0[4] |= 1u << status_bit;
            }
            break;
        case 7:
            s->cp0[7] = 0;
            break;
        case 8:
            s->cp0[8] = s->cp0[10] = value & 0xfffff8;
            break;
        case 9:
            s->cp0[9] = value & 0xfffff8;
            rdp_append(s, s->cp0[9]);
            break;
        case 11:
            for (unsigned i = 0; i < 3; i++) {
                if (value & (1u << (i * 2)))
                    s->cp0[11] &= ~(1u << i);
                if (value & (1u << (i * 2 + 1)))
                    s->cp0[11] |= 1u << i;
            }
            break;
        default:
            break; /* Read-only status/counters; writes have no task work. */
    }
}

void recomp_rsp_raw_write(RecompRspState *s, uint32_t address, uint32_t value) {
    if (address >= 0x04000000 && address < 0x04001000) {
        recomp_rsp_store(s, address & 0xfff, value, 4);
    } else if (address >= 0x04001000 && address < 0x04002000) {
        uint32_t offset = address & 0xfff;
        for (unsigned i = 0; i < 4; i++)
            s->imem[offset + i] = (uint8_t)(value >> (24 - i * 8));
        s->native[offset / 4] = compiled_word_entry(s->program, value);
        if (s->program)
            bind_blocks(s);
    } else if (address == 0x04080000) {
        s->pc = value & 0xffc;
        s->next_pc = (s->pc + 4) & 0xfff;
    } else if (address >= 0x04040000 && address <= 0x0404001c) {
        unsigned reg = (address & 0x1f) / 4;
        if (reg == 2 || reg == 3)
            dma(s, value, reg == 3, true);
        else
            recomp_rsp_cp0_write(s, reg, value);
        if (reg == 4)
            s->halted = (s->cp0[4] & 1) != 0;
    } else {
        recomp_rsp_fault(s, "unsupported raw SP word write", address, value);
    }
}

void recomp_rsp_init(RecompRspState *s, uint8_t *ram, size_t ram_size, const RecompRspProgram *program) {
    if (!ram || (ram_size & 3))
        recomp_fail("invalid word-swapped RSP RAM backing", (uint32_t)ram_size);
    *s = (RecompRspState){
        .ram = ram, .ram_size = ram_size, .program = program, .instruction_limit = RECOMP_RSP_INSTRUCTION_LIMIT};
    recomp_rsp_vector_tables_init();
}

bool recomp_rsp_start(RecompRspState *s, const uint32_t task[16]) {
    uint32_t status = 0;
    return recomp_rsp_start_with_status(s, task, &status);
}

static bool run_task(RecompRspState *s, const uint32_t task[16], uint32_t *status) {
    s->halted = false;
    s->interrupt_pending = false;
    s->error = NULL;
    s->instructions = s->rdp_count = s->write_count = 0;
    s->pc = 0;
    s->next_pc = 4;
    memset(s->gpr, 0, sizeof(s->gpr));
    memset(s->cp0, 0, sizeof(s->cp0));
    s->cp0[4] = *status;
    memset(s->native, 255, sizeof(s->native));
    memset(s->blocks, 0, sizeof(s->blocks));
    s->cp0[11] = 0x80; /* Synchronous command sink is ready and never busy. */
    for (unsigned i = 0; i < 16; i++)
        recomp_rsp_store(s, 0xfc0 + i * 4, task[i], 4);
    uint32_t boot = task[2] & 0x1fffffff;
    if (!s->program || !s->program->image_count || !s->program->run || !s->program->block_lengths ||
        !s->program->entry_count || s->program->entry_count >= UINT16_MAX ||
        (task[3] != s->program->images[0].count * 4 && task[3] != s->program->images[0].dma_size) || !task[3] ||
        !ram_span(s, boot, task[3]) || !bind_imem(s, boot, 0, task[3])) {
        recomp_rsp_fault(s, "RSP bootstrap does not match the compiled program", boot, task[3]);
        return false;
    }
    bind_blocks(s);
    s->program->run(s);
    if (!s->error)
        *status = s->cp0[4];
    return !s->error && s->halted;
}

bool recomp_rsp_start_with_status(RecompRspState *s, const uint32_t task[16], uint32_t *status) {
    memset(s->dmem, 0, sizeof(s->dmem));
    return run_task(s, task, status);
}

bool recomp_rsp_run_task(Runtime *rt, RecompRspState *s, const RecompTask *task) {
    if (!run_task(s, task->physical_words, recomp_task_begin_rsp(rt, task->token, s)))
        return false;
    recomp_task_capture_rsp(rt, task->token, s);
    return true;
}

static bool rsp_text_matches(const Runtime *rt, uint32_t address, const RecompRspCode *text) {
    if ((address & 7) || address > rt->rdram_size || text->count > (rt->rdram_size - address) / 4)
        return false;
    for (size_t i = 0; i < text->count; i++)
        if (recomp_ram_load32(rt->rdram, address + (uint32_t)i * 4) != text->words[i])
            return false;
    return true;
}

bool recomp_rsp_task_boot_matches(const Runtime *rt, const RecompRspProgram *program, const RecompTask *task) {
    if (!program || !program->image_count)
        return false;
    const RecompRspCode *boot = &program->images[0];
    uint32_t address = task->physical_words[2], bytes = task->physical_words[3];
    if (!bytes || (bytes != boot->count * 4 && bytes != boot->dma_size) || address > rt->rdram_size ||
        bytes > rt->rdram_size - address)
        return false;
    /* Some bootstraps rewrite their entry with a second verified image.
     * Require a complete boot-sized image before bypassing its execution. */
    for (size_t i = 0; i < program->image_count; i++) {
        const RecompRspCode *candidate = &program->images[i];
        if (candidate->count == boot->count && (bytes == candidate->count * 4 || bytes == candidate->dma_size) &&
            rsp_text_matches(rt, address, candidate))
            return true;
    }
    return false;
}

bool recomp_rsp_fixed_task_matches(Runtime *rt, void *opaque, const RecompTask *task) {
    const RecompRspFixedTask *profile = opaque;
    if (memcmp(task->words, profile->descriptor, sizeof(profile->descriptor)))
        return false;
    const RecompRspProgram *program = profile->program;
    size_t text = program->image_count - 1;
    if (!rsp_text_matches(rt, task->physical_words[4], &program->images[text]))
        return false;
    uint32_t data = task->physical_words[6], bytes = task->words[7];
    if (data > rt->rdram_size || bytes > rt->rdram_size - data)
        return false;
    for (uint32_t i = 0; i < bytes; i++)
        if (recomp_ram_load8(rt->rdram, data + i) != profile->data[i])
            return false;
    for (size_t i = 0; i < text; i++)
        if (rsp_text_matches(rt, task->physical_words[2], &program->images[i]))
            return true;
    return false;
}

bool recomp_rsp_run_sp_only(Runtime *rt, const RecompTask *task, const RecompRspProgram *program) {
    RecompRspState rsp;
    recomp_rsp_init(&rsp, rt->rdram, rt->rdram_size, program);
    if (!recomp_rsp_run_task(rt, &rsp, task))
        recomp_fail(rsp.error ? rsp.error : "RSP task did not halt", rsp.error ? rsp.error_address : rsp.pc);
    RECOMP_STAT_ADD(rt, rsp_instructions, rsp.instructions);
    bool completed = (rsp.cp0[4] & RECOMP_RSP_STATUS_TASKDONE) && !rsp.rdp_count;
    recomp_rsp_destroy(&rsp);
    return completed;
}

void recomp_rsp_destroy(RecompRspState *s) {
    free(s->writes);
    free(s->rdp);
    *s = (RecompRspState){0};
}
