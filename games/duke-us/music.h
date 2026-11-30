#ifndef DUKE_MUSIC_H
#define DUKE_MUSIC_H
#include "runtime.h"

typedef struct DukeMusic DukeMusic;

DukeMusic *duke_music_create(const char *data_dir);
void duke_music_mix(Runtime *, void *opaque, int16_t *pcm, unsigned frames, unsigned rate);
void duke_music_destroy(DukeMusic *);

#endif
