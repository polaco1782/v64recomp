#include "renderer.h"
#include "frame_interpolation.h"
#include "rdp_commands.h"
#include "rdp_plugin.h"
#ifndef __EMSCRIPTEN__
#include "gles2/plugin_host.h"
#include <SDL.h>
#ifdef _WIN32
#include <windows.h>
#include <commctrl.h>
#ifdef _MSC_VER
#pragma comment(linker,                                                                                                \
                "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' "                         \
                "version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")
#endif
#endif
#endif
#include "game.h"
#include "runtime_debug.h"
#include "timing.h"
#include "rsp.h"
#include "hash.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef enum { MODE_UNKNOWN, MODE_LLE, MODE_HLE } GraphicsMode;

struct RecompRenderer {
    Runtime *rt;
    const RecompRdpPlugin *rdp;
    void *gpu;
    uint64_t graphics_tasks;
    const RecompGraphicsMicrocode *microcodes;
    size_t microcode_count;
    RecompRdpInputConfig input_config;
    RecompRspState rsp;
    RecompRspState *presentation_rsp;
    Fast3DHistory *history;
    bool shared_interpolation, previous_complete, partial_frame;
    bool split_interpolation;
    struct {
        uint32_t *words;
        size_t count, capacity;
        unsigned pass, previous_passes;
        bool parsed, compatible, moved;
    } split;
    uint64_t frame_serial;

    struct {
        uint64_t serial;
        uint32_t address;
        bool midpoint;
    } frames[RECOMP_RDP_FRAME_SLOTS];

    RecompFrameCadence cadence;
    RecompTask pending;
    bool registered;
    bool raw_vi;
    size_t title_length;
    GraphicsMode graphics_mode;
    char window_title[];
};

static int presentation_fps;

void recomp_renderer_enable_interpolation(bool enabled) {
    presentation_fps = enabled ? 60 : 30;
}

static bool rumble_enabled = true;
static void (*f4_pressed)(void);

void recomp_renderer_set_f4_hook(void (*pressed)(void)) {
    f4_pressed = pressed;
}

#ifdef __EMSCRIPTEN__
const RecompRdpPlugin *recomp_rdp_builtin_gles(void);
#else
static bool texture_editor_enabled;
static const RecompRdpPlugin *selected;

static char *sibling_module_path(const char *filename) {
    char *base = SDL_GetBasePath();
    if (!base)
        return NULL;
    size_t bytes = strlen(base) + strlen(filename) + 1;
    char *path = malloc(bytes);
    if (path)
        snprintf(path, bytes, "%s%s", base, filename);
    else
        SDL_OutOfMemory();
    SDL_free(base);
    return path;
}

/* Pin the selected module for the process lifetime. The backend may have
 * installed worker TLS destructors or loaded a graphics driver. Destroy its
 * instances normally, but don't invalidate those code addresses. */
bool recomp_renderer_select(const char *path) {
    if (!strcmp(path, "software"))
        path = "software" RECOMP_MODULE_SUFFIX;

    char *sibling = NULL;
    if (!strchr(path, '/') && !strchr(path, '\\') && !strchr(path, ':')) {
        sibling = sibling_module_path(path);
        if (!sibling) {
            fprintf(stderr, "--rdp: can't locate %s: %s\n", path, SDL_GetError());
            return false;
        }
        path = sibling;
    }
    void *module = SDL_LoadObject(path);
    if (!module)
        fprintf(stderr, "--rdp: %s: %s\n", path, SDL_GetError());
    free(sibling);
    if (!module)
        return false;

    void *symbol = SDL_LoadFunction(module, RECOMP_RDP_ENTRY_V1);
    RecompRdpEntry entry = NULL;
    _Static_assert(sizeof(entry) == sizeof(symbol), "SDL module function pointer layout");
    memcpy(&entry, &symbol, sizeof(entry));
    const RecompRdpPlugin *rdp = entry ? entry() : NULL;
    if (!rdp || rdp->abi != RECOMP_RDP_ABI_V1 || rdp->size < offsetof(RecompRdpPlugin, rumble_output) || !rdp->name ||
        !rdp->create || !rdp->destroy || !rdp->submit || !rdp->ready || !rdp->collect || !rdp->full_sync ||
        !rdp->set_vi || !rdp->present) {
        SDL_UnloadObject(module);
        SDL_SetError("The DLL is not a compatible v64recomp RDP plugin (expected ABI %u).", RECOMP_RDP_ABI_V1);
        fprintf(stderr, "--rdp: %s\n", SDL_GetError());
        return false;
    }
    selected = rdp;
    return true;
}

#ifdef _WIN32
enum { RENDERER_BUTTON_FIRST = 100 };

