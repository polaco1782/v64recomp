#if !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L
#endif
#include "editor.h"
#include <time.h>
#include "editor_ai.h"
#include "texture_pack.h"
#include "host.h"
#include "runtime.h"
#include "stb_easy_font.h"
#include <SDL.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    thumb_side = 64,
    recent_limit = 128,
    bucket_count = 256,
    columns = 7,
    rows = 4,
    page_size = columns * rows,
    cell_size = 96,
    margin = 8,
    grid_height = rows * cell_size + margin,
    footer_height = 104
};

struct Gles2EditorPreview {
    unsigned width, height;
    uint8_t pixels[thumb_side * thumb_side * 4];
};

typedef struct Thumbnail {
    uint64_t key, frame, ai_id, loose_id;
    struct Thumbnail *newer, *older, *next_hash;
    unsigned width, height, gallery_index;
    bool replaced, ai, loose, intensity;
    unsigned selection_order; /* One-based, zero when unselected. */
    uint8_t *original;
    Gles2EditorPreview preview;
} Thumbnail;

typedef struct AiRequest {
    struct AiRequest *next;
    unsigned count;
    Gles2AiLayout layout;
    char *zip;
    SDL_atomic_t canceled, done;
    const char *error;
    Gles2AiTile tiles[];
} AiRequest;

struct Gles2TextureEditor {
    char *directory;
    unsigned limit;
    Gles2AiLayout layout;
    AiRequest *first, *last;
    SDL_Thread *worker;
    uint64_t ai_started_ns, ai_average_ns;
    unsigned pending;
    bool ai_paused;
    char ai_status[128];
    Thumbnail *buckets[bucket_count], *newest, *oldest;
    Thumbnail **items; /* Frozen in draw order while the gallery is open. */
    uint64_t frame;
    unsigned count, focus, selected_count, page;
};

static void sample(Gles2EditorPreview *t, unsigned tile_width, unsigned tile_height, unsigned width, unsigned height,
                   const uint8_t *rgba) {
    unsigned longest = SDL_max(tile_width, tile_height);
    t->width = SDL_max(1u, thumb_side * tile_width / longest);
    t->height = SDL_max(1u, thumb_side * tile_height / longest);
    for (unsigned y = 0; y < t->height; ++y)
        for (unsigned x = 0; x < t->width; ++x) {
            size_t offset = ((size_t)(y * height / t->height) * width + x * width / t->width) * 4;
            memcpy(t->pixels + ((size_t)y * t->width + x) * 4, rgba + offset, 4);
        }
}

Gles2EditorPreview *gles2_editor_make_preview(unsigned tile_width, unsigned tile_height, const Gles2PackImage *image) {
    if (!tile_width || !tile_height || tile_width > 4096 || tile_height > 4096 || !image || !image->pixels ||
        !image->width || !image->height)
        return NULL;
    Gles2EditorPreview *preview = calloc(1, sizeof(*preview));
    if (preview)
        sample(preview, tile_width, tile_height, image->width, image->height, image->pixels);
    return preview;
}

static const char *install(const char *source, const char *directory, Thumbnail *t, unsigned limit) {
    SDL_RWops *file = SDL_RWFromFile(source, "rb");
    if (!file)
        return "Could not open PNG";
    Sint64 size = SDL_RWsize(file);
    if (size < 8 || size > GLES2_TEXTURE_MAX_PNG_BYTES) {
        SDL_RWclose(file);
        return "PNG must be 16 MiB or smaller";
    }
    size_t n = 0;
    void *bytes = SDL_LoadFile_RW(file, &n, 1);
    if (!bytes)
        return "Could not read PNG";
    Gles2PackImage image = {0};
    const char *error = NULL;
    char *target = NULL;
    if (!gles2_texture_decode_loose_png(bytes, n, limit, &image))
        error = "Select a valid PNG within the texture size limit";
    else if (SDL_asprintf(&target, "%s/%016" PRIx64 ".gles.png", directory, t->key) < 0 ||
             !recomp_create_directories(directory) || !recomp_save_image(target, bytes, n))
        error = "Could not save replacement";
    else {
        sample(&t->preview, t->width, t->height, image.width, image.height, image.pixels);
        t->loose_id = t->key;
        t->replaced = t->loose = true;
    }
    SDL_free(target);
    SDL_free(bytes);
    gles2_texture_pack_free_image(&image);
    return error;
}

static SDL_Rect cell(unsigned index) {
    return (SDL_Rect){margin + (int)(index % columns) * cell_size, margin + (int)(index / columns) * cell_size,
                      cell_size - margin, cell_size - margin};
}

static void color(SDL_Renderer *r, uint8_t red, uint8_t green, uint8_t blue) {
    SDL_SetRenderDrawColor(r, red, green, blue, 255);
}

