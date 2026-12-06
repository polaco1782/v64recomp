#define _POSIX_C_SOURCE 200809L
#include "runtime.h"
#include "recomp_live.h"
#include <stdio.h>
#include <stdlib.h>

typedef struct LiveDiscovery {
    struct LiveDiscovery *next;
    uint32_t section, address;
    bool jump;
} LiveDiscovery;

static void note_live_discovery(Runtime *rt, uint32_t section, uint32_t address, bool jump) {
    if (!jump && recomp_has_section_function(rt, address, section))
        return;
    for (LiveDiscovery *d = rt->live_discoveries; d; d = d->next)
        if (d->section == section && d->address == address && d->jump == jump)
            return;
    LiveDiscovery *d = malloc(sizeof(*d));
    if (d) {
        *d = (LiveDiscovery){rt->live_discoveries, section, address, jump};
        rt->live_discoveries = d;
    } else
        rt->live_discoveries_incomplete = true;
}

#if !defined(_WIN32) && !defined(__EMSCRIPTEN__)
#include <dlfcn.h>
#include <errno.h>
#include <spawn.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

typedef struct LiveModule {
    struct LiveModule *next;
    void *handle;
    const RecompLiveManifest *manifest;
} LiveModule;

static const RecompFunctionEntry *find_entry(Runtime *rt, uint32_t address, uint32_t site, uint32_t section,
                                             bool checked) {
    const RecompFunctionEntry *found = NULL;
    bool unloaded = false;
    for (LiveModule *module = rt->live_modules; module; module = module->next) {
        const RecompLiveManifest *m = module->manifest;
        if (checked) {
            bool allowed = false;
            for (size_t i = 0; i < m->call_count; i++)
                if (m->calls[i].site == site && m->calls[i].target == address && m->calls[i].section == section)
                    allowed = true;
            if (!allowed)
                continue;
        }
        for (size_t i = 0; i < m->function_count; i++) {
            const RecompFunctionEntry *entry = &m->functions[i];
            if (entry->address != address || entry->section >= rt->section_count)
                continue;
            if (!rt->section_loaded[entry->section]) {
                unloaded = true;
                continue;
            }
            if (found && found->section != entry->section)
                recomp_fail("ambiguous loaded live function", address);
            if (!found)
                found = entry;
        }
    }
    if (!found && unloaded && recomp_loaded_code_section(rt, address) == UINT32_MAX)
        recomp_fail("live function section is unloaded", address);
    return found;
}

static LiveModule *find_jump(Runtime *rt, uint32_t address, uint32_t site, uint32_t section) {
    bool unloaded = false;
    for (LiveModule *module = rt->live_modules; module; module = module->next) {
        const RecompLiveManifest *m = module->manifest;
        bool allowed = false;
        for (size_t i = 0; i < m->jump_count; i++)
            if (m->jumps[i].site == site && m->jumps[i].target == address && m->jumps[i].section == section)
                allowed = true;
        if (!allowed)
            continue;
        for (size_t i = 0; i < m->function_count; i++) {
            const RecompFunctionEntry *entry = &m->functions[i];
            if (entry->section >= rt->section_count)
                continue;
            if (!rt->section_loaded[entry->section]) {
                unloaded = true;
                continue;
            }
            if (m->resume || entry->address == address)
                return module;
        }
    }
    if (unloaded && recomp_loaded_code_section(rt, address) == UINT32_MAX)
        recomp_fail("live jump section is unloaded", address);
    return NULL;
}

static bool valid_manifest(Runtime *rt, const RecompLiveManifest *m) {
    if (!m || m->abi != RECOMP_LIVE_ABI || m->runtime_size != sizeof(Runtime) ||
        m->context_size != sizeof(MipsContext) || m->entry_size != sizeof(RecompFunctionEntry) ||
        m->debug_build !=
#ifdef RECOMP_DEBUG
            1u ||
#else
            0u ||
#endif
        memcmp(m->rom_sha1, rt->rom_sha1, 20) || !m->functions || !m->function_count || m->function_count > 1000000 ||
        (m->call_count && !m->calls) || m->call_count > 1000000 || (m->jump_count && !m->jumps) ||
        m->jump_count > 1000000)
        return false;
    for (size_t i = 0; i < m->function_count; i++)
        if (!m->functions[i].function || !m->functions[i].size || m->functions[i].address % 4 ||
            m->functions[i].section >= rt->section_count)
            return false;
    return true;
}

