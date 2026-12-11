#define _GNU_SOURCE
#include "game.h"
#include "game_defaults.h"
#include "generated.h"
#ifdef RECOMP_EMBED_ROM
#include "embedded_rom.h"
#endif
#include "profiler.h"
#include "runtime_debug.h"
#include "timing.h"
#ifdef _WIN32
#include <windows.h>
#include <dbghelp.h>
#else
#include <dlfcn.h>
#include <unistd.h>
#endif
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#if defined(_WIN32) && !defined(RECOMP_DEBUG)
int main(int argc, char **argv);

int WINAPI WinMain(HINSTANCE instance, HINSTANCE previous, LPSTR command_line, int show) {
    (void)instance;
    (void)previous;
    (void)command_line;
    (void)show;
    return main(__argc, __argv);
}
#endif

#ifndef RECOMP_HAS_RSP_PROGRAM
void recomp_gles2_configure_game(RecompRenderer *renderer) {
    (void)renderer;
}
#endif

static const char *crash_dir;
static uint8_t rom_sha1[20];
static bool game_60fps = RECOMP_GAME_60FPS;

bool recomp_game_60fps(void) {
    return game_60fps;
}

#ifdef RECOMP_DEBUG
static RecompGameOptions debug_options;
static FILE *input_script;
static uint64_t presentation;
static uint32_t input_frame, previous_input_frame;
static bool next_input;
static RecompPad replay_pad = {.connected = true}, pending_pad = {.connected = true};

bool recomp_game_replaying(void) {
    return input_script != NULL;
}

static void close_input(void) {
    if (input_script) {
        fclose(input_script);
        input_script = NULL;
    }
}

static void read_input(void) {
    char row[256];
    next_input = false;
    while (fgets(row, sizeof(row), input_script)) {
        char *cursor = row;
        while (*cursor == ' ' || *cursor == '\t' || *cursor == '\r' || *cursor == '\n')
            cursor++;
        if (!*cursor || *cursor == '#')
            continue;
        long long values[4];
        for (unsigned i = 0; i < 4; i++) {
            char *end;
            errno = 0;
            values[i] = strtoll(cursor, &end, 10);
            recomp_game_require(!errno && end != cursor, "invalid controller replay row", previous_input_frame);
            cursor = end;
        }
        while (*cursor == ' ' || *cursor == '\t' || *cursor == '\r' || *cursor == '\n')
            cursor++;
        recomp_game_require(!*cursor && values[0] >= previous_input_frame && values[0] <= UINT32_MAX &&
                                values[1] >= 0 && values[1] <= UINT16_MAX && values[2] >= -128 && values[2] <= 127 &&
                                values[3] >= -128 && values[3] <= 127,
                            "invalid controller replay values", previous_input_frame);
        input_frame = previous_input_frame = (uint32_t)values[0];
        pending_pad = (RecompPad){.connected = true,
                                  .buttons = (uint16_t)values[1],
                                  .stick_x = (int8_t)values[2],
                                  .stick_y = (int8_t)values[3]};
        next_input = true;
        return;
    }
    recomp_game_require(!ferror(input_script), "controller replay read failed", previous_input_frame);
}
#endif

bool recomp_game_input(Runtime *rt, unsigned controller, const RecompPad *pad) {
#ifdef RECOMP_DEBUG
    if (input_script && controller == 0) {
        while (next_input && input_frame <= presentation) {
            replay_pad = pending_pad;
            read_input();
        }
        pad = &replay_pad;
    }
#endif
    return recomp_input_set(rt, controller, pad);
}

bool recomp_game_present(RecompRenderer *renderer) {
    if (!recomp_renderer_present(renderer))
        return false;
#ifdef RECOMP_DEBUG
    presentation++;
    if (debug_options.capture_every && presentation % debug_options.capture_every == 0) {
        char path[4096];
        recomp_game_require(snprintf(path, sizeof(path), "%s/frame-%06" PRIu64 ".ppm", RECOMP_DEBUG_OUTPUT,
                                     presentation) < (int)sizeof(path),
                            "capture path too long", 0);
        recomp_game_require(recomp_renderer_capture(renderer, path), "frame capture failed", 0);
    }
#endif
    return true;
}