static const struct {
    const char *module;
    const wchar_t *label;
} windows_renderers[] = {
    {"gles3.dll", L"GLES3 - Default, RSP/LLE, HQ2x, Texture Pack/Editor"},
    {"rt64.dll", L"RT64 - Fast SW HLE but may be incompatible"},
    {"parallel-rdp.dll", L"paraLLEl-RDP - Fast RSP/GPU LLE but may be incompatible"},
    {"software.dll", L"Software - Slow SW RSP/LLE but compatible"},
};

static bool renderer_dll_exists(const char *module) {
    char *path = sibling_module_path(module);
    wchar_t *native = path ? recomp_wide_path(path) : NULL;
    DWORD attributes = native ? GetFileAttributesW(native) : INVALID_FILE_ATTRIBUTES;
    free(native);
    free(path);
    return attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_DIRECTORY);
}

static HRESULT CALLBACK renderer_dialog_created(HWND window, UINT notification, WPARAM wparam, LPARAM lparam,
                                                LONG_PTR data) {
    (void)wparam;
    (void)lparam;
    if (notification == TDN_CREATED) {
        const bool *available = (const bool *)data;
        for (unsigned i = 0; i < SDL_arraysize(windows_renderers); i++)
            SendMessageW(window, TDM_ENABLE_BUTTON, RENDERER_BUTTON_FIRST + i, available[i]);
    }
    return S_OK;
}

int recomp_renderer_choose_windows(void) {
    BOOL checked = presentation_fps != 30;
    for (;;) {
        TASKDIALOG_BUTTON buttons[SDL_arraysize(windows_renderers)];
        bool available[SDL_arraysize(windows_renderers)];
        int default_button = IDCANCEL;
        bool missing = false;
        for (unsigned i = 0; i < SDL_arraysize(windows_renderers); i++) {
            buttons[i] = (TASKDIALOG_BUTTON){RENDERER_BUTTON_FIRST + (int)i, windows_renderers[i].label};
            available[i] = renderer_dll_exists(windows_renderers[i].module);
            missing |= !available[i];
            if (available[i] && default_button == IDCANCEL)
                default_button = buttons[i].nButtonID;
        }
        const TASKDIALOGCONFIG dialog = {
            .cbSize = sizeof(dialog),
            .dwFlags =
                TDF_USE_COMMAND_LINKS | TDF_ALLOW_DIALOG_CANCELLATION | (checked ? TDF_VERIFICATION_FLAG_CHECKED : 0),
            .pszVerificationText = L"60fps mode",
            .dwCommonButtons = TDCBF_CANCEL_BUTTON,
            .pszWindowTitle = L"v64recomp",
            .pszMainInstruction = L"Choose a renderer",
            .cButtons = SDL_arraysize(buttons),
            .pButtons = buttons,
            .nDefaultButton = default_button,
            .pszFooter = missing ? L"Unavailable renderers need their DLLs beside the executable." : NULL,
            .pfCallback = renderer_dialog_created,
            .lpCallbackData = (LONG_PTR)available,
        };
        int choice;
        HRESULT result = TaskDialogIndirect(&dialog, &choice, NULL, &checked);
        if (FAILED(result)) {
            fprintf(stderr, "Could not open renderer selection (0x%08lx)\n", (unsigned long)result);
            MessageBoxW(NULL, L"Could not open the renderer selection dialog.", L"v64recomp", MB_OK | MB_ICONERROR);
            return -1;
        }
        if (choice == IDCANCEL)
            return 1;
        unsigned index = (unsigned)choice - RENDERER_BUTTON_FIRST;
        if (index >= SDL_arraysize(windows_renderers) || !available[index])
            return 1;
        if (recomp_renderer_select(windows_renderers[index].module)) {
            recomp_renderer_enable_interpolation(checked != FALSE);
            return 0;
        }
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Could not load renderer", SDL_GetError(), NULL);
    }
}
#endif

#define GLES_SLOT(ret, name, proto, args) .name = name,
#define GLES_VOID_SLOT(name, proto, args) GLES_SLOT(void, name, proto, args)
static const RecompGlesHost gles_host = {.size = sizeof(gles_host),
                                         .runtime_size = sizeof(Runtime),
                                         .fail = recomp_fail,
                                         RECOMP_GLES_HOST_RET(GLES_SLOT) RECOMP_GLES_HOST_VOID(GLES_VOID_SLOT)};
#undef GLES_SLOT
#undef GLES_VOID_SLOT

void recomp_renderer_enable_texture_editor(bool enabled) {
    texture_editor_enabled = enabled;
}
#endif

static const RecompRdpPlugin *selected_rdp(void) {
#ifdef __EMSCRIPTEN__
    return recomp_rdp_builtin_gles();
#else
    return selected;
#endif
}

uint64_t recomp_renderer_paused_ns(void) {
    const RecompRdpPlugin *rdp = selected_rdp();
    return rdp && rdp->editor_paused_ns ? rdp->editor_paused_ns() : 0;
}

