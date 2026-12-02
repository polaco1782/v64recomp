#include "rdp.h"
#include "worker.h"
#include "hq2x.h"
#include "rdp_plugin.h"
#include "renderer_input.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef enum { FULL_RENDERING, COLORED_WIREFRAME, COLORED_POLYGONS } SoftwareView;

typedef struct {
    SoftwareRdp rdp;
    SoftwareView view;
    RecompSdlInput *controls;
    SDL_Window *window;
    uint32_t *native_rgba;
    SDL_Surface *filtered, *filter_target;
    SoftwareWorker raster, filter;
    uint8_t *guest_ram, *snapshot;
    uint64_t *write_mask;
    const uint32_t *words;
    size_t count;
    bool pending;
    RecompViRegisters vi;
    uint32_t base;
    uint64_t elapsed;
    void (*fail)(const char *, uint32_t);
} SoftwareBackend;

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
        s->fail("Software RDP batch submitted before collection", 0);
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
        s->fail("Software RDP collection without submission", 0);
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
    *elapsed = s->elapsed;
    *cpu = 0;
}

static void filter_frame(void *opaque) {
    SoftwareBackend *s = opaque;
    SDL_Surface *dst = s->filter_target;
    recomp_hq2x((const uint8_t *)s->native_rgba, dst->w / 2, dst->h / 2, false, false, dst->pixels);
}

