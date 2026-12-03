#ifndef QUAKE2_INPUT_H
#define QUAKE2_INPUT_H
#include "runtime.h"
#include "renderer.h"

/* Refresh live input on the owner thread immediately before consuming a
 * guest command. Replay mode disables mouse injection and this callback. */
void quake2_input_init(void (*poll)(Runtime *, void *));
bool quake2_input_poll(Runtime *, RecompRenderer *, RecompPad *);
bool quake2_world_playable(Runtime *rt);
#endif