void recomp_renderer_set_level_reflections(RecompRenderer *s, RecompReflectionSource source) {
    if (s->rdp->set_level_reflections)
        s->rdp->set_level_reflections(s->gpu, source);
}

void recomp_renderer_set_torch_source(RecompRenderer *s, RecompTorchSource source) {
    if (s->rdp->set_torch_source)
        s->rdp->set_torch_source(s->gpu, source);
}

static bool authenticate(Runtime *rt, uint32_t physical, uint32_t bytes, const char *expected) {
    if (!bytes || bytes > 8192 || strlen(expected) != 64 || physical >= rt->rdram_size ||
        bytes > rt->rdram_size - physical)
        return false;
    uint8_t data[8192], digest[32];
    recomp_copy_from_physical(rt, data, physical, bytes);
    if (!recomp_sha256(data, bytes, digest))
        return false;
    char hex[65];
    for (unsigned i = 0; i < 32; i++)
        snprintf(hex + i * 2, 3, "%02x", digest[i]);
    return !strcmp(hex, expected);
}

static bool submit_dp_buffer(void *opaque, uint32_t physical, uint32_t bytes);
static bool submit_dp_words(void *opaque, const uint32_t *words, size_t count);

/* Older v1 modules can end before an optional callback. */
#define HAS_RDP_CALLBACK(rdp, member)                                                                                  \
    ((rdp)->size >= offsetof(RecompRdpPlugin, member) + sizeof((rdp)->member) && (rdp)->member)

RecompRenderer *recomp_renderer_create_named(Runtime *rt, const char *data_path, const char *title) {
    const RecompRdpPlugin *rdp = selected_rdp();
#ifndef __EMSCRIPTEN__
    if (!rdp) {
        if (!recomp_renderer_select("gles3" RECOMP_MODULE_SUFFIX))
            return NULL;
        rdp = selected;
    }
#endif
    size_t title_length = strlen(rdp->name);
    if (title && *title)
        title_length += strlen(title) + 3; /* space and brackets */
    RecompRenderer *s = calloc(1, sizeof(*s) + title_length + sizeof(" HLE"));
    if (!s)
        return NULL;
    s->rt = rt;
    s->rdp = rdp;
    s->title_length = title_length;
    if (title && *title)
        snprintf(s->window_title, title_length + 1, "%s [%s]", title, rdp->name);
    else
        memcpy(s->window_title, rdp->name, title_length + 1);
    if (!HAS_RDP_CALLBACK(rdp, submit_display_list)) {
        s->graphics_mode = MODE_LLE;
        memcpy(s->window_title + title_length, " LLE", sizeof(" LLE"));
    }
    bool native_rate = presentation_fps == 30;
    if (!presentation_fps && !strcmp(rdp->name, "GLES3")) {
        const char *fps = getenv("RECOMP_GLES2_FPS");
        native_rate = fps && (!strcmp(fps, "30") || !strcmp(fps, "native"));
        if (fps && *fps && !native_rate && strcmp(fps, "60"))
            recomp_fail("RECOMP_GLES2_FPS accepts native, 30 or 60", 0);
    }
    s->shared_interpolation = !native_rate && HAS_RDP_CALLBACK(rdp, set_midpoint);
    const RecompRdpCreateInfo config = {
        .native_frame_rate = native_rate,
        .size = sizeof(config),
        .rdram = rt->rdram,
        .rdram_size = rt->rdram_size,
        .title = s->window_title,
        .f4_pressed = f4_pressed,
        .toggle_rumble = rumble_enabled ? recomp_input_toggle_rumble : NULL,
        .data_path = data_path,
        .fail = recomp_fail,
        .runtime = rt,
        .rom_header = rt->rom,
        .rom_header_size = rt->rom_size < 64 ? rt->rom_size : 64,
#ifndef __EMSCRIPTEN__
        .texture_editor = texture_editor_enabled,
        .gles_host = &gles_host,
        .texture_pack = getenv("RECOMP_TEXTURE_PACK"),
#ifdef RECOMP_DEBUG
        .log_texture_loads = true,
#endif
#endif
    };
    s->gpu = s->rdp->create(&config);
    if (!s->gpu) {
        fprintf(stderr, "Could not initialize %s RDP backend\n", s->rdp->name);
        free(s);
        return NULL;
    }
    rt->submit_dp_buffer = submit_dp_buffer;
    rt->submit_dp_words = submit_dp_words;
    rt->dp_renderer = s;
    fprintf(stderr, "RDP backend: %s\n", s->rdp->name);
    recomp_gles2_configure_game(s);
    return s;
}

const char *recomp_renderer_name(const RecompRenderer *s) {
    return s->rdp->name;
}