static void draw_text(SDL_Renderer *renderer, int x, int y, const char *text) {
    char label[100];
    snprintf(label, sizeof(label), "%s", text);
    _Alignas(float) char vertices[32000];
    const int quads = stb_easy_font_print(0, 0, label, NULL, vertices, sizeof(vertices));
    for (int i = 0; i < quads; ++i) {
        float top_left[2], bottom_right[2];
        memcpy(top_left, vertices + i * 64, sizeof(top_left));
        memcpy(bottom_right, vertices + i * 64 + 32, sizeof(bottom_right));
        SDL_Rect rect = {x + (int)(top_left[0]), y + (int)(top_left[1]), (int)(bottom_right[0] - top_left[0]),
                         (int)(bottom_right[1] - top_left[1])};
        SDL_RenderFillRect(renderer, &rect);
    }
}

Gles2TextureEditor *gles2_editor_create(const char *dir) {
    if (!dir || !*dir)
        return NULL;
    Gles2TextureEditor *s = calloc(1, sizeof(*s));
    if (s && !(s->directory = SDL_strdup(dir))) {
        free(s);
        return NULL;
    }
    return s;
}

static unsigned bucket(uint64_t key) {
    return (unsigned)(key ^ (key >> 32)) % bucket_count;
}

static Thumbnail *find(const Gles2TextureEditor *s, uint64_t key) {
    for (Thumbnail *t = s->buckets[bucket(key)]; t; t = t->next_hash)
        if (t->key == key)
            return t;
    return NULL;
}

static void forget_oldest(Gles2TextureEditor *s) {
    Thumbnail *t = s->oldest;
    Thumbnail **link = &s->buckets[bucket(t->key)];
    while (*link != t)
        link = &(*link)->next_hash;
    *link = t->next_hash;
    s->oldest = t->newer;
    if (s->oldest)
        s->oldest->older = NULL;
    else
        s->newest = NULL;
    free(t->original);
    free(t);
    --s->count;
}

static void free_request(AiRequest *request) {
    for (unsigned i = 0; i < request->count; ++i) {
        free(request->tiles[i].native.pixels);
        gles2_texture_pack_free_image(&request->tiles[i].improved);
    }
    SDL_free(request->zip);
    free(request);
}

static void pop_request(Gles2TextureEditor *s) {
    AiRequest *request = s->first;
    s->first = request->next;
    if (!s->first)
        s->last = NULL;
    --s->pending;
    free_request(request);
}

void gles2_editor_destroy(Gles2TextureEditor *s) {
    if (s) {
        if (s->worker) {
            SDL_AtomicSet(&s->first->canceled, 1);
            SDL_WaitThread(s->worker, NULL);
        }
        while (s->first)
            pop_request(s);
        while (s->oldest)
            forget_oldest(s);
        SDL_free(s->directory);
        free(s);
    }
}

/* The cache and gallery have independent lifetimes. Track actual tile use even
 * when its GPU upload is shared or still resident. Move links, not pixel buffers. */
static void mark_used(Gles2TextureEditor *s, Thumbnail *t) {
    t->frame = s->frame;
    if (s->newest == t)
        return;
    if (t->newer)
        t->newer->older = t->older;
    if (t->older)
        t->older->newer = t->newer;
    if (s->oldest == t)
        s->oldest = t->newer;
    t->older = s->newest;
    t->newer = NULL;
    if (s->newest)
        s->newest->newer = t;
    else
        s->oldest = t;
    s->newest = t;
}

bool gles2_editor_touch(Gles2TextureEditor *s, uint64_t key, bool replaced) {
    Thumbnail *t = find(s, key);
    if (!t || t->replaced != replaced || !t->preview.width)
        return false;
    mark_used(s, t);
    return true;
}

void gles2_editor_presented(Gles2TextureEditor *s) {
    if (!s || !s->newest || s->newest->frame != s->frame)
        return;
    /* VI can still display the preceding draw. Keep both textured frames in
     * full, then fill the recent history from older draws. Idle VI ticks do not age it. */
    while (s->count > recent_limit && s->frame - s->oldest->frame > 1)
        forget_oldest(s);
    ++s->frame;
}

static Thumbnail *observe(Gles2TextureEditor *s, uint64_t key, unsigned width, unsigned height, bool replaced,
                          bool intensity) {
    if (!width || !height || width > 4096 || height > 4096)
        return NULL;
    Thumbnail *t = find(s, key);
    if (!t) {
        t = calloc(1, sizeof(*t));
        if (!t)
            return NULL;
        unsigned slot = bucket(key);
        t->key = key;
        t->intensity = intensity;
        t->width = width;
        t->height = height;
        t->next_hash = s->buckets[slot];
        s->buckets[slot] = t;
        ++s->count;
    }
    t->replaced = replaced;
    mark_used(s, t);
    return t;
}

/* Keep native texels independently of the displayed preview. Repeated AI edits
 * always start from the same tile, including when a pack was loaded at startup. */
static uint8_t *allocate_original(Thumbnail *t) {
    if (!t || t->original || t->width > GLES2_TEXTURE_MAX_SIDE / 4 || t->height > GLES2_TEXTURE_MAX_SIDE / 4)
        return NULL;
    t->original = malloc((size_t)t->width * t->height * 4);
    return t->original;
}

