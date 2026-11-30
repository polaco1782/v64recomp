#ifndef RECOMP_GLES2_EDITOR_AI_H
#define RECOMP_GLES2_EDITOR_AI_H

#include "texture_pack.h"
#include <SDL_atomic.h>
#ifdef __cplusplus
extern "C" {
#endif

enum { GLES2_AI_SCALE = 8 };

/* Runs on the texture worker. A successful result is decoded and committed to the ZIP. */
const char *gles2_ai_improve(const uint8_t *rgba, unsigned width, unsigned height, const char *zip, uint64_t key,
                             SDL_atomic_t *canceled, Gles2PackImage *image);

typedef struct Gles2AiPng {
    uint8_t *bytes;
    size_t size, capacity;
} Gles2AiPng;

const char *gles2_ai_proxy_improve(const uint8_t *rgba, unsigned width, unsigned height, SDL_atomic_t *canceled,
                                   Gles2PackImage *image, Gles2AiPng *result);
bool gles2_ai_pause_for_error(const char *error);
const char *gles2_editor_remove_loose(const char *dir, uint64_t key);

typedef struct Gles2TileMapping {
    uint64_t stored, key;
} Gles2TileMapping;

const char *gles2_archive_store_mappings(const char *zip, const Gles2TileMapping *mappings, size_t count);
const char *gles2_ai_remove(const char *zip, uint64_t key);

#ifdef __cplusplus
}
#endif
#endif
