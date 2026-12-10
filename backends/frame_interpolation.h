#ifndef RECOMP_FRAME_INTERPOLATION_H
#define RECOMP_FRAME_INTERPOLATION_H
#include "rdp_plugin.h"

typedef struct Fast3DHistory Fast3DHistory;

enum { RECOMP_MAX_FRAME_TASKS = 8 };

RecompRdpMidpoint recomp_prepare_midpoint(Fast3DHistory **history, Runtime *rt, unsigned previous_passes,
                                          const RecompGraphicsMicrocode *code, const uint32_t task[16],
                                          RecompRdpReplayTask replay, void *context, unsigned pass, bool *compatible);
void recomp_destroy_midpoint_history(Fast3DHistory *history);
bool recomp_midpoint_draw_state(const uint32_t *a, size_t na, const uint32_t *b, size_t nb);
bool recomp_midpoint_same_state(const uint32_t *a, size_t na, const uint32_t *b, size_t nb);
uint32_t recomp_frame_color_target(const uint32_t *words, size_t count);

/* Consecutive native 60 Hz frames get one tick each. A repeated previous
 * scanout leaves one tick available for a midpoint on the next frame change. */
typedef struct RecompFrameCadence {
    uint64_t displayed;
    unsigned ticks;
} RecompFrameCadence;

static inline bool recomp_frame_midpoint_tick(RecompFrameCadence *c, uint64_t serial) {
    bool show = serial && c->ticks >= 2 && serial == c->displayed + 1;
    if (!serial || serial != c->displayed)
        c->ticks = serial ? 1 : 0;
    else if (c->ticks < 2)
        c->ticks++;
    c->displayed = serial;
    return show;
}
#endif