RecompAudio *recomp_game_audio_create(Runtime *rt, const RecompAudioConfig *config) {
#ifdef RECOMP_DEBUG
    RecompAudioConfig configured = *config;
    if (debug_options.wav)
        configured.wav_path = debug_options.wav;
    if (debug_options.audio_trace)
        configured.trace_path = debug_options.audio_trace;
    config = &configured;
#endif
    return recomp_audio_create(rt, config);
}

static void directory(const char *path) {
    recomp_game_require(recomp_create_directories(path), "cannot create game directory", 0);
}

int recomp_game_options(int argc, char **argv, RecompGameOptions *o) {
#ifndef __EMSCRIPTEN__
    const char *texture_pack = NULL, *rdp = NULL;
    bool texture_editor = false;
#endif
    const char *profile_directory = NULL;
    unsigned profile_hz = 99, profile_delay = 0, profile_seconds = 0;
    game_60fps = RECOMP_GAME_60FPS;
    const char *fps = NULL;
#if RECOMP_GAME_60FPS
    /* Honor the former launch settings before applying explicit CLI and picker choices. */
#ifdef RECOMP_GAME_FPS_ENV
    fps = getenv(RECOMP_GAME_FPS_ENV);
#endif
    if (!fps || !*fps)
        fps = getenv("RECOMP_GLES2_FPS");
#endif
    *o = (RecompGameOptions){.rom = RECOMP_DEFAULT_ROM,
                             .data = RECOMP_DEFAULT_DATA,
                             .save = RECOMP_DEFAULT_SAVE,
                             .crash_dir = RECOMP_DEFAULT_CRASH};
#ifdef RECOMP_DEBUG
    o->stats_seconds = 15;
#endif
    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (!strcmp(arg, "--help")) {
            printf("usage: %s [--rom FILE] [--data DIR] [--save FILE] [--crash-dir DIR] [--frames N] [--mute] "
                   "\n"
#ifndef __EMSCRIPTEN__
                   "  --rdp LIB              Choose software or a renderer plugin filename\n"
                   "  --texture-pack ZIP     Load a Rice/GLideN64 PNG archive\n"
                   "  --texture-editor       Enable the F8 texture editor\n"
#endif
#if RECOMP_GAME_60FPS
                   "  --60fps                Use the game's 60 FPS patch (default)\n"
                   "  --native-fps           Use the original game timing\n"
#endif
                   "  --torch-shadows        Enable torch lighting and shadows (Shift+F2 toggles shadows)\n"
                   "  --torch-lights         Light surfaces near Zelda and Quake torches (F2 toggles the effect)\n"
#ifdef RECOMP_LEVEL_REFLECTIONS
                   "  --rt-reflections       Ray trace reflections against the loaded level geometry\n"
#endif
                   "  --ssao                 Test screen-space ambient occlusion (F3 toggles the effect)\n"
                   "  --ssr                  Test screen-space reflections (F9 toggles the effect)\n"
                   "  --profile DIR          CPU totals, hot functions and call stacks in a new directory\n"
                   "  --profile-hz N         CPU samples per second per busy thread (default 99, max 1000)\n"
                   "  --profile-delay N      Wait N seconds before profiling (default 0)\n"
                   "  --profile-seconds N    Stop profiling after N seconds; 0 = until exit (default)\n",
                   argv[0]);
#ifdef RECOMP_DEBUG
            puts(
                "Debug: --trace-calls --trace-edges FILE --input FILE --wav FILE --audio-trace FILE --capture-every N\n"
                "  --stats-seconds N      Print statistics every N seconds (default 15, 0 disables)\n"
                "  --stats-every N        Use an interval of N presentations (0 disables)\n"
                "  Input rows: frame buttons stick_x stick_y (decimal, starting at frame 0).\n"
                "  Captures: " RECOMP_DEBUG_OUTPUT "/frame-NNNNNN.ppm");
#endif
            return 1;
        }
        if (!strcmp(arg, "--60fps") || !strcmp(arg, "--interpolate")) {
            if (!RECOMP_GAME_60FPS) {
                fprintf(stderr, "%s has no game-side 60 FPS patch\n", RECOMP_GAME_ID);
                return -1;
            }
            fps = "60";
            continue;
        }
        if (!strcmp(arg, "--native-fps")) {
            fps = "native";
            continue;
        }
        if (!strcmp(arg, "--torch-shadows")) {
            recomp_game_require(!setenv("RECOMP_GLES2_TORCH_SHADOWS", "1", 1), "cannot enable torch shadows", 0);
            continue;
        }
        if (!strcmp(arg, "--torch-lights")) {
            recomp_game_require(!setenv("RECOMP_GLES2_TORCH_LIGHTS", "1", 1), "cannot enable torch lights", 0);
            continue;
        }
#ifdef RECOMP_LEVEL_REFLECTIONS
        if (!strcmp(arg, "--rt-reflections")) {
            recomp_game_require(!setenv("RECOMP_GLES2_RT_REFLECTIONS", "1", 1), "cannot enable level reflections", 0);
            continue;
        }
#endif
        if (!strcmp(arg, "--ssao")) {
            recomp_game_require(!setenv("RECOMP_GLES2_SSAO", "1", 1), "cannot enable GLES occlusion", 0);
            continue;
        }
        if (!strcmp(arg, "--ssr")) {
            recomp_game_require(!setenv("RECOMP_GLES2_SSR", "1", 1), "cannot enable GLES reflections", 0);
            continue;
        }
        if (!strcmp(arg, "--mute")) {
            o->mute = true;
            continue;
        }
#ifdef RECOMP_DEBUG
        if (!strcmp(arg, "--trace-calls")) {
            o->trace_calls = true;
            continue;
        }
#endif
#ifndef __EMSCRIPTEN__
        if (!strcmp(arg, "--texture-editor")) {
            texture_editor = true;
            continue;
        }
#endif
        if (i + 1 >= argc) {
            fprintf(stderr, "missing value for %s\n", arg);
            return -1;
        }
        const char *value = argv[++i];
        if (!*value) {
            fprintf(stderr, "empty value for %s\n", arg);
            return -1;
        }
        if (!strcmp(arg, "--rom"))
            o->rom = value;
        else if (!strcmp(arg, "--data"))
            o->data = value;
        else if (!strcmp(arg, "--save"))
            o->save = value;
        else if (!strcmp(arg, "--crash-dir"))
            o->crash_dir = value;
#ifdef RECOMP_DEBUG
        else if (!strcmp(arg, "--input"))
            o->input = value;
        else if (!strcmp(arg, "--wav"))
            o->wav = value;
        else if (!strcmp(arg, "--trace-edges"))
            o->edge_trace = value;
        else if (!strcmp(arg, "--audio-trace"))
            o->audio_trace = value;
        else if (!strcmp(arg, "--capture-every") || !strcmp(arg, "--stats-every") || !strcmp(arg, "--stats-seconds")) {
            char *end;
            errno = 0;
            unsigned long n = strtoul(value, &end, 10);
            if (errno || *end || *value < '0' || *value > '9' || n > UINT32_MAX) {
                fprintf(stderr, "invalid interval for %s: %s\n", arg, value);
                return -1;
            }
            if (!strcmp(arg, "--capture-every"))
                o->capture_every = (uint32_t)n;
            else {
                o->stats_every = !strcmp(arg, "--stats-every") ? (uint32_t)n : 0;
                o->stats_seconds = !strcmp(arg, "--stats-seconds") ? (uint32_t)n : 0;
            }
        }
#endif
#ifndef __EMSCRIPTEN__
        else if (!strcmp(arg, "--rdp"))
            rdp = value;
        else if (!strcmp(arg, "--texture-pack")) {
#ifdef _WIN32
            struct _stat64 source;
            wchar_t *path = recomp_wide_path(value);
            bool regular = path && !_wstat64(path, &source) && S_ISREG(source.st_mode);
            free(path);
#else
            struct stat source;
            bool regular = !stat(value, &source) && S_ISREG(source.st_mode);
#endif
            if (!regular) {
                fprintf(stderr, "texture pack must be a ZIP file: %s\n", value);
                return -1;
            }
            texture_pack = value;
        }
#endif
        else if (!strcmp(arg, "--profile"))
            profile_directory = value;
        else if (!strcmp(arg, "--profile-hz") || !strcmp(arg, "--profile-delay") || !strcmp(arg, "--profile-seconds")) {
            char *end;
            errno = 0;
            unsigned long n = strtoul(value, &end, 10);
            if (errno || *end || *value < '0' || *value > '9' || n > 86400 ||
                (!strcmp(arg, "--profile-hz") && (!n || n > 1000))) {
                fprintf(stderr, "invalid value for %s: %s\n", arg, value);
                return -1;
            }
            if (!strcmp(arg, "--profile-hz"))
                profile_hz = (unsigned)n;
            else if (!strcmp(arg, "--profile-delay"))
                profile_delay = (unsigned)n;
            else
                profile_seconds = (unsigned)n;
        } else if (!strcmp(arg, "--frames")) {
            char *end;
            errno = 0;
            unsigned long n = strtoul(value, &end, 10);
            if (errno || *end || *value < '0' || *value > '9' || n > UINT32_MAX) {
                fprintf(stderr, "invalid frame count: %s\n", value);
                return -1;
            }
            o->frames = (uint32_t)n;
        } else {
            fprintf(stderr, "unknown option: %s\n", arg);
            return -1;
        }
    }
    if (fps && *fps) {
        game_60fps = !strcmp(fps, "60");
        if (!game_60fps && strcmp(fps, "native") && strcmp(fps, "30")) {
            fprintf(stderr, "invalid frame rate '%s' (expected native, 30, or 60)\n", fps);
            return -1;
        }
    }
