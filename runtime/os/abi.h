#ifndef RECOMP_OS_ABI_H
#define RECOMP_OS_ABI_H

#include "runtime.h"
#include "runtime_debug.h"

static inline uint32_t arg(MipsContext *ctx, unsigned index) {
    return (uint32_t)ctx->gpr[4 + index];
}

static inline void result(MipsContext *ctx, int32_t value) {
    mips_set(ctx, 2, mips_s32((uint32_t)value));
}

#endif