static bool load_module(Runtime *rt, const char *path) {
    void *handle = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!handle) {
        fprintf(stderr, "live repair: cannot load %s: %s\n", path, dlerror());
        return false;
    }
    const RecompLiveManifest *manifest = dlsym(handle, "recomp_live_manifest");
    if (!valid_manifest(rt, manifest)) {
        fprintf(stderr, "live repair: module ABI, ROM, or registry mismatch: %s\n", path);
        dlclose(handle);
        return false;
    }
    LiveModule *module = malloc(sizeof(*module));
    if (!module) {
        dlclose(handle);
        return false;
    }
    *module = (LiveModule){.next = rt->live_modules, .handle = handle, .manifest = manifest};
    rt->live_modules = module;
    if (!manifest->resume) {
        for (size_t i = 0; i < manifest->function_count; i++) {
            const RecompFunctionEntry *entry = &manifest->functions[i];
            note_live_discovery(rt, entry->section, entry->address, false);
        }
    }
    fprintf(stderr, "live repair: loaded %s (%zu functions)\n", path, manifest->function_count);
    return true;
}

/* Guest execution owns the scheduler token here. The owner is asleep in its
 * normal scheduler wait; no device polling or guest thread dispatch occurs. */
static bool wait_for_repair(Runtime *rt, uint32_t address, uint32_t site, uint32_t section, bool checked, bool jump) {
    const char *dir = getenv("RECOMP_LIVE_PATCH_DIR");
    if (!dir)
        dir = rt->live_patch_dir;
    if (!dir || !*dir || !strcmp(dir, "off") || !rt->rom)
        return false;
    char control[4096];
    if (snprintf(control, sizeof(control), "%s/function-%08x.path", dir, address) >= (int)sizeof(control))
        return false;
    fprintf(stderr, "live repair: paused at %s target 0x%08x, site 0x%08x, section %u; waiting for %s\n",
            jump      ? "checked jump"
            : checked ? "checked call"
                      : "missing function",
            address, site, section, control);
    uint32_t target_section = recomp_loaded_code_section(rt, address);
    char request[4096], temporary[4096];
    bool request_ready = false;
    if (snprintf(request, sizeof(request), "%s/request-%08x.json", dir, address) < (int)sizeof(request) &&
        snprintf(temporary, sizeof(temporary), "%s/.request-%08x-%ld.tmp", dir, address, (long)getpid()) <
            (int)sizeof(temporary)) {
        FILE *file = fopen(temporary, "w");
        if (file) {
            fprintf(file,
                    "{\"format_version\":1,\"address\":\"0x%08x\",\"site\":\"0x%08x\","
                    "\"section\":%u,\"kind\":\"%s\",\"rom_sha1\":\"",
                    address, site, section,
                    jump      ? "jump"
                    : checked ? "call"
                              : "missing_function");
            for (size_t i = 0; i < sizeof(rt->rom_sha1); i++)
                fprintf(file, "%02x", rt->rom_sha1[i]);
            fputc('"', file);
            if (target_section != UINT32_MAX)
                fprintf(file, ",\"target_section\":%u", target_section);
            fputs("}\n", file);
            if (fclose(file) == 0 && rename(temporary, request) == 0)
                request_ready = true;
            else
                unlink(temporary);
        }
    }
    recomp_clock_pause(rt);
    pid_t helper = 0;
    const char *automatic = getenv("RECOMP_LIVE_AUTO");
    if ((!automatic || strcmp(automatic, "off")) && rt->live_patch_python && rt->live_patch_script &&
        rt->live_patch_game && rt->live_patch_build_dir) {
        char target_text[16], site_text[16], section_text[16];
        snprintf(target_text, sizeof(target_text), "0x%08x", address);
        snprintf(site_text, sizeof(site_text), "0x%08x", site);
        snprintf(section_text, sizeof(section_text), "%u", section);
        char target_section_text[16];
        snprintf(target_section_text, sizeof(target_section_text), "%u", target_section);
        char *const args[] = {(char *)rt->live_patch_python,
                              (char *)rt->live_patch_script,
                              "--game",
                              (char *)rt->live_patch_game,
                              "--address",
                              target_text,
                              "--site",
                              site_text,
                              "--section",
                              section_text,
                              "--kind",
                              jump      ? "jump"
                              : checked ? "call"
                                        : "missing_function",
                              "--build-dir",
                              (char *)rt->live_patch_build_dir,
                              "--patch-dir",
                              (char *)dir,
                              target_section == UINT32_MAX ? NULL : "--target-section",
                              target_section_text,
                              NULL};
        int error = posix_spawn(&helper, rt->live_patch_python, NULL, NULL, args, environ);
        if (error) {
            fprintf(stderr, "live repair: cannot start helper: %s\n", strerror(error));
            helper = 0;
        }
    }
    char attempted[4096] = {0};
    for (;;) {
        if (helper) {
            int status = 0;
            if (waitpid(helper, &status, WNOHANG) == helper) {
                if (!WIFEXITED(status) || WEXITSTATUS(status))
                    fprintf(stderr, "live repair: automatic helper stopped; still waiting for a module\n");
                helper = 0;
            }
        }
        if (jump ? find_jump(rt, address, site, section) != NULL
                 : find_entry(rt, address, site, section, checked) != NULL) {
            recomp_clock_resume(rt);
            if (request_ready)
                unlink(request);
            fprintf(stderr, "live repair: resuming target 0x%08x\n", address);
            return true;
        }
        FILE *file = fopen(control, "r");
        if (file) {
            char path[4096];
            if (fgets(path, sizeof(path), file)) {
                path[strcspn(path, "\r\n")] = 0;
                if (!strcmp(path, "abort")) {
                    fclose(file);
                    recomp_clock_resume(rt);
                    if (request_ready)
                        unlink(request);
                    return false;
                }
                if (path[0] == '/' && strcmp(path, attempted)) {
                    snprintf(attempted, sizeof(attempted), "%s", path);
                    (void)load_module(rt, path);
                }
            }
            fclose(file);
        }
        struct timespec delay = {.tv_sec = 0, .tv_nsec = 250000000};
        while (nanosleep(&delay, &delay) && errno == EINTR) {
        }
    }
}