#ifndef __EMSCRIPTEN__
    if (rdp && !recomp_renderer_select(rdp))
        return -1;
#if defined(_WIN32) && !defined(RECOMP_NO_RDP_PICKER)
    if (!rdp && !o->frames) {
        int choice = recomp_renderer_choose_windows(RECOMP_GAME_60FPS ? &game_60fps : NULL);
        if (choice)
            return choice;
    }
#endif
#endif
    directory(o->data);
    directory(o->crash_dir);
    char parent[4096];
    if (strlen(o->save) >= sizeof(parent)) {
        fprintf(stderr, "save path too long\n");
        return -1;
    }
    strcpy(parent, o->save);
    for (char *p = parent; *p; p++)
        if (*p == '\\')
            *p = '/';
    char *slash = strrchr(parent, '/');
    if (slash && slash != parent) {
        *slash = 0;
        directory(parent);
    }
    crash_dir = o->crash_dir;
#ifndef __EMSCRIPTEN__
    recomp_renderer_enable_texture_editor(texture_editor || texture_pack != NULL);
    if (texture_pack)
        recomp_game_require(!setenv("RECOMP_TEXTURE_PACK", texture_pack, 1), "cannot select texture ZIP", 0);
#endif
    if (profile_directory && !recomp_profile_start(profile_directory, profile_hz, profile_delay, profile_seconds))
        return -1;
