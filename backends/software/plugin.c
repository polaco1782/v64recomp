#include "rdp.h"
#include "worker.h"
#include "rdp_plugin.h"
#include "renderer_input.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef SOFTWARE_RDP_SSE2
#include <emmintrin.h>
#endif

typedef struct {
    SoftwareRdp rdp;
    RecompSdlInput *controls;
    SDL_Window *window;
    SDL_Surface *frame;
    SoftwareWorker raster;
    SoftwareRasterWorkers workers;
    uint8_t *guest_ram, *snapshot;
    uint64_t *write_mask;
    const uint32_t *words;
    size_t count;
    bool pending, ram_scanout, scanout_deferred;
    RecompViRegisters vi;
    uint32_t base;
    uint64_t elapsed;
} SoftwareBackend;

static bool scanout(SoftwareBackend *s);

static void draw_batch(void *opaque) {
    SoftwareBackend *s = opaque;
    uint64_t start = SDL_GetPerformanceCounter();
    software_rdp_draw(&s->rdp, s->words, s->count);
    uint64_t ticks = SDL_GetPerformanceCounter() - start;
    s->elapsed = (uint64_t)((double)ticks * 1e9 / (double)SDL_GetPerformanceFrequency());
}

static void submit(void *opaque, const uint32_t *words, size_t count, bool parked) {
    SoftwareBackend *s = opaque;
    if (s->pending)
        s->rdp.fail("Software RDP batch submitted before collection", 0);
    s->pending = true;
    s->words = words; /* The plugin ABI keeps these immutable through collection. */
    s->count = count;
    if (!s->raster.thread || parked) {
        s->rdp.ram = s->guest_ram;
        s->rdp.written = NULL;
        draw_batch(s);
        return;
    }
    /* The next display list can read any color/depth target back as a texture.
     * Snapshot while the guest is parked, including for read-modify-write blending. */
    memcpy(s->snapshot, s->guest_ram, s->rdp.ram_size);
    s->rdp.ram = s->snapshot;
    s->rdp.written = s->write_mask;
    software_worker_submit(&s->raster);
}

static bool ready(void *opaque, bool wait) {
    SoftwareBackend *s = opaque;
    return s->pending && software_worker_ready(&s->raster, wait);
}

static void collect(void *opaque, uint64_t *elapsed, uint64_t *cpu) {
    SoftwareBackend *s = opaque;
    if (!ready(s, true))
        s->rdp.fail("Software RDP collection without submission", 0);
    /* A guest store to an untouched byte in the same word must survive.
     * Publish even RDP stores whose value equals the initial snapshot. */
    if (s->rdp.written) {
        size_t groups = (s->rdp.ram_size + 63) / 64;
        for (size_t i = 0; i < groups; ++i) {
            uint64_t mask = s->write_mask[i];
            if (!mask)
                continue;
            s->write_mask[i] = 0;
            if (mask == UINT64_MAX)
                memcpy(s->guest_ram + i * 64, s->snapshot + i * 64, 64);
            else {
                for (uint32_t a = (uint32_t)(i * 64); mask; mask >>= 1, ++a)
                    if (mask & 1)
                        recomp_ram_store8(s->guest_ram, a, recomp_ram_load8(s->snapshot, a));
            }
        }
    }
    s->pending = false;
    if (s->scanout_deferred && !scanout(s))
        s->rdp.fail("Software RDP scanout failed", s->vi.origin);
    *elapsed = s->elapsed;
    *cpu = 0;
}

static void destroy(void *opaque) {
    SoftwareBackend *s = opaque;
    if (s->pending) {
        uint64_t elapsed, cpu;
        collect(s, &elapsed, &cpu);
    }
    software_worker_destroy(&s->raster);
    software_raster_workers_destroy(&s->workers);
    free(s->snapshot);
    free(s->write_mask);
    if (s->rdp.pages) {
        for (size_t i = 0; i < s->rdp.page_count; i++)
            free(s->rdp.pages[i]);
        free(s->rdp.pages);
    }
    recomp_sdl_input_destroy(s->controls);
    SDL_FreeSurface(s->frame);
    SDL_DestroyWindow(s->window);
    SDL_QuitSubSystem(SDL_INIT_VIDEO);
    free(s);
}