void recomp_renderer_set_graphics_microcodes(RecompRenderer *s, const RecompGraphicsMicrocode *microcodes,
                                             size_t count) {
    if (s->graphics_tasks || !microcodes || !count || count > 32)
        recomp_fail("invalid graphics microcode profile", 0);
    for (size_t i = 0; i < count; i++) {
        const RecompGraphicsMicrocode *m = &microcodes[i];
        if (!m->name || !m->rsp || !m->code_size || m->code_size > 8192 || !m->data_size || m->data_size > 8192 ||
            !m->data_fingerprint_size || m->data_fingerprint_size > m->data_size || !m->code_sha256 ||
            !m->data_sha256 || strlen(m->code_sha256) != 64 || strlen(m->data_sha256) != 64)
            recomp_fail("invalid graphics microcode identity", (uint32_t)i);
    }
    s->microcodes = microcodes;
    s->microcode_count = count;
}

void recomp_renderer_enable_split_interpolation(RecompRenderer *s) {
    s->split_interpolation = true;
}

static const RecompGraphicsMicrocode *identify(RecompRenderer *s, uint32_t code, uint32_t data, uint32_t code_size,
                                               uint32_t data_size) {
    for (size_t i = 0; i < s->microcode_count; i++) {
        const RecompGraphicsMicrocode *m = &s->microcodes[i];
        if (code_size == m->code_size && (!data_size || data_size == m->data_size) &&
            authenticate(s->rt, code, m->code_size, m->code_sha256) &&
            authenticate(s->rt, data, m->data_fingerprint_size, m->data_sha256))
            return m;
    }
    recomp_fail("graphics RSP microcode is not in the game's verified profile", code);
}

static void finish_draw(Runtime *rt, void *opaque) {
    RecompRenderer *s = opaque;
    uint64_t elapsed, cpu;
    s->rdp->collect(s->gpu, &elapsed, &cpu);
    recomp_timing_add(rt, RECOMP_TIMING_GRAPHICS, elapsed, 1);
    if (cpu)
        recomp_timing_add(rt, RECOMP_TIMING_GRAPHICS_CPU, cpu, 1);
    if (s->rdp->full_sync(s->gpu)) {
        if (!recomp_task_complete(rt, s->pending.token, RECOMP_DP_DONE))
            recomp_fail("invalid native RDP completion", s->pending.guest_address);
    } else {
        if (!recomp_task_finish_without_dp(rt, s->pending.token))
            recomp_fail("invalid native RDP task without DP sync", s->pending.guest_address);
    }
    s->pending.token = 0;
}

static void render_service(Runtime *rt, void *opaque, bool wait) {
    RecompRenderer *s = opaque;
    if (s->pending.token && s->rdp->ready(s->gpu, wait))
        recomp_on_host(rt, finish_draw, s);
}

static void wait_draw(RecompRenderer *s) {
    if (s->pending.token)
        render_service(s->rt, s, true);
}

static void update_graphics_mode(RecompRenderer *s, GraphicsMode mode) {
    if (s->graphics_mode == mode)
        return;
    s->graphics_mode = mode;
    memcpy(s->window_title + s->title_length, mode == MODE_HLE ? " HLE" : " LLE", sizeof(" HLE"));
    if (HAS_RDP_CALLBACK(s->rdp, set_window_title))
        s->rdp->set_window_title(s->gpu, s->window_title);
}

static void service_display(RecompRenderer *s) {
    if (s->pending.token) {
        bool concurrent = HAS_RDP_CALLBACK(s->rdp, can_present_pending) && s->rdp->can_present_pending(s->gpu);
        render_service(s->rt, s, !concurrent);
    }
}

void recomp_renderer_set_rdp_half_hook(RecompRenderer *s, RecompRdpHalfHook hook) {
    if (HAS_RDP_CALLBACK(s->rdp, set_rdp_half_hook))
        s->rdp->set_rdp_half_hook(s->gpu, hook);
}

typedef struct PresentationTask {
    RecompRenderer *renderer;
    const RecompTask *task;
} PresentationTask;

static const uint32_t *replay_presentation_task(void *context, uint8_t *ram, size_t *count) {
    const PresentationTask *t = context;
    RecompRenderer *s = t->renderer;
    if (!s->presentation_rsp) {
        s->presentation_rsp = malloc(sizeof(*s->presentation_rsp));
        if (!s->presentation_rsp)
            recomp_fail("presentation RSP allocation failed", 0);
        recomp_rsp_init(s->presentation_rsp, ram, s->rt->rdram_size, s->rsp.program);
    }
    RecompRspState *p = s->presentation_rsp;
    p->ram = ram;
    p->program = s->rsp.program;
    if (!recomp_rsp_start(p, t->task->physical_words))
        return NULL;
    *count = p->rdp_count;
    return p->rdp;
}