#else
/* The repair tool builds ELF modules and resolves symbols from the host executable. */
typedef struct LiveModule {
    const RecompLiveManifest *manifest;
} LiveModule;

static const RecompFunctionEntry *find_entry(Runtime *rt, uint32_t a, uint32_t s, uint32_t n, bool checked) {
    (void)rt;
    (void)a;
    (void)s;
    (void)n;
    (void)checked;
    return NULL;
}

static LiveModule *find_jump(Runtime *rt, uint32_t a, uint32_t s, uint32_t n) {
    (void)rt;
    (void)a;
    (void)s;
    (void)n;
    return NULL;
}

static bool wait_for_repair(Runtime *rt, uint32_t a, uint32_t s, uint32_t n, bool checked, bool jump) {
    (void)rt;
    (void)a;
    (void)s;
    (void)n;
    (void)checked;
    (void)jump;
    return false;
}
#endif
RecompFunction recomp_live_loaded(Runtime *rt, uint32_t address) {
    const RecompFunctionEntry *entry = find_entry(rt, address, 0, 0, false);
    return entry ? entry->function : NULL;
}

RecompFunction recomp_live_lookup(Runtime *rt, uint32_t address) {
    return recomp_live_lookup_at(rt, address, 0, 0);
}

RecompFunction recomp_live_lookup_at(Runtime *rt, uint32_t address, uint32_t site, uint32_t section) {
    const RecompFunctionEntry *entry = find_entry(rt, address, 0, 0, false);
    if (!entry && wait_for_repair(rt, address, site, section, false, false))
        entry = find_entry(rt, address, 0, 0, false);
    if (!entry)
        return NULL;
    return entry->function;
}

