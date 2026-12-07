#include "rdp.h"
#include "rdp_commands.h"

/* RGBA32 splits RG and BA across TMEM's two banks. On odd lines the
 * two 32-bit halves of each 64-bit word exchange places. */
static unsigned tmem_byte(unsigned base, unsigned x, unsigned size, unsigned byte, unsigned row) {
    unsigned offset;
    if (size == 3)
        offset = ((base + x * 2 + (byte & 1)) & 2047) | ((byte & 2) << 10);
    else
        offset = (base + ((x << size) >> 1) + byte) & 4095;
    return offset ^ ((row & 1) * 4);
}

static unsigned source_byte(const SoftwareRdp *s, uint64_t offset) {
    uint64_t address = s->image.address + offset;
    return address < s->ram_size ? recomp_ram_load8(s->ram, (uint32_t)address) : 0;
}

static void store_tmem(SoftwareRdp *s, unsigned dst, unsigned value) {
    s->tmem[dst & 4095] = (uint8_t)value;
}

void software_rdp_load(SoftwareRdp *s, Tile *t, uint32_t w0, uint32_t w1) {
    unsigned op = rdp_opcode(w0);
    TextureTransfer dma = rdp_texture_transfer(s->image.width, s->image.size, t->siz, w0, w1);
    if (!dma.rows || !s->image.width)
        return;
    if (op == RDP_CMD_LOAD_BLOCK) {
        unsigned dxt = w1 & 4095;
        for (unsigned i = 0; i < dma.row_bits / 8; i++) {
            unsigned row = (i / 8 * dxt) >> 11;
            unsigned base = (t->tmem + row * t->line) * 8;
            unsigned dst = t->siz == 3 ? tmem_byte(base, i / 4, 3, i & 3, row) : tmem_byte(base, i, 1, 0, row);
            store_tmem(s, dst, source_byte(s, dma.first_bit / 8 + i));
        }
        return;
    }
    unsigned bits = op == RDP_CMD_LOAD_TLUT ? 16 : 4u << s->image.size;
    for (unsigned y = 0; y < dma.rows; y++) {
        uint64_t first = dma.first_bit + y * dma.stride_bits;
        unsigned base = (t->tmem + y * t->line) * 8;
        for (unsigned x = 0; x < dma.width; x++) {
            uint64_t bit = first + x * bits;
            if (op == RDP_CMD_LOAD_TLUT) {
                unsigned dst = t->tmem * 8 + y * t->line * 32 + x * 8;
                for (unsigned b = 0; b < 8; b++)
                    store_tmem(s, dst + b, source_byte(s, bit / 8 + (b & 1)));
            } else if (bits == 4) {
                unsigned nibble = (source_byte(s, bit / 8) >> ((bit & 4) ? 0 : 4)) & 15;
                unsigned dst = tmem_byte(base, x, 0, 0, y), shift = (x & 1) ? 0 : 4;
                store_tmem(s, dst, (s->tmem[dst] & ~(15u << shift)) | (nibble << shift));
            } else {
                for (unsigned b = 0; b < bits / 8; b++)
                    store_tmem(s, tmem_byte(base, x, s->image.size, b, y), source_byte(s, bit / 8 + b));
            }
        }
    }
}

static Color decode_texel(const SoftwareRdp *s, const Tile *t, unsigned x, unsigned y) {
    unsigned base = (t->tmem + y * t->line) * 8;
    unsigned offset = tmem_byte(base, x, t->siz, 0, y);
    unsigned byte = s->tmem[offset], tlut = (s->high >> 14) & 3;
    unsigned nibble = (byte >> ((x & 1) ? 0 : 4)) & 15;
    if (tlut >= 2 && t->siz <= 1) {
        byte = s->tmem[offset & 2047];
        unsigned index = t->siz ? byte : t->palette * 16 + ((byte >> ((x & 1) ? 0 : 4)) & 15);
        unsigned p = 2048 + index * 8;
        return rgba16((s->tmem[p] << 8) | s->tmem[p + 1], tlut == 3);
    }
    if (t->siz == 3)
        return (Color){{byte, s->tmem[offset + 1], s->tmem[offset + 2048], s->tmem[offset + 2049]}};
    if (t->siz == 2)
        return rgba16((byte << 8) | s->tmem[offset + 1], t->fmt == 3);
    unsigned intensity = t->siz == 0 ? nibble * 17 : byte, alpha = intensity;
    if (t->fmt == 3) {
        intensity = t->siz == 0 ? (nibble >> 1) * 255 / 7 : (byte >> 4) * 17;
        alpha = t->siz == 0 ? (nibble & 1) * 255 : (byte & 15) * 17;
    }
    return (Color){{intensity, intensity, intensity, alpha}};
}

/* Shift to tile-local texels, then apply clamp before the mask and mirror. */
static unsigned tile_coord(float coord, unsigned shift, unsigned low, unsigned high, unsigned mode, unsigned mask) {
    static const float scale[16] = {0x1p0f,  0x1p-1f, 0x1p-2f,  0x1p-3f, 0x1p-4f, 0x1p-5f, 0x1p-6f, 0x1p-7f,
                                    0x1p-8f, 0x1p-9f, 0x1p-10f, 0x1p5f,  0x1p4f,  0x1p3f,  0x1p2f,  0x1p1f};
    coord *= scale[shift];
    float local = coord - low * 0.25f;
    /* Clamp before conversion and round toward negative infinity. This also
     * maps NaN to the lower limit, as the previous fmaxf clamp did. */
    local = local > -16777216.f ? local : -16777216.f;
    local = local < 16777215.f ? local : 16777215.f;
    int pos = (int)local;
    pos -= pos > local;
    if (!mask || (mode & 2)) {
        int last = high < low ? 0 : (int)((high - low) / 4);
        pos = pos < 0 ? 0 : pos > last ? last : pos;
    }
    unsigned value = (unsigned)pos;
    if (mask) {
        unsigned period = 1u << mask;
        if ((mode & 1) && (value & period))
            value = ~value;
        value &= period - 1;
    }
    return value;
}

Color software_rdp_sample(const SoftwareRdp *s, const Tile *t, float u, float v) {
    unsigned x = tile_coord(u, t->ss, t->sl, t->sh, t->cs, t->ms);
    unsigned y = tile_coord(v, t->st, t->tl, t->th, t->ct, t->mt);
    return decode_texel(s, t, x, y);
}