static void clear_midpoint_cache(RecompRenderer *s) {
    memset(s->frames, 0, sizeof(s->frames));
    s->cadence = (RecompFrameCadence){0};
    s->previous_complete = false;
    s->partial_frame = false;
    s->split.pass = s->split.previous_passes = 0;
    s->split.count = 0;
}

static void cache_midpoint(RecompRenderer *s, RecompRdpMidpoint *frame) {
    uint64_t serial = ++s->frame_serial;
    frame->slot = (unsigned)(serial % RECOMP_RDP_FRAME_SLOTS);
    if (frame->address == UINT32_MAX) {
        clear_midpoint_cache(s);
        frame->words = NULL;
        frame->count = 0;
    } else {
        s->frames[frame->slot].serial = serial;
        s->frames[frame->slot].address = frame->address;
        s->frames[frame->slot].midpoint = frame->words != NULL;
    }
}

static void submit_midpoint(RecompRenderer *s, RecompRdpMidpoint *frame) {
    const uint32_t *words = s->rsp.rdp;
    size_t count = s->rsp.rdp_count;
    bool full_sync = count >= 2 && rdp_opcode(words[count - 2]) == RDP_CMD_FULL_SYNC;
    bool whole_frame = !s->partial_frame && full_sync;
    frame->address = whole_frame ? recomp_frame_color_target(words, count) : UINT32_MAX;
    if (frame->words && (!whole_frame || !recomp_midpoint_draw_state(words, count, frame->words, frame->count))) {
        frame->words = NULL;
        frame->count = 0;
    }
    if (HAS_RDP_CALLBACK(s->rdp, present_midpoint))
        cache_midpoint(s, frame);
    s->rdp->set_midpoint(s->gpu, frame);
    s->previous_complete = whole_frame && frame->matrix_task;
    s->partial_frame = !full_sync;
}

static bool append_split_commands(RecompRenderer *s, const uint32_t *words, size_t count) {
    if (count > 4 * 1024 * 1024 - s->split.count)
        return false;
    size_t end = s->split.count + count;
    if (end > s->split.capacity) {
        size_t capacity = s->split.capacity ? s->split.capacity * 2 : 4096;
        while (capacity < end)
            capacity *= 2;
        uint32_t *buffer = realloc(s->split.words, capacity * sizeof(*buffer));
        if (!buffer)
            recomp_fail("split frame RDP command allocation failed", 0);
        s->split.words = buffer;
        s->split.capacity = capacity;
    }
    if (count)
        memcpy(s->split.words + s->split.count, words, count * sizeof(*words));
    s->split.count = end;
    return true;
}

static void submit_split_midpoint(RecompRenderer *s, RecompRdpMidpoint *frame, bool compatible) {
    const uint32_t *native = s->rsp.rdp;
    size_t count = s->rsp.rdp_count;
    bool end = count >= 2 && rdp_opcode(native[count - 2]) == RDP_CMD_FULL_SYNC;
    bool cached = HAS_RDP_CALLBACK(s->rdp, present_midpoint);
    if (!s->split.pass) {
        s->split.parsed = s->split.compatible = true;
        s->split.moved = false;
        s->split.count = 0;
    }
    if (s->split.pass <= RECOMP_MAX_FRAME_TASKS)
        s->split.pass++;
    s->split.parsed &= frame->matrix_task;
    s->split.compatible &= compatible;
    if (s->split.compatible && frame->words) {
        s->split.compatible = recomp_midpoint_same_state(native, count, frame->words, frame->count);
        s->split.moved |= count != frame->count || (count && memcmp(native, frame->words, count * sizeof(*native)));
    }
    if (cached) {
        const uint32_t *words = s->split.compatible && frame->words ? frame->words : native;
        size_t n = words == native ? count : frame->count;
        if (s->split.pass <= RECOMP_MAX_FRAME_TASKS && !append_split_commands(s, words, n))
            s->split.pass = RECOMP_MAX_FRAME_TASKS + 1;
        if (!end)
            return;
        frame->address = s->split.pass <= RECOMP_MAX_FRAME_TASKS && s->split.count &&
                                 rdp_opcode(s->split.words[0]) == RDP_CMD_SET_COLOR_IMAGE
                             ? recomp_frame_color_target(s->split.words, s->split.count)
                             : UINT32_MAX;
        frame->words = s->split.compatible && s->split.moved ? s->split.words : NULL;
        frame->count = frame->words ? s->split.count : 0;
        cache_midpoint(s, frame);
    } else {
        /* GLES shares draw state with the native pass. Provide its matching
         * triangles even when only a different pass moved. */
        if (!s->split.compatible || (end && !s->split.moved)) {
            frame->words = NULL;
            frame->count = 0;
        } else if (!frame->words) {
            frame->words = native;
            frame->count = count;
        }
        frame->matrix_task = !end || s->split.parsed;
    }
    s->rdp->set_midpoint(s->gpu, frame);
    if (end) {
        s->split.previous_passes = s->split.parsed ? s->split.pass : 0;
        s->split.pass = 0;
    }
}