#ifdef RECOMP_DEBUG
    debug_options = *o;
    recomp_renderer_enable_rumble(!o->input);
    if (o->capture_every)
        directory(RECOMP_DEBUG_OUTPUT);
    if (o->input) {
        input_script = fopen(o->input, "r");
        if (!input_script) {
            fprintf(stderr, "cannot open controller replay: %s\n", o->input);
            return -1;
        }
        atexit(close_input);
        read_input();
    }
#endif
    return 0;
}

void recomp_game_require(bool condition, const char *message, uint32_t address) {
    if (!condition)
        recomp_fail(message, address);
}

uint64_t recomp_game_monotonic(void) {
    return recomp_monotonic_ns() - recomp_renderer_paused_ns();
}

void recomp_game_sleep(uint64_t deadline) {
    deadline += recomp_renderer_paused_ns();
    struct timespec ts = {(time_t)(deadline / 1000000000), (long)(deadline % 1000000000)};
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR) {
    }
}

uint64_t recomp_game_next_deadline(uint64_t previous, uint64_t interval) {
    const uint64_t next = previous + interval;
    const uint64_t now = recomp_game_monotonic();
    return now >= next && now - next >= interval ? now : next;
}

void recomp_game_pace(Runtime *rt, uint64_t deadline) {
    uint64_t now = recomp_game_monotonic();
    if (now >= deadline) {
        /* A slow presentation can consume the entire frame. Give the guest
         * one dispatch, then check a 4 ms deadline between further dispatches.
         * Return as soon as the guest is idle. */
        if (recomp_scheduler_run(rt, 1) == RECOMP_RUN_BUDGET)
            recomp_scheduler_run_until(rt, 255, now + UINT64_C(4000000), recomp_game_monotonic);
        return;
    }
    while (now < deadline) {
        RecompRunResult run = recomp_scheduler_run_until(rt, 32, deadline, recomp_game_monotonic);
        now = recomp_game_monotonic();
        if (now >= deadline)
            break;
        if (run == RECOMP_RUN_BUDGET)
            continue;
        /* Queued task completions and hardware events must wake the guest between
         * display ticks. A full-frame sleep quantizes them to the host's 60 Hz
         * loop and can make the game miss the following retrace. */
        uint64_t wake = deadline - now > UINT64_C(1000000) ? now + UINT64_C(1000000) : deadline;
        /* Preserve games' earlier VI/AI/timer wakeups as well as the service
         * polling limit. Their guest clocks must already follow wall time. */
        uint64_t event = recomp_platform_next_deadline(rt);
        uint64_t timer = recomp_clock_next_deadline(rt);
        if (timer < event)
            event = timer;
        if (event != UINT64_MAX) {
            uint64_t ticks = recomp_count64(rt), hz = recomp_clock_frequency(rt);
            if (event <= ticks)
                continue;
            if (event - ticks < hz) {
                uint64_t ns = ((event - ticks) * UINT64_C(1000000000) + hz - 1) / hz;
                if (ns < wake - now)
                    wake = now + ns;
            }
        }
        uint64_t timing = recomp_timing_begin(rt);
        recomp_game_sleep(wake);
        recomp_timing_end(rt, RECOMP_TIMING_SLEEP, timing);
        now = recomp_game_monotonic();
    }
}

