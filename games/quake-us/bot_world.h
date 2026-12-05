#pragma once
#include "recomp.h"
#include <math.h>

/* Each translated program owns its own cartridge call context. */

typedef union {
    uint32_t u;
    float f;
} Word;

/* QuakeC vectors occupy three consecutive words. Slot ranges can overlap. */
static inline void qc_copy_vector(Word *dest, const Word *src) {
    Word x = src[0], y = src[1], z = src[2];
    dest[0] = x;
    dest[1] = y;
    dest[2] = z;
}

typedef struct {
    float x, y, z;
} Vec;

static const float radians = 0.0174532925199433f;
static Runtime *runtime;
static MipsContext *context;
static unsigned base, count;

static Vec vec(Word *v) {
    return (Vec){v[0].f, v[1].f, v[2].f};
}

static void put(Word *v, Vec a) {
    v[0].f = a.x;
    v[1].f = a.y;
    v[2].f = a.z;
}

static Vec add(Vec a, Vec b) {
    return (Vec){a.x + b.x, a.y + b.y, a.z + b.z};
}

static Vec sub(Vec a, Vec b) {
    return (Vec){a.x - b.x, a.y - b.y, a.z - b.z};
}

static float length(Vec a) {
    return sqrtf(a.x * a.x + a.y * a.y + a.z * a.z);
}

static float yaw(Vec v) {
    return atan2f(v.y, v.x) / radians;
}

static float heading(float v) {
    v = fmodf(v, 360);
    return v < 0 ? v + 360 : v;
}

static float real(uint32_t addr) {
    return ((Word){.u = recomp_load32(runtime, addr)}).f;
}

static void store_real(uint32_t addr, float f) {
    recomp_store32(runtime, addr, ((Word){.f = f}).u);
}

static Vec read_vector(uint32_t addr) {
    return (Vec){real(addr), real(addr + 4), real(addr + 8)};
}

static void store_vector(uint32_t addr, Vec v) {
    store_real(addr, v.x);
    store_real(addr + 4, v.y);
    store_real(addr + 8, v.z);
}

static uint32_t guest(unsigned id) {
    return id < count ? base + id * 0x2d0 : 0;
}

static unsigned entity_id(unsigned p) {
    return p >= base && p < base + count * 0x2d0 && (p - base) % 0x2d0 == 0 ? (p - base) / 0x2d0 : 0;
}

static uint32_t scratch(void) {
    return (uint32_t)mips_reg_sp(context) - 0xc0;
}

static uint32_t engine(uint32_t fn, uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
    MipsContext call = *context;
    mips_reg_sp(&call) = mips_s32(scratch());
    mips_reg_a0(&call) = mips_s32(a);
    mips_reg_a1(&call) = mips_s32(b);
    mips_reg_a2(&call) = mips_s32(c);
    mips_reg_a3(&call) = mips_s32(d);
    recomp_lookup(runtime, fn)(runtime, &call);
    return (uint32_t)mips_reg_v0(&call);
}

typedef struct {
    float fraction;
    Vec end, normal;
    unsigned hit;
    bool all, start, water, open;
    float dist;
} Trace;

static Trace trace(Vec from, Vec to, Vec mins, Vec maxs, unsigned ignore, unsigned mode) {
    /* SV_Move o32 structure return and four vector pointers, verified in 80040270. */
    unsigned sp = scratch(), out = sp + 0x20;
    store_vector(sp + 0x60, from);
    store_vector(sp + 0x70, mins);
    store_vector(sp + 0x80, maxs);
    store_vector(sp + 0x90, to);
    recomp_store32(runtime, sp + 16, sp + 0x90);
    recomp_store32(runtime, sp + 20, mode);
    recomp_store32(runtime, sp + 24, guest(ignore));
    engine(0x80048da0, out, sp + 0x60, sp + 0x70, sp + 0x80);
    unsigned hit = recomp_load32(runtime, out + 48);
    return (Trace){real(out + 16),
                   read_vector(out + 20),
                   read_vector(out + 32),
                   entity_id(hit),
                   recomp_load32(runtime, out) != 0,
                   recomp_load32(runtime, out + 4) != 0,
                   recomp_load32(runtime, out + 12) != 0,
                   recomp_load32(runtime, out + 8) != 0,
                   real(out + 44)};
}