bool recomp_renderer_submit(RecompRenderer *s, const RecompTask *task) {
    if (task->resumed || task->words[0] != 1)
        recomp_fail("unsupported RSP graphics task", task->guest_address);
    /* Some SDK task builders leave ucode_size zero; the boot loader still
     * transfers the standard 4 KiB IMEM span. Authenticate that entire span. */
    uint32_t code_size = task->words[5] ? task->words[5] : 0x1000;
    const uint32_t *words = task->physical_words;
    const RecompGraphicsMicrocode *microcode = identify(s, words[4], words[6], code_size, words[7]);
    wait_draw(s);
    if (!s->registered) {
        if (!recomp_task_service_add(s->rt, render_service, s))
            recomp_fail("RDP render service initialization failed", task->guest_address);
        s->registered = true;
    }
    s->raw_vi = false;
    s->graphics_tasks++;
    if (!HAS_RDP_CALLBACK(s->rdp, submit_display_list) || recomp_task_requires_rsp_execution(s->rt) ||
        !recomp_rsp_task_boot_matches(s->rt, microcode->rsp, task) ||
        !s->rdp->submit_display_list(s->gpu, microcode, words[4], words[6], words[12], words[13])) {
        if (!s->rsp.program)
            recomp_rsp_init(&s->rsp, s->rt->rdram, s->rt->rdram_size, microcode->rsp);
        else
            s->rsp.program = microcode->rsp;
        RecompRdpMidpoint frame = {0};
        bool compatible = false;
        if (s->shared_interpolation) {
            PresentationTask presentation = {s, task};
            unsigned previous = s->previous_complete;
            if (s->split_interpolation)
                previous = !s->split.pass || s->split.compatible ? s->split.previous_passes : 0;
            frame = recomp_prepare_midpoint(&s->history, s->rt, previous, microcode, words, replay_presentation_task,
                                            &presentation, s->split.pass, &compatible);
        } else if (presentation_fps != 30 && HAS_RDP_CALLBACK(s->rdp, prepare_rsp_interpolation)) {
            PresentationTask presentation = {s, task};
            s->rdp->prepare_rsp_interpolation(s->gpu, microcode, words, replay_presentation_task, &presentation);
        }
        if (!recomp_rsp_run_task(s->rt, &s->rsp, task)) {
            fprintf(stderr, "RSP pc=%03x instruction=%08x after %llu instructions\n", s->rsp.instruction_pc,
                    s->rsp.error_word, (unsigned long long)s->rsp.instructions);
            recomp_fail(s->rsp.error, s->rsp.error_address);
        }
        RECOMP_STAT_ADD(s->rt, rsp_instructions, s->rsp.instructions);
        RECOMP_STAT_ADD(s->rt, rdp_words, s->rsp.rdp_count);
        if (s->shared_interpolation && s->split_interpolation)
            submit_split_midpoint(s, &frame, compatible);
        else if (s->shared_interpolation)
            submit_midpoint(s, &frame);
        s->rdp->submit(s->gpu, s->rsp.rdp, s->rsp.rdp_count, false);
        update_graphics_mode(s, MODE_LLE);
#ifdef RECOMP_DEBUG
        if (s->graphics_tasks < 4 || !(s->graphics_tasks & 255))
            fprintf(stderr, "RSP native task=%llu instructions=%llu RDP words=%zu DMA ranges=%zu\n",
                    (unsigned long long)task->token, (unsigned long long)s->rsp.instructions, s->rsp.rdp_count,
                    s->rsp.write_count);
#endif
    } else {
        clear_midpoint_cache(s);
        update_graphics_mode(s, MODE_HLE);
        recomp_task_rsp_break_done(s->rt, task->token);
    }
    s->pending = *task;
    if (!recomp_task_complete(s->rt, task->token, RECOMP_SP_DONE))
        recomp_fail("invalid native RSP completion", task->guest_address);
    return true;
}