void gles2_editor_observe(Gles2TextureEditor *editor, uint64_t key, unsigned width, unsigned height, bool intensity,
                          const uint8_t *rgba) {
    if (!editor || !rgba || gles2_editor_touch(editor, key, false))
        return;
    Thumbnail *t = observe(editor, key, width, height, false, intensity);
    if (t) {
        uint8_t *original = allocate_original(t);
        if (original)
            memcpy(original, rgba, (size_t)width * height * 4);
        sample(&t->preview, t->width, t->height, width, height, rgba);
    }
}

uint8_t *gles2_editor_observe_replacement(Gles2TextureEditor *editor, uint64_t key, unsigned width, unsigned height,
                                          bool intensity, const Gles2EditorPreview *preview) {
    if (!editor || !preview)
        return NULL;
    Thumbnail *t = observe(editor, key, width, height, true, intensity);
    if (t)
        t->preview = *preview;
    return allocate_original(t);
}

static size_t editable_sources(Thumbnail *t, Gles2TexturePack *pack) {
    size_t ai = SIZE_MAX, loose = SIZE_MAX;
    t->ai = gles2_texture_pack_ai(pack, t->key, &ai);
    t->ai_id = t->ai ? gles2_texture_pack_stored_id(pack, ai) : t->key;
    t->loose = gles2_texture_pack_local(pack, t->key, &loose);
    t->loose_id = t->loose ? gles2_texture_pack_stored_id(pack, loose) : t->key;
    return t->ai ? ai : loose;
}

static const char *remove_replacement(Thumbnail *t, Gles2TextureEditor *editor, const char *zip) {
    const char *error =
        t->ai ? gles2_ai_remove(zip, t->ai_id) : gles2_editor_remove_loose(editor->directory, t->loose_id);
    if (error)
        return error;
    /* Removing the winning edit can uncover another legacy edit for the same tile. */
    Gles2TexturePack *pack = gles2_texture_pack_open(zip, editor->directory, NULL);
    size_t source = editable_sources(t, pack);
    t->replaced = source != SIZE_MAX;
    Gles2PackImage image;
    Gles2PackTile tile = {t->key, t->width, t->height};
    if (t->replaced && gles2_texture_pack_decode(pack, source, tile, editor->limit, &image)) {
        sample(&t->preview, t->width, t->height, image.width, image.height, image.pixels);
        gles2_texture_pack_free_image(&image);
    } else if (t->original)
        sample(&t->preview, t->width, t->height, t->width, t->height, t->original);
    else
        t->preview.width = 0;
    gles2_texture_pack_close(pack);
    return NULL;
}

static const SDL_Rect improve_button = {margin, grid_height + 34, 124, 22};
static const SDL_Rect selection_button = {margin + 132, grid_height + 34, 144, 22};

static const SDL_Rect layout_button = {margin + 284, grid_height + 34, 155, 22};
static const char *const layout_labels[GLES2_AI_LAYOUT_COUNT] = {"Set layout: Auto", "Set layout: Across",
                                                                 "Set layout: Down", "Set layout: Frames"};

enum SelectionMode { SELECT_ONLY, SELECT_ADD, SELECT_TOGGLE };

static void select_tile(Gles2TextureEditor *s, unsigned index, enum SelectionMode mode) {
    Thumbnail *t = s->items[index];
    s->page = index / page_size * page_size;
    if (mode == SELECT_ONLY) {
        for (unsigned i = 0; i < s->count; ++i)
            s->items[i]->selection_order = 0;
        s->selected_count = 0;
    }
    if (mode == SELECT_TOGGLE && t->selection_order) {
        for (unsigned i = 0; i < s->count; ++i)
            if (s->items[i]->selection_order > t->selection_order)
                --s->items[i]->selection_order;
        t->selection_order = 0;
        --s->selected_count;
        if (s->focus == index && s->selected_count)
            for (unsigned i = 0; i < s->count; ++i)
                if (s->items[i]->selection_order) {
                    s->focus = i;
                    break;
                }
    } else {
        if (!t->selection_order)
            t->selection_order = ++s->selected_count;
        s->focus = index;
    }
}

static bool is_queued(const Gles2TextureEditor *s, uint64_t key) {
    for (const AiRequest *request = s->first; request; request = request->next)
        for (unsigned i = 0; i < request->count; ++i)
            if (request->tiles[i].key == key)
                return true;
    return false;
}

static bool can_queue(const Gles2TextureEditor *s, const Thumbnail *t) {
    return t->selection_order && t->original && t->width <= s->limit / GLES2_AI_SCALE &&
           t->height <= s->limit / GLES2_AI_SCALE && !is_queued(s, t->key);
}

static bool can_improve(const Gles2TextureEditor *s) {
    for (unsigned i = 0; i < s->count; ++i)
        if (can_queue(s, s->items[i]))
            return true;
    return false;
}