static void *create(const RecompRdpCreateInfo *info) {
    if (!info->rdram || !info->rdram_size || info->rdram_size % 4)
        return NULL;
    SoftwareBackend *s = calloc(1, sizeof(*s));
    if (!s)
        return NULL;
    s->guest_ram = info->rdram;
    s->rdp.ram = info->rdram;
    s->rdp.ram_size = info->rdram_size;
    s->rdp.fail = info->fail;
    SDL_SetMainReady();
    if (SDL_InitSubSystem(SDL_INIT_VIDEO) < 0) {
        fprintf(stderr, "Software RDP: SDL video initialization failed: %s\n", SDL_GetError());
        free(s);
        return NULL;
    }
    s->rdp.page_count = (info->rdram_size / 4 + SOFTWARE_RDP_PAGE_WORDS - 1) / SOFTWARE_RDP_PAGE_WORDS;
    s->rdp.pages = calloc(s->rdp.page_count, sizeof(*s->rdp.pages));
    if (!s->rdp.pages) {
        destroy(s);
        return NULL;
    }
    s->window = SDL_CreateWindow(info->title, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, RECOMP_RDP_WINDOW_WIDTH,
                                 RECOMP_RDP_WINDOW_HEIGHT, SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI);
    /* SDL may provide a texture-backed window surface on drivers such as Wayland. */
    if (!s->window || !SDL_GetWindowSurface(s->window)) {
        fprintf(stderr, "Software RDP: %s window initialization failed: %s\n", SDL_GetCurrentVideoDriver(),
                SDL_GetError());
        destroy(s);
        return NULL;
    }
    s->controls = recomp_sdl_input_create(s->window, info);
    if (!s->controls) {
        fprintf(stderr, "Software RDP: input initialization failed: %s\n", SDL_GetError());
        destroy(s);
        return NULL;
    }
    const char *threaded = getenv("RECOMP_SOFTWARE_RENDER_THREAD");
    if (!threaded || strcmp(threaded, "0")) {
        s->snapshot = malloc(info->rdram_size);
        s->write_mask = calloc((info->rdram_size + 63) / 64, sizeof(*s->write_mask));
        if (!s->snapshot || !s->write_mask || !software_worker_create(&s->raster, "Software RDP", draw_batch, s)) {
            fprintf(stderr, "Software RDP: using synchronous rendering after worker setup failed\n");
            software_worker_destroy(&s->raster);
            free(s->snapshot);
            free(s->write_mask);
            s->snapshot = NULL;
            s->write_mask = NULL;
        } else {
            software_raster_workers_create(&s->workers);
            s->rdp.workers = &s->workers;
        }
    }
    return s;
}

static bool full_sync(void *opaque) {
    return ((SoftwareBackend *)opaque)->rdp.sync;
}

static void set_vi(void *opaque, const RecompViRegisters *vi, uint32_t base) {
    SoftwareBackend *s = opaque;
    s->vi = vi ? *vi : (RecompViRegisters){0};
    s->base = base;
}

static void set_ram_scanout(void *opaque) {
    ((SoftwareBackend *)opaque)->ram_scanout = true;
}

#ifdef SOFTWARE_RDP_SSE2
_Static_assert(SOFTWARE_RDP_SCALE == 2, "SSE2 scanout packs a 2x2 pixel block");

static inline __m128i expand_5bit(__m128i channel) {
    return _mm_or_si128(_mm_slli_epi32(channel, 3), _mm_srli_epi32(channel, 2));
}

/* Pack the four subpixels of one native pixel into RGBA32 for SDL. */
static inline __m128i scanout_samples(const SoftwareRdpWord *word, uint32_t native, unsigned bytes, unsigned shift) {
    __m128i samples = word ? _mm_loadu_si128((const __m128i *)word->samples) : _mm_set1_epi32((int32_t)native);
    __m128i red, green, blue;
    if (bytes == 2) {
        samples = _mm_srl_epi32(samples, _mm_cvtsi32_si128((int)shift));
        const __m128i mask = _mm_set1_epi32(31);
        red = expand_5bit(_mm_and_si128(_mm_srli_epi32(samples, 11), mask));
        green = _mm_slli_epi32(expand_5bit(_mm_and_si128(_mm_srli_epi32(samples, 6), mask)), 8);
        blue = _mm_slli_epi32(expand_5bit(_mm_and_si128(_mm_srli_epi32(samples, 1), mask)), 16);
    } else {
        red = _mm_srli_epi32(samples, 24);
        green = _mm_and_si128(_mm_srli_epi32(samples, 8), _mm_set1_epi32(0x0000ff00));
        blue = _mm_and_si128(_mm_slli_epi32(samples, 8), _mm_set1_epi32(0x00ff0000));
    }
    return _mm_or_si128(_mm_or_si128(red, green), _mm_or_si128(blue, _mm_set1_epi32((int32_t)0xff000000u)));
}
#endif