static void quoted(FILE *f, const char *s) {
    fputc('"', f);
    for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; p++) {
        if (*p == '"' || *p == '\\')
            fputc('\\', f);
        if (*p < 32)
            fprintf(f, "\\u%04x", *p);
        else
            fputc(*p, f);
    }
    fputc('"', f);
}

static void failure(const RecompFailureInfo *info, void *opaque) {
    Runtime *rt = opaque;
    char path[4096], ram_path[4096], executable[4096];
    /* Keep earlier failures, including failures from simultaneous sessions. */
    uint64_t stamp = recomp_game_monotonic();
    if (snprintf(path, sizeof(path), "%s/%s-%ld-%" PRIu64 ".json", crash_dir, info->warning ? "warning" : "crash",
                 (long)getpid(), stamp) >= (int)sizeof(path) ||
        snprintf(ram_path, sizeof(ram_path), "%s.rdram.bin", path) >= (int)sizeof(ram_path))
        return;
    FILE *f = fopen(ram_path, "wb");
    bool saved = false;
    if (f) {
        saved = fwrite(rt->rdram, 1, rt->rdram_size, f) == rt->rdram_size;
        saved = fclose(f) == 0 && saved;
    }
    f = fopen(path, "w");
    if (!f) {
        fprintf(stderr, "cannot write crash report: %s\n", path);
        return;
    }
#ifdef _WIN32
    DWORD n = GetModuleFileNameA(NULL, executable, sizeof(executable) - 1);
    executable[n < sizeof(executable) ? n : 0] = 0;
    HANDLE process = GetCurrentProcess();
    bool symbols = SymInitialize(process, NULL, TRUE) != FALSE;
#else
    ssize_t n = readlink("/proc/self/exe", executable, sizeof(executable) - 1);
    executable[n >= 0 ? n : 0] = 0;
#endif
    fputs("{\"format_version\":1,\"executable\":", f);
    quoted(f, executable);
    fputs(",\"game\":{\"name\":", f);
    quoted(f, RECOMP_GAME_ID);
    fputs("},\"rom_sha1\":\"", f);
    for (unsigned i = 0; i < 20; i++)
        fprintf(f, "%02x", rom_sha1[i]);
    fputs("\",\"failure\":{\"message\":", f);
    quoted(f, info->message);
    fprintf(f, ",\"address\":\"0x%08x\",\"requested_bytes\":%zu,\"ram_range\":%s,\"severity\":\"%s\"},\"threads\":[",
            info->address, info->requested_bytes, info->ram_range ? "true" : "false",
            info->warning ? "warning" : "fatal");
    RecompThreadSnapshot threads[64];
    size_t count = recomp_thread_snapshots(rt, threads, 64);
    if (count > 64)
        count = 64;
    for (size_t i = 0; i < count; i++) {
        RecompThreadSnapshot *t = &threads[i];
        fprintf(f,
                "%s{\"object\":\"0x%08x\",\"id\":%d,\"state\":%u,\"priority\":%d,\"current\":%s,\"last_tracked_pc\":"
                "\"0x%08x\","
                "\"hi\":\"0x%016" PRIx64 "\",\"lo\":\"0x%016" PRIx64 "\",\"fcr31\":\"0x%08x\",\"fpu_fr1\":%s,\"gpr\":[",
                i ? "," : "", t->object, t->id, (unsigned)t->state, t->priority, t->current ? "true" : "false",
                t->context.pc, t->context.hi, t->context.lo, t->context.fcr31, t->context.fpu_fr1 ? "true" : "false");
        for (unsigned j = 0; j < 32; j++)
            fprintf(f, "%s\"0x%016" PRIx64 "\"", j ? "," : "", t->context.gpr[j]);
        fputs("],\"fpr\":[", f);
        for (unsigned j = 0; j < 32; j++)
            fprintf(f, "%s\"0x%08x\"", j ? "," : "", t->context.fpr[j]);
        fputs("],\"fpr_high\":[", f);
        for (unsigned j = 0; j < 32; j++)
            fprintf(f, "%s\"0x%08x\"", j ? "," : "", t->context.fpr_high[j]);
        fputs("]}", f);
    }
    fputs("],\"loaded_sections\":[", f);
    for (size_t i = 0; i < rt->section_count; i++)
        fprintf(f, "%s%s", i ? "," : "", rt->section_loaded[i] ? "true" : "false");
    fputs("],\"recent_calls\":[", f);
#ifdef RECOMP_DEBUG
    unsigned first = (rt->recent_call_next + 128 - rt->recent_call_count) % 128;
    for (unsigned i = 0; i < rt->recent_call_count; i++)
        fprintf(f, "%s\"0x%08x\"", i ? "," : "", rt->recent_calls[(first + i) % 128]);
#endif
    fputs("],\"native_stack\":[", f);
    for (size_t i = 0; i < info->native_frame_count; i++) {
#ifdef _WIN32
        DWORD64 address = (DWORD64)(uintptr_t)info->native_frames[i];
        char module[MAX_PATH] = {0};
        HMODULE handle = NULL;
        GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCSTR)(uintptr_t)address, &handle);
        uintptr_t base = (uintptr_t)handle;
        if (handle)
            GetModuleFileNameA(handle, module, sizeof(module));

        union {
            SYMBOL_INFO info;
            char bytes[sizeof(SYMBOL_INFO) + MAX_SYM_NAME];
        } symbol = {0};

        symbol.info.SizeOfStruct = sizeof(SYMBOL_INFO);
        symbol.info.MaxNameLen = MAX_SYM_NAME;
        bool named = symbols && SymFromAddr(process, address, NULL, &symbol.info);
        fprintf(f, "%s{\"address\":\"0x%" PRIxPTR "\",\"module_base\":\"0x%" PRIxPTR "\",\"module\":", i ? "," : "",
                (uintptr_t)address, (uintptr_t)base);
        quoted(f, module);
        fputs(",\"symbol\":", f);
        quoted(f, named ? symbol.info.Name : NULL);