static const char *set_unavailable(const Gles2TextureEditor *s) {
    if (s->selected_count < 2 || s->selected_count > GLES2_AI_MAX_SET)
        return "Select 2 to 8 tiles to improve as a set";
    for (unsigned i = 0; i < s->count; ++i)
        if (s->items[i]->selection_order && !can_queue(s, s->items[i]))
            return "Each tile in the set needs an available native source, supported size and no pending edit";
    return NULL;
}

static const char *queue_tiles(Gles2TextureEditor *s, const char *zip, const Thumbnail **ordered, unsigned count) {
    AiRequest *request = calloc(1, sizeof(*request) + count * sizeof(*request->tiles));
    if (!request)
        return "Out of memory queuing textures";
    request->count = count;
    request->layout = count > 1 ? s->layout : GLES2_AI_AUTO;
    request->zip = SDL_strdup(zip);
    for (unsigned i = 0; i < count; ++i) {
        const Thumbnail *t = ordered[i];
        size_t bytes = (size_t)t->width * t->height * 4;
        Gles2AiTile *tile = &request->tiles[i];
        tile->key = t->key;
        tile->intensity = t->intensity;
        tile->native = (Gles2PackImage){.width = t->width, .height = t->height, .pixels = malloc(bytes)};
        if (!request->zip || !tile->native.pixels) {
            free_request(request);
            return "Out of memory queuing textures";
        }
        memcpy(tile->native.pixels, t->original, bytes);
        /* Present I4/I8 as one grayscale signal. The RDP also samples that
         * signal as alpha, which the editor restores on the finished PNG. */
        if (tile->intensity)
            for (size_t a = 3; a < bytes; a += 4)
                tile->native.pixels[a] = 255;
    }
    if (s->last)
        s->last->next = request;
    else
        s->first = request;
    s->last = request;
    ++s->pending;
    return NULL;
}

static const char *queue_selection(Gles2TextureEditor *s, const char *zip, bool set) {
    const Thumbnail *ordered[GLES2_AI_MAX_SET];
    if (set) {
        const char *error = set_unavailable(s);
        if (error)
            return error;
        for (unsigned i = 0; i < s->count; ++i) {
            const Thumbnail *t = s->items[i];
            if (t->selection_order)
                ordered[t->selection_order - 1] = t;
        }
        return queue_tiles(s, zip, ordered, s->selected_count);
    }
    unsigned added = 0;
    for (unsigned i = 0; i < s->count; ++i) {
        const Thumbnail *t = s->items[i];
        if (!can_queue(s, t))
            continue;
        const char *error = queue_tiles(s, zip, &t, 1);
        if (error)
            return error;
        ++added;
    }
    return added < s->selected_count ? "Skipped unavailable or already queued tiles" : NULL;
}

/* The renderer owns the queue. The worker publishes only the result of its
 * current request, which owns its native pixels even if the gallery evicts the
 * tile. */
static int SDLCALL run_ai_request(void *data) {
    AiRequest *request = data;
    request->error =
        gles2_ai_improve(request->tiles, request->count, request->zip, request->layout, &request->canceled);
    SDL_AtomicSet(&request->done, 1);
    return 0;
}

static bool update_ai(Gles2TextureEditor *s, bool *changed) {
    if (!s || !s->first || s->ai_paused)
        return false;
    AiRequest *request = s->first;
    if (!s->worker) {
        s->ai_started_ns = recomp_monotonic_ns();
        s->worker = SDL_CreateThread(run_ai_request, "gles2-texture-ai", request);
        if (s->worker)
            return false;
        request->error = "Could not start the AI texture worker";
    } else {
        if (!SDL_AtomicGet(&request->done))
            return false;
        SDL_WaitThread(s->worker, NULL);
        s->worker = NULL;
    }
    if (!request->error) {
        uint64_t duration = recomp_monotonic_ns() - s->ai_started_ns;
        s->ai_average_ns = s->ai_average_ns ? (s->ai_average_ns * 3 + duration) / 4 : duration;
        for (unsigned i = 0; i < request->count; ++i) {
            const Gles2AiTile *tile = &request->tiles[i];
            Thumbnail *t = find(s, tile->key);
            if (t) {
                sample(&t->preview, t->width, t->height, tile->improved.width, tile->improved.height,
                       tile->improved.pixels);
                t->ai_id = t->key;
                t->ai = t->replaced = true;
            }
        }
        *changed = true;
    }
    if (request->count > 1)
        snprintf(s->ai_status, sizeof(s->ai_status), "%u-tile set: %s", request->count,
                 request->error ? request->error : "Saved matched textures to ZIP");
    else
        snprintf(s->ai_status, sizeof(s->ai_status), "%016" PRIx64 ": %s", request->tiles[0].key,
                 request->error ? request->error : "Saved AI replacement to ZIP");
    SDL_Log("GLES2 texture editor: %s", s->ai_status);
    if (gles2_ai_pause_for_error(request->error)) {
        s->ai_paused = true;
        SDL_AtomicSet(&request->done, 0);
        return true;
    }
    pop_request(s);
    return true;
}

