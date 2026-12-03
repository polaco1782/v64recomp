#pragma once
#include "game.h"

// Called only for an active CPU player, after the ROM has built its command.
void duke_bot_navigate(Runtime *rt, unsigned bot, uint32_t command, bool combat);
void duke_bot_navigation_reset(unsigned bot);

#ifdef RECOMP_DEBUG
void duke_bot_trace_command(Runtime *rt, unsigned bot, uint32_t command, bool sidestep);
#endif