/* The frontend supplies the progressive VI base and native pitch. Scan out
 * the corresponding 2x samples and use native pixels for CPU-drawn areas.
 * Only scan the shadow after collection, when the worker no longer owns it. */
static bool scanout(SoftwareBackend *s) {
    const RecompViRegisters *vi = &s->vi;
    int dots = (int)(vi->h_start & 1023) - (int)((vi->h_start >> 16) & 1023);
    int lines = (int)(vi->v_start & 1023) - (int)((vi->v_start >> 16) & 1023);
    unsigned pitch = vi->width & 4095, format = vi->status & 3;
    unsigned width = dots > 0 ? ((unsigned)dots * (vi->x_scale & 4095) + 1023) / 1024 : 0;
    unsigned height = lines > 0 ? ((unsigned)lines * (vi->y_scale & 4095) + 2047) / 2048 : 0;
    if (width > pitch)
        width = pitch;
    unsigned bytes = format == 3 ? 4 : 2;
    uint32_t address = (s->base ? s->base : vi->origin) & 0xffffff;
    bool visible = format >= 2 && width && height && !(address & (bytes - 1)) &&
                   (uint64_t)address + (((uint64_t)height - 1) * pitch + width) * bytes <= s->rdp.ram_size;
    /* Keep the completed image while a draw owns the shadow. Collection
     * refreshes it using the most recent VI configuration. */
    s->scanout_deferred = visible && s->pending && !s->ram_scanout;
    if (s->scanout_deferred)
        return true;
    if (!visible)
        width = height = 1;
    int output_width = (int)(width * SOFTWARE_RDP_SCALE), output_height = (int)(height * SOFTWARE_RDP_SCALE);
    if (!s->frame || s->frame->w != output_width || s->frame->h != output_height) {
        SDL_FreeSurface(s->frame);
        s->frame = SDL_CreateRGBSurfaceWithFormat(0, output_width, output_height, 32, SDL_PIXELFORMAT_RGBA32);
        if (!s->frame || SDL_SetSurfaceBlendMode(s->frame, SDL_BLENDMODE_NONE) != 0)
            return false;
    }
    if (!visible)
        return SDL_FillRect(s->frame, NULL, SDL_MapRGBA(s->frame->format, 0, 0, 0, 255)) == 0;

    for (unsigned y = 0; y < height; y++) {
        unsigned output_y = y * SOFTWARE_RDP_SCALE;
        uint32_t src = address + y * pitch * bytes;
#ifdef SOFTWARE_RDP_SSE2
        Color *top = (Color *)((uint8_t *)s->frame->pixels + output_y * s->frame->pitch);
        Color *bottom = (Color *)((uint8_t *)top + s->frame->pitch);
#endif
        for (unsigned x = 0; x < width; x++, src += bytes) {
            unsigned output_x = x * SOFTWARE_RDP_SCALE;
            uint32_t native = recomp_ram_load32(s->guest_ram, src & ~3u);
            const SoftwareRdpWord *word =
                s->ram_scanout ? NULL : software_rdp_scanout_word(&s->rdp, src, bytes, native);
            unsigned shift = software_rdp_pixel_shift(src, bytes);
#ifdef SOFTWARE_RDP_SSE2
            __m128i rgba = scanout_samples(word, native, bytes, shift);
            _mm_storel_epi64((__m128i *)(top + output_x), rgba);
            _mm_storel_epi64((__m128i *)(bottom + output_x), _mm_srli_si128(rgba, 8));
#else
            uint32_t mask = software_rdp_pixel_mask(bytes);
            for (unsigned dy = 0; dy < SOFTWARE_RDP_SCALE; dy++) {
                Color *row = (Color *)((uint8_t *)s->frame->pixels + (output_y + dy) * s->frame->pitch);
                for (unsigned dx = 0; dx < SOFTWARE_RDP_SCALE; dx++) {
                    unsigned sample = software_rdp_sample_index(dx, dy);
                    uint32_t value = word ? word->samples[sample] : native;
                    uint32_t pixel = (value >> shift) & mask;
                    Color color = bytes == 2 ? rgba16(pixel, false) : rgba32(pixel);
                    color.c[3] = 255;
                    row[output_x + dx] = color;
                }
            }
#endif
        }
    }
    return true;
}