bool gles2_editor_poll_ai(Gles2TextureEditor *s) {
    bool changed = false;
    update_ai(s, &changed);
    return changed;
}

bool gles2_editor_status_text(const Gles2TextureEditor *s, char *text, size_t size) {
    if (!s || !s->pending)
        return false;
    if (s->ai_paused) {
        snprintf(text, size, "AI edits: %u pending | Paused", s->pending);
    } else {
        const double ns_per_second = 1e9;
        double typical = s->ai_average_ns ? s->ai_average_ns / ns_per_second : 75.0;
        double elapsed = s->worker ? (recomp_monotonic_ns() - s->ai_started_ns) / ns_per_second : 0.0;
        double current = SDL_max(typical - elapsed, SDL_max(typical / 4, 1.0));
        double seconds_remaining = typical * (s->pending - 1) + current;
        char clock[8] = {0};
        struct timespec now;
        struct tm local;
        if (timespec_get(&now, TIME_UTC) == TIME_UTC) {
            time_t finish = now.tv_sec + (time_t)(now.tv_nsec / 1e9 + seconds_remaining);
#ifdef _WIN32
            if (!localtime_s(&local, &finish))
#else
            if (localtime_r(&finish, &local))
#endif
                strftime(clock, sizeof(clock), "%H:%M", &local);
        }
        if (*clock)
            snprintf(text, size, "AI edits: %u pending | ETA ~%s", s->pending, clock);
        else
            snprintf(text, size, "AI edits: %u pending | ETA ~%" PRIu64 "m", s->pending,
                     ((uint64_t)seconds_remaining + 59) / 60);
    }
    return true;
}

static void button(SDL_Renderer *r, const SDL_Rect *rect, const char *label, bool enabled) {
    color(r, enabled ? 51 : 39, enabled ? 84 : 42, enabled ? 99 : 46);
    SDL_RenderFillRect(r, rect);
    uint8_t ink = enabled ? 240 : 130;
    color(r, ink, ink, ink);
    draw_text(r, rect->x + 8, rect->y + 6, label);
}

static const char guidance[] = "Esc or F8 to return to the game";

static void paint(SDL_Renderer *renderer, Gles2TextureEditor *state, const char *message) {
    color(renderer, 25, 27, 31);
    SDL_RenderClear(renderer);
    const unsigned page = state->page;
    for (unsigned i = page; i < SDL_min(page + page_size, state->count); i++) {
        const Thumbnail *t = state->items[i];
        SDL_Rect bounds = cell(i - page);
        color(renderer, t->selection_order ? 110 : 57, t->selection_order ? 228 : (t->replaced ? 136 : 60),
              t->selection_order ? 255 : 67);
        SDL_RenderFillRect(renderer, &bounds);
        if (!t->preview.width)
            continue;
        const SDL_Rect preview = {bounds.x + (bounds.w - (int)(t->preview.width)) / 2,
                                  bounds.y + (bounds.h - (int)(t->preview.height)) / 2, (int)(t->preview.width),
                                  (int)(t->preview.height)};
        const int checker = 8;
        for (int y = 0; y < preview.h; y += checker)
            for (int x = 0; x < preview.w; x += checker) {
                uint8_t shade = ((x / checker + y / checker) & 1) ? 100 : 64;
                color(renderer, shade, shade, shade);
                SDL_Rect square = {preview.x + x, preview.y + y, SDL_min(checker, preview.w - x),
                                   SDL_min(checker, preview.h - y)};
                SDL_RenderFillRect(renderer, &square);
            }
        SDL_Texture *image =
            SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STATIC, preview.w, preview.h);
        if (image) {
            SDL_SetTextureBlendMode(image, SDL_BLENDMODE_BLEND);
            if (SDL_UpdateTexture(image, NULL, t->preview.pixels, preview.w * 4) == 0)
                SDL_RenderCopy(renderer, image, NULL, &preview);
            SDL_DestroyTexture(image);
        }
        if (state->selected_count > 1 && t->selection_order) {
            char number[16];
            snprintf(number, sizeof(number), "%u", t->selection_order);
            SDL_Rect badge = {bounds.x + 2, bounds.y + 2, stb_easy_font_width(number) + 6, 14};
            color(renderer, 25, 27, 31);
            SDL_RenderFillRect(renderer, &badge);
            color(renderer, 255, 255, 255);
            draw_text(renderer, badge.x + 3, badge.y + 3, number);
        }
    }
    color(renderer, 211, 222, 233);
    char label[100];
    if (!state->count) {
        snprintf(label, sizeof(label), "No editable textures seen yet");
    } else if (!state->selected_count) {
        snprintf(label, sizeof(label), "No tiles selected");
    } else {
        const Thumbnail *t = state->items[state->focus];
        snprintf(label, sizeof(label), "%u selected / %016" PRIx64 " / native %u x %u / %u of %u%s",
                 state->selected_count, t->key, t->width, t->height, state->focus + 1, state->count,
                 t->replaced ? " / replacement" : "");
    }
    draw_text(renderer, margin, grid_height + 4, label);
    draw_text(renderer, margin, grid_height + 20,
              "Shift-click thumbnails to add or remove tiles. Shift-click a triangle for its second texture.");
    color(renderer, 110, 228, 255);
    Thumbnail *t = state->selected_count == 1 ? state->items[state->focus] : NULL;
    bool ready = can_improve(state);
    button(renderer, &improve_button,
           state->ai_paused            ? "Resume AI queue"
           : state->selected_count > 1 ? "Improve each"
                                       : "Improve with AI",
           state->ai_paused || ready);
    if (state->selected_count > 1) {
        button(renderer, &layout_button, layout_labels[state->layout], true);
        button(renderer, &selection_button, "Improve as set", !set_unavailable(state));
    } else
        button(renderer, &selection_button, t && t->ai ? "Remove AI version" : "Remove replacement",
               !state->first && t && (t->ai || t->loose));
    color(renderer, 110, 228, 255);
    if (state->first) {
        if (state->first->count > 1)
            snprintf(label, sizeof(label), "AI queue%s: %u remaining / %u-tile set", state->ai_paused ? " paused" : "",
                     state->pending, state->first->count);
        else
            snprintf(label, sizeof(label), "AI queue%s: %u remaining / %016" PRIx64, state->ai_paused ? " paused" : "",
                     state->pending, state->first->tiles[0].key);
        draw_text(renderer, margin, grid_height + 61, label);
    } else if (state->selected_count > 1) {
        const char *reason = set_unavailable(state);
        draw_text(renderer, margin, grid_height + 61,
                  reason ? reason : "Improve as set matches the tiles in numbered selection order.");
    } else if (state->selected_count && !ready) {
        snprintf(label, sizeof(label), "Native source unavailable or output exceeds the %u px texture limit",
                 state->limit);
        draw_text(renderer, margin, grid_height + 61, label);
    } else if (*state->ai_status) {
        draw_text(renderer, margin, grid_height + 61, guidance);
    }
    if (message)
        draw_text(renderer, margin, grid_height + 80, message);
    else
        draw_text(renderer, margin, grid_height + 80, *state->ai_status ? state->ai_status : guidance);
    SDL_RenderPresent(renderer);
}

