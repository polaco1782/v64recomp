#pragma once
#include "renderer.h"

void doom64_fov_init(RecompRenderer *renderer);
void doom64_fov_begin_tick(void);
void doom64_adjust_pitch(double degrees);
void doom64_reset_pitch(void);