#elif defined(__EMSCRIPTEN__)
        fprintf(f, "%s{\"address\":\"0x%" PRIxPTR "\",\"symbol\":null", i ? "," : "",
                (uintptr_t)info->native_frames[i]);
#else
        Dl_info d = {0};
        (void)dladdr(info->native_frames[i], &d);
        fprintf(f, "%s{\"address\":\"0x%" PRIxPTR "\",\"module_base\":\"0x%" PRIxPTR "\",\"module\":", i ? "," : "",
                (uintptr_t)info->native_frames[i], (uintptr_t)d.dli_fbase);
        quoted(f, d.dli_fname);
        fputs(",\"symbol\":", f);
        quoted(f, d.dli_sname);
#endif
        fputs(",\"source\":", f);
        quoted(f, info->native_sources[i]);
        fputc('}', f);
    }
#ifdef _WIN32
    if (symbols)
        SymCleanup(process);
#endif
    fputs("],\"task_words\":[", f);
    RecompTask task;
    if (recomp_task_snapshot(rt, &task))
        for (unsigned i = 0; i < 16; i++)
            fprintf(f, "%s%u", i ? "," : "", task.words[i]);
    fprintf(f, "],\"rdram\":{\"storage\":\"word-swapped\",\"size\":%zu,\"saved\":%s,\"path\":", rt->rdram_size,
            saved ? "true" : "false");
    quoted(f, ram_path);
    fputs("}}\n", f);
    bool okay = !ferror(f);
    okay = fclose(f) == 0 && okay;
    fprintf(stderr, "%s report %s: %s\n", info->warning ? "Warning" : "Crash", okay ? "written" : "incomplete", path);