void recomp_live_checked_call(Runtime *rt, MipsContext *ctx, uint32_t target, uint32_t site, uint32_t section) {
    target = recomp_canonical_function_address(rt, target);
    const RecompFunctionEntry *entry = find_entry(rt, target, site, section, true);
    if (!entry && wait_for_repair(rt, target, site, section, true, false))
        entry = find_entry(rt, target, site, section, true);
    if (!entry)
        recomp_fail("unlisted indirect call target", target);
    recomp_record_call(rt, target);
    if (rt->prepare_call)
        rt->prepare_call(rt, target);
    entry->function(rt, ctx);
}

void recomp_live_checked_jump(Runtime *rt, MipsContext *ctx, uint32_t target, uint32_t site, uint32_t section,
                              uint32_t return_address, uint32_t entry_stack_pointer) {
    target = recomp_canonical_function_address(rt, target);
    LiveModule *module = find_jump(rt, target, site, section);
    if (!module && wait_for_repair(rt, target, site, section, false, true))
        module = find_jump(rt, target, site, section);
    if (!module)
        recomp_fail("unlisted indirect jump target", target);
    if (module->manifest->resume) {
        note_live_discovery(rt, section, target, true);
        module->manifest->resume(rt, ctx, target, return_address, entry_stack_pointer);
        return;
    }
    for (size_t i = 0; i < module->manifest->function_count; i++) {
        const RecompFunctionEntry *entry = &module->manifest->functions[i];
        if (entry->address == target && entry->section < rt->section_count && rt->section_loaded[entry->section]) {
            note_live_discovery(rt, entry->section, target, true);
            recomp_record_call(rt, target);
            if (rt->prepare_call)
                rt->prepare_call(rt, target);
            entry->function(rt, ctx);
            return;
        }
    }
    recomp_fail("live jump target became unloaded", target);
}

void recomp_live_indirect_jump(Runtime *rt, MipsContext *ctx, uint32_t target, uint32_t site, uint32_t section,
                               uint32_t return_address, uint32_t entry_stack_pointer) {
    if (recomp_has_function(rt, target)) {
        recomp_lookup(rt, target)(rt, ctx);
        return;
    }
    recomp_live_checked_jump(rt, ctx, target, site, section, return_address, entry_stack_pointer);
}

bool recomp_live_boundary(Runtime *rt, MipsContext *ctx, uint32_t address) {
    const RecompFunctionEntry *entry = find_entry(rt, address, 0, 0, false);
    if (!entry && wait_for_repair(rt, address, 0, 0, false, false))
        entry = find_entry(rt, address, 0, 0, false);
    if (!entry)
        return false;
    entry->function(rt, ctx);
    return true;
}

void recomp_live_destroy(Runtime *rt) {
#if !defined(_WIN32) && !defined(__EMSCRIPTEN__)
    LiveModule *module = rt->live_modules;
    while (module) {
        LiveModule *next = module->next;
        dlclose(module->handle);
        free(module);
        module = next;
    }
#endif
    rt->live_modules = NULL;
    size_t functions = 0, jumps = 0;
    while (rt->live_discoveries) {
        LiveDiscovery *d = rt->live_discoveries;
        rt->live_discoveries = d->next;
        if (d->jump)
            jumps++;
        else
            functions++;
        free(d);
    }
    if (rt->live_patch_game)
        fprintf(stderr,
                "CPU discovery for %s%s\n  Functions in this build: %zu\n"
                "  Provided by live repair: %zu\n  Computed jump destinations (JR): %zu\n",
                rt->live_patch_game, rt->live_discoveries_incomplete ? " (partial count)" : "", rt->function_count,
                functions, jumps);
}