bool recomp_renderer_present(RecompRenderer *s) {
    service_display(s);
    uint64_t start = recomp_game_monotonic();
    bool midpoint = false;
    if (!s->raw_vi) {
        RecompViState vi = recomp_vi_state(s->rt);
        RecompViRegisters registers;
        bool programmed = recomp_vi_registers(s->rt, &registers);
        /* The SDK keeps the pixel format while blacking out H_START. A game
         * can have a placeholder framebuffer until scanout actually begins. */
        bool scanning = programmed && !vi.black && (registers.status & 3) >= 2 &&
                        (registers.h_start & 0x3ff) > ((registers.h_start >> 16) & 0x3ff) &&
                        (registers.v_start & 0x3ff) > ((registers.v_start >> 16) & 0x3ff);
        uint32_t base = scanning && vi.framebuffer ? recomp_ram_address(s->rt, vi.framebuffer, 1) : 0;
        s->rdp->set_vi(s->gpu, programmed ? &registers : NULL, base);
        if (s->shared_interpolation && HAS_RDP_CALLBACK(s->rdp, present_midpoint)) {
            uint64_t serial = 0;
            unsigned slot = 0;
            for (unsigned i = 0; scanning && i < RECOMP_RDP_FRAME_SLOTS; ++i)
                if (s->frames[i].address == base && s->frames[i].serial > serial) {
                    serial = s->frames[i].serial;
                    slot = i;
                }
            if (recomp_frame_midpoint_tick(&s->cadence, serial) && s->frames[slot].midpoint)
                midpoint = s->rdp->present_midpoint(s->gpu, slot);
        }
    }
    if (midpoint || s->rdp->present(s->gpu))
        recomp_timing_add(s->rt, RECOMP_TIMING_INTERPOLATED, 0, 1);
    uint64_t now = recomp_game_monotonic();
    recomp_timing_add(s->rt, RECOMP_TIMING_PRESENT, now - start, 1);
    recomp_timing_add(s->rt, RECOMP_TIMING_DISPLAY, 0, 1);
#ifdef RECOMP_DEBUG
    recomp_debug_present(s->rt);
#endif
    return true;
}

bool recomp_renderer_input(RecompRenderer *s, RecompPad *pad) {
    service_display(s);
    if (s->rdp->input) {
        if (!s->rdp->input(s->gpu, pad))
            return false;
    } else {
        *pad = (RecompPad){0};
    }
    if (HAS_RDP_CALLBACK(s->rdp, rumble_output)) {
        RecompRumbleOutput output = rumble_enabled ? s->rdp->rumble_output(s->gpu) : (RecompRumbleOutput){0};
        recomp_input_set_rumble(s->rt, 0, &output);
    }
    return true;
}

void recomp_renderer_enable_rumble(bool enabled) {
    rumble_enabled = enabled;
}

bool recomp_renderer_capture(RecompRenderer *s, const char *path) {
    wait_draw(s);
    return s->rdp->capture && s->rdp->capture(s->gpu, path);
}

void recomp_renderer_destroy(RecompRenderer *s) {
    if (s) {
        wait_draw(s);
        if (s->rt->dp_renderer == s) {
            s->rt->submit_dp_buffer = NULL;
            s->rt->submit_dp_words = NULL;
            s->rt->dp_renderer = NULL;
        }
        if (s->registered)
            recomp_task_service_remove(s->rt, s);
        if (HAS_RDP_CALLBACK(s->rdp, rumble_output))
            recomp_input_set_rumble(s->rt, 0, NULL);
        recomp_destroy_midpoint_history(s->history);
        free(s->split.words);
        recomp_rsp_destroy(&s->rsp);
        if (s->presentation_rsp) {
            recomp_rsp_destroy(s->presentation_rsp);
            free(s->presentation_rsp);
        }
        s->rdp->destroy(s->gpu);
        free(s);
    }
}

void recomp_renderer_set_ram_scanout(RecompRenderer *s) {
    wait_draw(s);
    clear_midpoint_cache(s);
    if (HAS_RDP_CALLBACK(s->rdp, present_midpoint))
        s->shared_interpolation = false; /* CPU writes can change the cached color image between VI ticks. */
    if (s->rdp->set_ram_scanout)
        s->rdp->set_ram_scanout(s->gpu);
}

void recomp_renderer_set_framebuffer_sizes(RecompRenderer *s, const RecompFramebufferSize *sizes, size_t count) {
    wait_draw(s);
    if (s->rdp->set_framebuffer_sizes)
        s->rdp->set_framebuffer_sizes(s->gpu, sizes, count);
}

static bool execute_dp_words(RecompRenderer *s, const uint32_t *words, size_t count) {
    clear_midpoint_cache(s);
    RECOMP_STAT_ADD(s->rt, raw_dp_buffers, 1);
    RECOMP_STAT_ADD(s->rt, rdp_words, count);
    s->rdp->submit(s->gpu, words, count, true);
    if (count)
        update_graphics_mode(s, MODE_LLE);
    /* The caller consumes FULLSYNC and the color image on return. */
    uint64_t elapsed, cpu;
    s->rdp->collect(s->gpu, &elapsed, &cpu);
    recomp_timing_add(s->rt, RECOMP_TIMING_GRAPHICS, elapsed, 1);
    if (cpu)
        recomp_timing_add(s->rt, RECOMP_TIMING_GRAPHICS_CPU, cpu, 1);
    s->graphics_tasks++;
    return s->rdp->full_sync(s->gpu);
}