#if defined(_WIN32) && !defined(RECOMP_DEBUG)
    if (!info->warning && GetFileType(GetStdHandle(STD_ERROR_HANDLE)) == FILE_TYPE_UNKNOWN) {
        char message[8192];
        snprintf(message, sizeof(message), "%s\n\n%s\n%s", info->message,
                 okay ? "Crash report" : "Incomplete crash report", path);
        wchar_t *text = recomp_wide_path(message);
        MessageBoxW(NULL, text ? text : L"The game stopped unexpectedly.", L"v64recomp", MB_OK | MB_ICONERROR);
        free(text);
    }
#endif
}

uint8_t *recomp_game_rom(Runtime *rt, const RecompGameOptions *o, size_t bytes, const uint8_t sha1[20]) {
#ifdef RECOMP_DEBUG
    recomp_debug_start_stats(rt, o->stats_every, o->stats_seconds);
    recomp_debug_trace_calls = o->trace_calls;
    if (o->edge_trace)
        recomp_debug_open_edges(rt, o->edge_trace, sha1, recomp_trace_layout, recomp_code_regions,
                                recomp_section_count);
#endif
    /* Callers may supply options directly; keep a default crash destination. */
    if (o->crash_dir)
        crash_dir = o->crash_dir;
    if (!crash_dir)
        crash_dir = RECOMP_DEFAULT_CRASH;
    directory(crash_dir);
    if (rt->section_count == recomp_section_count)
        rt->code_regions = recomp_code_regions;
    rt->live_patch_game = RECOMP_GAME_ID;
#if !defined(_WIN32) && !defined(__EMSCRIPTEN__)
    rt->live_patch_dir = RECOMP_DEFAULT_LIVE_PATCH_DIR;
    rt->live_patch_python = RECOMP_DEFAULT_LIVE_PYTHON;
    rt->live_patch_script = RECOMP_DEFAULT_LIVE_SCRIPT;
    rt->live_patch_build_dir = RECOMP_DEFAULT_LIVE_BUILD_DIR;
    const char *live_override = getenv("RECOMP_LIVE_PATCH_DIR");
    if (!live_override || (*live_override && strcmp(live_override, "off")))
        directory(live_override ? live_override : rt->live_patch_dir);
#endif
    memcpy(rom_sha1, sha1, sizeof(rom_sha1));
    recomp_set_failure_handler(failure, rt);
#ifdef RECOMP_EMBED_ROM
    if (!o->rom || !strcmp(o->rom, RECOMP_EMBEDDED_ROM_PATH)) {
        recomp_game_require(bytes == recomp_embedded_rom_size && !memcmp(sha1, recomp_embedded_original_sha1, 20),
                            "embedded ROM source identity mismatch", 0);
        uint8_t *rom = malloc(bytes);
        recomp_game_require(rom != NULL, "cannot allocate embedded ROM", 0);
        memcpy(rom, recomp_embedded_rom, bytes);
        if (memcmp(sha1, recomp_embedded_sha1, 20))
            rt->code_regions = NULL;
        /* Verify the embedded payload against its own digest. The original
         * identity above still binds it to this game's generated native code. */
        recomp_game_require(recomp_rom_attach(rt, rom, bytes, recomp_embedded_sha1), "embedded ROM content mismatch",
                            0);
        return rom;
    }
#endif
    FILE *f = fopen(o->rom, "rb");
    recomp_game_require(f != NULL, "cannot open game ROM", 0);
    uint8_t *rom = malloc(bytes);
    recomp_game_require(rom != NULL, "cannot allocate game ROM", 0);
    bool read = fread(rom, 1, bytes, f) == bytes;
    int extra = fgetc(f), closed = fclose(f);
    recomp_game_require(read && extra == EOF && closed == 0, "ROM read/size mismatch", 0);
    recomp_game_require(recomp_rom_attach(rt, rom, bytes, sha1), "ROM identity mismatch", 0);
    return rom;
}