static void destroy(void *opaque) {
    SoftwareBackend *s = opaque;
    if (s->pending) {
        uint64_t elapsed, cpu;
        collect(s, &elapsed, &cpu);
    }
    software_worker_destroy(&s->raster);
    software_worker_destroy(&s->filter);
    free(s->snapshot);
    free(s->write_mask);
    SDL_FreeSurface(s->filter_target);
    recomp_sdl_input_destroy(s->controls);
    for (unsigned i = 0; i < SOFTWARE_TEXTURE_SLOTS; i++)
        free(s->rdp.textures[i].pixels);
    free(s->rdp.owners);
    free(s->native_rgba);
    SDL_FreeSurface(s->filtered);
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
    const char *texture_hq2x = getenv("RECOMP_SOFTWARE_TEXTURE_HQ2X");
    s->rdp.texture_hq2x = !texture_hq2x || strcmp(texture_hq2x, "0") != 0;
    s->guest_ram = info->rdram;
    s->rdp.ram = info->rdram;
    s->rdp.ram_size = info->rdram_size;
    s->fail = info->fail;
    SDL_SetMainReady();
    if (SDL_InitSubSystem(SDL_INIT_VIDEO) < 0) {
        fprintf(stderr, "Software RDP: SDL video initialization failed: %s\n", SDL_GetError());
        free(s);
        return NULL;
    }
    s->rdp.owners = calloc(info->rdram_size / 2, sizeof(*s->rdp.owners));
    if (!s->rdp.owners) {
        destroy(s);
        return NULL;
    }
    s->window = SDL_CreateWindow(info->title, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, 960, 720,
                                 SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI);
    /* Let SDL provide a texture-backed window surface on drivers such as Wayland.
     * Rasterization and HQ2x still write ordinary CPU memory. */
    if (!s->window || !SDL_GetWindowSurface(s->window)) {
        fprintf(stderr, "Software RDP: %s window initialization failed: %s\n", SDL_GetCurrentVideoDriver(),
                SDL_GetError());
        destroy(s);
        return NULL;
    }
    s->controls = recomp_sdl_input_create(s->window);
    if (!s->controls) {
        fprintf(stderr, "Software RDP: input initialization failed: %s\n", SDL_GetError());
        destroy(s);
        return NULL;
    }
    const char *threaded = getenv("RECOMP_SOFTWARE_RENDER_THREAD");
    if (!threaded || strcmp(threaded, "0")) {
        s->snapshot = malloc(info->rdram_size);
        s->write_mask = calloc((info->rdram_size + 63) / 64, sizeof(*s->write_mask));
        if (!s->snapshot || !s->write_mask || !software_worker_create(&s->raster, "Software RDP", draw_batch, s) ||
            !software_worker_create(&s->filter, "VI HQ2x", filter_frame, s)) {
            fprintf(stderr, "Software RDP: using synchronous rendering after worker setup failed\n");
            software_worker_destroy(&s->raster);
            software_worker_destroy(&s->filter);
            free(s->snapshot);
            free(s->write_mask);
            s->snapshot = NULL;
            s->write_mask = NULL;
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

/* The ID covers one original RDP primitive, including all of its decoded
 * scanline bands. Internal triangulation edges never appear in the outline. */
static Color geometry_color(const SoftwareBackend *s, uint32_t address, unsigned x, unsigned y, unsigned width,
                            unsigned height, unsigned pitch, unsigned bytes) {
    const uint32_t *owner = s->rdp.owners + address / 2;
    unsigned id = *owner, step = bytes / 2;
    if (!id)
        return rgba32(0x000000ff);
    if (s->view == COLORED_WIREFRAME && x && y && x + 1 < width && y + 1 < height && owner[-(int)step] == id &&
        owner[step] == id && owner[-(int)(pitch * step)] == id && owner[pitch * step] == id)
        return rgba32(0x000000ff);
    return rgba16(id >> 16, false);
}

static void swap_filtered(SoftwareBackend *s) {
    SDL_Surface *previous = s->filtered;
    s->filtered = s->filter_target;
    s->filter_target = previous;
}

static SDL_Surface *frame_surface(unsigned w, unsigned h) {
    return SDL_CreateRGBSurfaceWithFormat(0, (int)(w * 2), (int)(h * 2), 32, SDL_PIXELFORMAT_RGBA32);
}

/* Use native active pixels and the VI pitch. The frontend supplies the
 * pre-field-offset base for a progressive view of the guest framebuffer. */
static bool scanout(SoftwareBackend *s) {
    if (s->filter.busy) {
        if (!software_worker_ready(&s->filter, false))
            return true; /* Redisplay the last completed frame. */
        swap_filtered(s);
    }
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
    if (!visible)
        width = height = 1;
    bool resized = !s->filtered || s->filtered->w != (int)(width * 2) || s->filtered->h != (int)(height * 2);
    if (resized) {
        free(s->native_rgba);
        SDL_FreeSurface(s->filtered);
        s->native_rgba = malloc((size_t)width * height * sizeof(*s->native_rgba));
        SDL_FreeSurface(s->filter_target);
        s->filtered = frame_surface(width, height);
        s->filter_target = frame_surface(width, height);
        if (!s->native_rgba || !s->filtered || !s->filter_target ||
            s->filter_target->pitch != (int)(width * 2 * sizeof(uint32_t)))
            return false;
    }
    if (!visible) {
        memset(s->native_rgba, 0, sizeof(*s->native_rgba));
        return SDL_FillRect(s->filtered, NULL, SDL_MapRGBA(s->filtered->format, 0, 0, 0, 255)) == 0;
    }
    bool changed = resized;
    for (unsigned y = 0; y < height; y++) {
        uint32_t *dst = s->native_rgba + y * width;
        uint32_t src = address + y * pitch * bytes;
        for (unsigned x = 0; x < width; x++, src += bytes) {
            Color c;
            if (s->view == FULL_RENDERING)
                c = bytes == 2 ? rgba16(recomp_ram_load16(s->guest_ram, src), false)
                               : rgba32(recomp_ram_load32(s->guest_ram, src));
            else
                c = geometry_color(s, src, x, y, width, height, pitch, bytes);
            /* VI scanout is opaque. Guest coverage bits do not describe display edges. */
            c.c[3] = 255;
            uint32_t pixel;
            memcpy(&pixel, c.c, sizeof(pixel));
            if (!changed && dst[x] != pixel)
                changed = true;
            dst[x] = pixel;
        }
    }
    if (changed) {
        if (s->filter.thread && !resized)
            software_worker_submit(&s->filter);
        else {
            filter_frame(s);
            swap_filtered(s);
        }
    }
    return true;
}

static bool present(void *opaque) {
    SoftwareBackend *s = opaque;
    SDL_Surface *window = SDL_GetWindowSurface(s->window);
    if (!window || !scanout(s))
        s->fail("Software RDP scanout failed", s->vi.origin);
    int w = window->w, h = window->h;
    if ((int64_t)w * 3 > (int64_t)h * 4)
        w = h * 4 / 3;
    else
        h = w * 3 / 4;
    SDL_Rect dst = {(window->w - w) / 2, (window->h - h) / 2, w, h};
    if (SDL_FillRect(window, NULL, 0) || SDL_BlitScaled(s->filtered, NULL, window, &dst) ||
        SDL_UpdateWindowSurface(s->window))
        s->fail("Software RDP window update failed", s->vi.origin);
    return false;
}

static bool capture(void *opaque, const char *path) {
    SDL_Surface *filtered = ((SoftwareBackend *)opaque)->filtered;
    if (!filtered)
        return false;
    SDL_Surface *rgb = SDL_ConvertSurfaceFormat(filtered, SDL_PIXELFORMAT_RGB24, 0);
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

static RecompInputEvent view_event(void *opaque, const SDL_Event *event) {
    if (event->type != SDL_KEYDOWN || event->key.keysym.scancode != SDL_SCANCODE_F6)
        return RECOMP_INPUT_CONTINUE;
    if (!event->key.repeat) {
        SoftwareBackend *s = opaque;
        static const char *const names[] = {"full rendering", "colored wireframe", "colored polygons"};
        s->view = (SoftwareView)((s->view + 1) % (sizeof(names) / sizeof(names[0])));
        fprintf(stderr, "Software RDP: %s\n", names[s->view]);
    }
    return RECOMP_INPUT_CONSUMED;
}

static bool input(void *opaque, RecompPad *pad) {
    SoftwareBackend *s = opaque;
    if (!recomp_sdl_input_events(s->controls, view_event, s))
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
    /* Debug views read the rasterizer's primitive IDs, which become stable at collection. */
    return ((SoftwareBackend *)opaque)->view == FULL_RENDERING;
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
                                           .rumble_output = rumble_output,
                                           .can_present_pending = can_present_pending};
    return &plugin;
}