static bool present(void *opaque) {
    SoftwareBackend *s = opaque;
    SDL_Surface *window = SDL_GetWindowSurface(s->window);
    if (!window || !scanout(s))
        s->rdp.fail("Software RDP scanout failed", s->vi.origin);
    int w = window->w, h = window->h;
    if ((int64_t)w * 3 > (int64_t)h * 4)
        w = h * 4 / 3;
    else
        h = w * 3 / 4;
    SDL_Rect dst = {(window->w - w) / 2, (window->h - h) / 2, w, h};
    /* An opaque frame that covers the window also clears it. */
    bool letterbox = !s->frame || w != window->w || h != window->h;
    if ((letterbox && SDL_FillRect(window, NULL, 0)) || (s->frame && SDL_BlitScaled(s->frame, NULL, window, &dst)) ||
        SDL_UpdateWindowSurface(s->window))
        s->rdp.fail("Software RDP window update failed", s->vi.origin);
    return false;
}

static bool capture(void *opaque, const char *path) {
    SDL_Surface *frame = ((SoftwareBackend *)opaque)->frame;
    if (!frame)
        return false;
    SDL_Surface *rgb = SDL_ConvertSurfaceFormat(frame, SDL_PIXELFORMAT_RGB24, 0);
    if (!rgb)
        return false;
    FILE *f = fopen(path, "wb");
    if (!f) {
        SDL_FreeSurface(rgb);
        return false;
    }
    bool ok = fprintf(f, "P6\n%d %d\n255\n", rgb->w, rgb->h) > 0;
    for (int y = 0; ok && y < rgb->h; y++)
        ok = fwrite((const uint8_t *)rgb->pixels + y * rgb->pitch, 3, rgb->w, f) == (size_t)rgb->w;
    SDL_FreeSurface(rgb);
    return fclose(f) == 0 && ok;
}

static bool input(void *opaque, RecompPad *pad) {
    SoftwareBackend *s = opaque;
    if (!recomp_sdl_input_events(s->controls, NULL, NULL))
        return false;
    const RecompRdpInputConfig *config = recomp_sdl_input_config(s->controls);
    if (config->aspect_update)
        config->aspect_update(config->aspect_userdata, 4.f / 3);
    recomp_sdl_input_read(s->controls, false, pad);
    return true;
}

static void configure_input(void *opaque, const RecompRdpInputConfig *config) {
    recomp_sdl_input_configure(((SoftwareBackend *)opaque)->controls, config);
}

static RecompMouseFrame mouse_frame(void *opaque) {
    return recomp_sdl_input_mouse_frame(((SoftwareBackend *)opaque)->controls);
}

static RecompCameraStick camera_stick(void *opaque) {
    return recomp_sdl_input_camera_stick(((SoftwareBackend *)opaque)->controls);
}

static RecompRumbleOutput rumble_output(void *opaque) {
    return recomp_sdl_input_rumble_output(((SoftwareBackend *)opaque)->controls);
}

static bool can_present_pending(void *opaque) {
    (void)opaque;
    return true;
}

RECOMP_RDP_EXPORT const RecompRdpPlugin *recomp_rdp_plugin_v1(void) {
    static const RecompRdpPlugin plugin = {.abi = RECOMP_RDP_ABI_V1,
                                           .size = sizeof(plugin),
                                           .name = "Software RDP",
                                           .create = create,
                                           .destroy = destroy,
                                           .submit = submit,
                                           .ready = ready,
                                           .collect = collect,
                                           .full_sync = full_sync,
                                           .set_vi = set_vi,
                                           .present = present,
                                           .capture = capture,
                                           .input = input,
                                           .set_input_config = configure_input,
                                           .mouse_frame = mouse_frame,
                                           .camera_stick = camera_stick,
                                           .set_ram_scanout = set_ram_scanout,
                                           .rumble_output = rumble_output,
                                           .can_present_pending = can_present_pending};
    return &plugin;
}
