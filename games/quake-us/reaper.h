#pragma once
#include "recomp.h"

bool quake_reaper_enabled(void);
bool quake_reaper_command(Runtime *rt, MipsContext *ctx, RecompFunction original);
