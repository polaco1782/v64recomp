#ifndef RECOMP_GLES2_EDITOR_AI_H
#define RECOMP_GLES2_EDITOR_AI_H

#include "texture_pack.h"
#include <SDL_atomic.h>
#ifdef __cplusplus
extern "C" {
#endif

enum { GLES2_AI_SCALE = 8, GLES2_AI_MAX_SET = 8 };

typedef enum Gles2AiLayout {
    GLES2_AI_AUTO,
    GLES2_AI_ROW,
    GLES2_AI_COLUMN,
    GLES2_AI_FRAMES,
    GLES2_AI_LAYOUT_COUNT
} Gles2AiLayout;

typedef struct Gles2AiTile {
    uint64_t key;
    bool intensity; /* Native reference is opaque grayscale for I4/I8. */
    Gles2PackImage native, improved;
} Gles2AiTile;

/* A request owns its pixels. All improved tiles are committed in one ZIP edit. */
const char *gles2_ai_improve(Gles2AiTile *tiles, unsigned count, const char *zip, Gles2AiLayout layout,
                             SDL_atomic_t *canceled);

typedef struct Gles2AiPng {
    uint8_t *bytes;
    size_t size, capacity;
} Gles2AiPng;

const char *gles2_ai_proxy_improve(Gles2AiTile *tiles, unsigned count, Gles2AiLayout layout, SDL_atomic_t *canceled,
                                   Gles2AiPng *results);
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