static void select_delta(Gles2TextureEditor *state, int delta) {
    if (state->count) {
        unsigned index = SDL_min(state->count - 1, state->page + state->focus % page_size);
        select_tile(state, (unsigned)SDL_clamp((int)index + delta, 0, (int)state->count - 1), SELECT_ONLY);
    }
}

static void browse_page(Gles2TextureEditor *s, int direction) {
    if (s->count) {
        int last = (int)((s->count - 1) / page_size);
        s->page = (unsigned)SDL_clamp((int)(s->page / page_size) + direction, 0, last) * page_size;
    }
}

Gles2EditorResult gles2_editor_run(Gles2TextureEditor *editor, Gles2TexturePack *pack, const char *zip,
                                   const TextureEditorScene *scene) {
    SDL_Window *game = scene->window;
    if (editor && !editor->worker)
        gles2_texture_pack_flush_mappings(pack);
    unsigned max_texture_size = scene->max_texture_size;
    if (!zip || !editor || !game)
        return GLES2_EDITOR_OPEN_FAILED;
    const Uint32 game_window = SDL_GetWindowID(game);
    int x, y, w;
    SDL_GetWindowPosition(game, &x, &y);
    SDL_GetWindowSize(game, &w, NULL);
    const int gallery_w = columns * cell_size + margin, gallery_h = grid_height + footer_height;
    SDL_Rect desktop;
    if (SDL_GetDisplayUsableBounds(SDL_GetWindowDisplayIndex(game), &desktop) == 0) {
        int right = desktop.x + desktop.w - gallery_w;
        x = x + w <= right || x - gallery_w < desktop.x ? SDL_min(x + w, right) : x - gallery_w;
        x = SDL_max(x, desktop.x);
        y = SDL_clamp(y, desktop.y, SDL_max(desktop.y, desktop.y + desktop.h - gallery_h));
    }
    SDL_Window *window = SDL_CreateWindow("GLES2 Texture Editor", x, y, gallery_w, gallery_h, SDL_WINDOW_ALWAYS_ON_TOP);
    if (!window) {
        SDL_Log("GLES2 texture editor: %s", SDL_GetError());
        return GLES2_EDITOR_OPEN_FAILED;
    }
    SDL_Renderer *renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_SOFTWARE);
    if (!renderer) {
        SDL_DestroyWindow(window);
        SDL_Log("GLES2 texture editor: %s", SDL_GetError());
        return GLES2_EDITOR_OPEN_FAILED;
    }
    if (editor->count) {
        editor->items = calloc(editor->count, sizeof(*editor->items));
        if (!editor->items) {
            SDL_DestroyRenderer(renderer);
            SDL_DestroyWindow(window);
            return GLES2_EDITOR_OPEN_FAILED;
        }
        unsigned index = 0;
        for (Thumbnail *t = editor->newest; t; t = t->older)
            editor->items[index++] = t;
    }
    const Uint32 id = SDL_GetWindowID(window);
    const Uint8 drop_state = SDL_EventState(SDL_DROPFILE, SDL_QUERY);
    SDL_EventState(SDL_DROPFILE, SDL_ENABLE);
    SDL_bool click_through = SDL_GetHintBoolean(SDL_HINT_MOUSE_FOCUS_CLICKTHROUGH, SDL_FALSE);
    SDL_SetHint(SDL_HINT_MOUSE_FOCUS_CLICKTHROUGH, "1");
    editor->limit = SDL_min((unsigned)GLES2_TEXTURE_MAX_SIDE, max_texture_size);
    editor->page = editor->focus = 0;
    editor->selected_count = editor->count ? 1 : 0;
    for (unsigned i = 0; i < editor->count; ++i) {
        Thumbnail *t = editor->items[i];
        t->gallery_index = i;
        t->selection_order = i == 0 ? 1 : 0;
        editable_sources(t, pack);
    }
    const char *message = NULL;
    unsigned shift = SDL_GetModState() & KMOD_SHIFT;
    bool changed = false, quit = false, closed = false;
    unsigned hovered = 0;
    scene->display(scene->context, true, hovered);
    paint(renderer, editor, message);
    while (!closed) {
        SDL_Event event;
        if (update_ai(editor, &changed)) {
            message = NULL;
            paint(renderer, editor, message);
        }
        if (editor->first && !editor->ai_paused) {
            if (!SDL_WaitEventTimeout(&event, 100))
                continue;
        } else if (!SDL_WaitEvent(&event))
            break;
        /* Mouse events have no modifiers. Follow key events in order so a queued
         * Shift release cannot change the meaning of an earlier click. */
        if (event.type == SDL_KEYDOWN || event.type == SDL_KEYUP)
            shift = event.key.keysym.mod & KMOD_SHIFT;
        if (event.type == SDL_WINDOWEVENT && event.window.event == SDL_WINDOWEVENT_FOCUS_LOST)
            shift = 0;
        if (event.type == SDL_WINDOWEVENT && event.window.event == SDL_WINDOWEVENT_FOCUS_GAINED)
            shift = SDL_GetModState() & KMOD_SHIFT;
        if (event.type == SDL_QUIT || (event.type == SDL_WINDOWEVENT && event.window.windowID == game_window &&
                                       event.window.event == SDL_WINDOWEVENT_CLOSE)) {
            quit = closed = true;
        } else if (event.type == SDL_MOUSEMOTION && event.motion.windowID == game_window) {
            unsigned hit = scene->hit(scene->context, event.motion.x, event.motion.y);
            if (hovered != hit) {
                hovered = hit;
                scene->display(scene->context, true, hovered);
            }
        } else if (event.type == SDL_MOUSEBUTTONDOWN && event.button.windowID == game_window &&
                   event.button.button == SDL_BUTTON_LEFT) {
            hovered = scene->hit(scene->context, event.button.x, event.button.y);
            uint64_t keys[2];
            unsigned tiles = scene->pick_keys(scene->context, hovered, keys);
            if (tiles) {
                bool secondary = shift && tiles == 2;
                Thumbnail *t = find(editor, keys[secondary ? 1 : 0]);
                if (t) {
                    select_tile(editor, t->gallery_index, shift ? SELECT_ADD : SELECT_ONLY);
                    message = secondary    ? "Selected this triangle's second texture"
                              : tiles == 2 ? "Selected first texture. Shift-click for the second"
                                           : "This triangle uses one distinct texture";
                } else
                    message = "This texture is no longer in the gallery";
            } else
                message = hovered ? "This triangle has no texture" : "No triangle at this point";
            scene->display(scene->context, true, hovered);
            paint(renderer, editor, message);
            SDL_RaiseWindow(window);
        } else if (event.type == SDL_WINDOWEVENT && event.window.windowID == game_window &&
                   (event.window.event == SDL_WINDOWEVENT_EXPOSED ||
                    event.window.event == SDL_WINDOWEVENT_SIZE_CHANGED ||
                    event.window.event == SDL_WINDOWEVENT_LEAVE)) {
            hovered = 0;
            scene->display(scene->context, true, hovered);
        } else if (event.type == SDL_KEYDOWN && event.key.windowID == game_window && !event.key.repeat &&
                   (event.key.keysym.scancode == SDL_SCANCODE_ESCAPE || event.key.keysym.scancode == SDL_SCANCODE_F8)) {
            closed = true;
        } else if (event.type == SDL_WINDOWEVENT && event.window.windowID == id) {
            if (event.window.event == SDL_WINDOWEVENT_CLOSE)
                closed = true;
            else if (event.window.event == SDL_WINDOWEVENT_EXPOSED)
                paint(renderer, editor, message);
        } else if (event.type == SDL_KEYDOWN && event.key.windowID == id) {
            if (event.key.repeat &&
                (event.key.keysym.scancode == SDL_SCANCODE_ESCAPE || event.key.keysym.scancode == SDL_SCANCODE_F8))
                continue;
            switch (event.key.keysym.scancode) {
                case SDL_SCANCODE_ESCAPE:
                case SDL_SCANCODE_F8:
                    closed = true;
                    break;
                case SDL_SCANCODE_LEFT:
                    select_delta(editor, -1);
                    break;
                case SDL_SCANCODE_RIGHT:
                    select_delta(editor, 1);
                    break;
                case SDL_SCANCODE_UP:
                    select_delta(editor, -(int)(columns));
                    break;
                case SDL_SCANCODE_DOWN:
                    select_delta(editor, columns);
                    break;
                case SDL_SCANCODE_PAGEUP:
                    browse_page(editor, -1);
                    break;
                case SDL_SCANCODE_PAGEDOWN:
                    browse_page(editor, 1);
                    break;
                default:
                    continue;
            }
            if (!closed) {
                message = NULL;
                paint(renderer, editor, message);
            }
        } else if (event.type == SDL_MOUSEWHEEL && event.wheel.windowID == id && event.wheel.y) {
            bool up = (event.wheel.y > 0) != (event.wheel.direction == SDL_MOUSEWHEEL_FLIPPED);
            browse_page(editor, up ? -1 : 1);
            message = NULL;
            paint(renderer, editor, message);
        } else if (event.type == SDL_MOUSEBUTTONDOWN && event.button.windowID == id &&
                   event.button.button == SDL_BUTTON_LEFT) {
            unsigned page = editor->page;
            SDL_Point point = {event.button.x, event.button.y};
            Thumbnail *t = editor->selected_count == 1 ? editor->items[editor->focus] : NULL;
            if (SDL_PointInRect(&point, &improve_button) && editor->ai_paused) {
                editor->ai_paused = false;
                editor->ai_status[0] = '\0';
                message = NULL;
                paint(renderer, editor, message);
            } else if (SDL_PointInRect(&point, &improve_button) && can_improve(editor)) {
                message = queue_selection(editor, zip, false);
                paint(renderer, editor, message);
            } else if (SDL_PointInRect(&point, &layout_button) && editor->selected_count > 1) {
                editor->layout = (Gles2AiLayout)((editor->layout + 1) % GLES2_AI_LAYOUT_COUNT);
                message = NULL;
                paint(renderer, editor, message);
            } else if (SDL_PointInRect(&point, &selection_button) && editor->selected_count > 1) {
                message = queue_selection(editor, zip, true);
                paint(renderer, editor, message);
            } else if (SDL_PointInRect(&point, &selection_button) && event.button.clicks <= 1 && !editor->first && t &&
                       (t->ai || t->loose)) {
                const char *error = remove_replacement(t, editor, zip);
                changed |= !error;
                message = error ? error : "Removed. Gameplay will reload the underlying texture";
                paint(renderer, editor, message);
            }
            for (unsigned i = page; i < SDL_min(page + page_size, editor->count); i++) {
                SDL_Rect bounds = cell(i - page);
                if (SDL_PointInRect(&point, &bounds)) {
                    select_tile(editor, i, shift ? SELECT_TOGGLE : SELECT_ONLY);
                    message = NULL;
                    paint(renderer, editor, message);
                    break;
                }
            }
        } else if (event.type == SDL_DROPFILE || event.type == SDL_DROPTEXT) {
            char *path = event.drop.file;
            if (event.type == SDL_DROPFILE && event.drop.windowID == id && editor->count && path) {
                Thumbnail *t = editor->items[editor->focus];
                const char *error = editor->selected_count != 1 ? "Select one tile to import a PNG"
                                    : is_queued(editor, t->key) ? "Wait for this texture to finish before importing"
                                    : t->ai                     ? "Remove the AI version before importing a PNG"
                                                                : install(path, editor->directory, t, max_texture_size);
                changed |= !error;
                message = error ? error : "Saved! Replacement applies when gameplay resumes";
                SDL_Log("GLES2 texture editor: %s", message);
                paint(renderer, editor, message);
            }
            SDL_free(path);
        }
    }
    free(editor->items);
    editor->items = NULL;
    SDL_SetHint(SDL_HINT_MOUSE_FOCUS_CLICKTHROUGH, click_through ? "1" : "0");
    SDL_EventState(SDL_DROPFILE, drop_state);
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    if (!quit) {
        scene->display(scene->context, false, 0);
        SDL_RaiseWindow(game);
    }
    return (Gles2EditorResult)((changed ? GLES2_EDITOR_CHANGED : 0) | (quit ? GLES2_EDITOR_QUIT : 0));
}