static bool submit_dp_words(void *opaque, const uint32_t *words, size_t count) {
    RecompRenderer *s = opaque;
    wait_draw(s);
    return execute_dp_words(s, words, count);
}

static bool submit_dp_buffer(void *opaque, uint32_t physical, uint32_t bytes) {
    RecompRenderer *s = opaque;
    wait_draw(s);
    if ((physical | bytes) & 7)
        recomp_fail("unaligned RDP command buffer", physical);
    size_t count = bytes / 4;
    uint32_t *words = count ? malloc(count * sizeof(*words)) : NULL;
    if (count && !words)
        recomp_fail("raw RDP command allocation failed", physical);
    if (count) {
        recomp_physical_address(s->rt, physical, bytes);
#if RECOMP_LITTLE_ENDIAN_HOST
        memcpy(words, s->rt->rdram + physical, bytes);
#else
        for (size_t i = 0; i < count; i++)
            words[i] = recomp_ram_load32(s->rt->rdram, physical + (uint32_t)i * 4);
#endif
    }
    bool full_sync = execute_dp_words(s, words, count);
    free(words);
    return full_sync;
}

bool recomp_renderer_submit_rdp(RecompRenderer *s, uint32_t start, uint32_t end, const RecompViRegisters *vi,
                                uint32_t framebuffer) {
    if (!vi || (start | end) & 7 || end < start || (vi->status & 3) < 2 || !vi->width)
        recomp_fail("invalid raw RDP submission", start);
    uint32_t bytes = end - start;
    bool full_sync = submit_dp_buffer(s, recomp_ram_address(s->rt, start, bytes), bytes);
    recomp_renderer_set_raw_vi(s, vi, framebuffer);
    return full_sync;
}

void recomp_renderer_set_raw_vi(RecompRenderer *s, const RecompViRegisters *vi, uint32_t framebuffer) {
    service_display(s);
    clear_midpoint_cache(s);
    s->rdp->set_vi(s->gpu, vi, recomp_ram_address(s->rt, framebuffer, 1));
    s->raw_vi = true;
}

void recomp_renderer_mouse_mode(RecompRenderer *s, bool enabled, bool gameplay) {
    service_display(s);
    s->input_config.mouse_enabled = enabled;
    s->input_config.mouse_gameplay = gameplay;
    if (s->rdp->set_input_config)
        s->rdp->set_input_config(s->gpu, &s->input_config);
}

RecompMouseFrame recomp_renderer_mouse_frame(RecompRenderer *s) {
    service_display(s);
    return s->rdp->mouse_frame ? s->rdp->mouse_frame(s->gpu) : (RecompMouseFrame){0};
}

void recomp_renderer_separate_mouse_actions(RecompRenderer *s, bool enabled) {
    service_display(s);
    s->input_config.separate_mouse_actions = enabled;
    if (s->rdp->set_input_config)
        s->rdp->set_input_config(s->gpu, &s->input_config);
}

void recomp_renderer_menu_confirm(RecompRenderer *s, uint16_t buttons) {
    service_display(s);
    s->input_config.menu_confirm = buttons;
    if (s->rdp->set_input_config)
        s->rdp->set_input_config(s->gpu, &s->input_config);
}

void recomp_renderer_keyboard_c_buttons(RecompRenderer *s, bool enabled) {
    service_display(s);
    s->input_config.keyboard_c_buttons = enabled;
    if (s->rdp->set_input_config)
        s->rdp->set_input_config(s->gpu, &s->input_config);
}

void recomp_renderer_wasd_stick(RecompRenderer *s, bool enabled) {
    service_display(s);
    s->input_config.wasd_stick = enabled;
    if (s->rdp->set_input_config)
        s->rdp->set_input_config(s->gpu, &s->input_config);
}

void recomp_renderer_gamepad_camera_mode(RecompRenderer *s, bool enabled) {
    service_display(s);
    s->input_config.gamepad_camera = enabled;
    if (s->rdp->set_input_config)
        s->rdp->set_input_config(s->gpu, &s->input_config);
}

RecompCameraStick recomp_renderer_camera_stick(RecompRenderer *s) {
    service_display(s);
    return s->rdp->camera_stick ? s->rdp->camera_stick(s->gpu) : (RecompCameraStick){0};
}

void recomp_renderer_set_fov_hook(RecompRenderer *s, void (*adjust)(int)) {
    service_display(s);
    s->input_config.fov_adjust = adjust;
    if (s->rdp->set_input_config)
        s->rdp->set_input_config(s->gpu, &s->input_config);
}

void recomp_renderer_set_aspect_hook(RecompRenderer *s, bool (*update)(void *, float), void *userdata) {
    service_display(s);
    s->input_config.aspect_update = update;
    s->input_config.aspect_userdata = userdata;
    if (s->rdp->set_input_config)
        s->rdp->set_input_config(s->gpu, &s->input_config);
}
