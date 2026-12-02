#ifndef RECOMP_GLES2_EDITOR_H
#define RECOMP_GLES2_EDITOR_H

#include "texture_pack.h"
#include <stdbool.h>
#include <stdint.h>

struct SDL_Window;
typedef struct Gles2TextureEditor Gles2TextureEditor;
typedef struct Gles2EditorPreview Gles2EditorPreview;

/* The renderer owns the scene and its window for the duration of the gallery. */
typedef struct TextureEditorScene {
    void *context;
    struct SDL_Window *window;
    unsigned max_texture_size;
    void (*display)(void *context, bool outlines, unsigned hovered);
    unsigned (*hit)(void *context, int x, int y);
    unsigned (*pick_keys)(void *context, unsigned id, uint64_t keys[2]);
} TextureEditorScene;

typedef enum Gles2EditorResult {
    GLES2_EDITOR_CLOSED = 0,
    GLES2_EDITOR_CHANGED = 1,
    GLES2_EDITOR_QUIT = 2,
    GLES2_EDITOR_OPEN_FAILED = 4
} Gles2EditorResult;

#ifdef __cplusplus
extern "C" {
#endif

Gles2TextureEditor *gles2_editor_create(const char *overrides_dir);
void gles2_editor_destroy(Gles2TextureEditor *);
/* Called on the renderer thread. Returns true after a replacement is saved. */
bool gles2_editor_poll_ai(Gles2TextureEditor *);
bool gles2_editor_status_text(const Gles2TextureEditor *, char *text, size_t size);
bool gles2_editor_touch(Gles2TextureEditor *, uint64_t key, bool replaced);
void gles2_editor_presented(Gles2TextureEditor *);
void gles2_editor_observe(Gles2TextureEditor *, uint64_t key, unsigned width, unsigned height, bool intensity,
                          const uint8_t *rgba);
Gles2EditorPreview *gles2_editor_make_preview(unsigned tile_width, unsigned tile_height, const Gles2PackImage *image);
/* If newly allocated, fill the returned buffer with the decoded native tile. */
uint8_t *gles2_editor_observe_replacement(Gles2TextureEditor *, uint64_t key, unsigned width, unsigned height,
                                          bool intensity, const Gles2EditorPreview *preview);
Gles2EditorResult gles2_editor_run(Gles2TextureEditor *, Gles2TexturePack *pack, const char *zip,
                                   const TextureEditorScene *scene);

#ifdef __cplusplus
}
#endif

#endif
