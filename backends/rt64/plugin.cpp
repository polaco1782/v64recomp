#include "rdp_plugin.h"
#include "renderer_input.h"
#include "../window_fps.h"
#include "gbi/rt64_gbi_f3d.h"
#include "gbi/rt64_gbi_f3dex.h"
#include "gbi/rt64_gbi_f3dex2.h"

#include "hle/rt64_application.h"
#include "hle/rt64_present_queue.h"
#include "hle/rt64_workload_queue.h"
#include "rhi/rt64_render_hooks.h"
#include <SDL_syswm.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace {
using Clock = std::chrono::steady_clock;
constexpr size_t RdramMax = 8u << 20;
constexpr uint32_t MiDp = 0x20;
constexpr float StockAspect = 4.0f / 3.0f;

struct Backend;
Backend *active;
std::atomic<uint32_t> swapchain_frames{0};

void count_swapchain_draw(plume::RenderCommandList *, plume::RenderFramebuffer *) {
    swapchain_frames.fetch_add(1, std::memory_order_relaxed);
}

void ignore_interrupts() {} // RT64's MI register here is private, never the guest's.

struct Backend {
    SDL_Window *window = nullptr;
    std::string window_title;
    RecompWindowFps fps{};
    RecompSdlInput *controls = nullptr;
    bool video_initialized = false, ready = false, full_sync = false;
    uint8_t *rdram = nullptr;
    size_t size = 0;
    void (*fail)(const char *, uint32_t) = nullptr;
    std::vector<uint8_t> shadow;
    std::array<uint8_t, 64> header{};
    std::array<uint8_t, 4096> dmem{}, imem{};
    // RT64's native API requires these pointers; no v64recomp registers alias them.
    uint32_t mi = 0;
    std::array<uint32_t, 8> dpc{};
    RecompViRegisters vi{};
    uint32_t vi_base = 0;
    uint64_t elapsed = 0;
    bool allow_gbi = false, interpolating = false;
    const RecompGraphicsMicrocode *last_microcode = nullptr;
    RecompRdpHalfHook half_hook = nullptr;
    bool wide = true, fill_screen = false;
    float native_aspect = 0.0f, last_present_aspect = 0.0f;
    int last_present_width = 0, last_present_height = 0;
    std::unique_ptr<RT64::Application> app;

    void prepare_submit() {
        if (!shadow.empty())
            std::memcpy(shadow.data(), rdram, size);
        mi = 0;
    }

    void finish_submit() {
        full_sync = (mi & MiDp) != 0;
        if (full_sync && !shadow.empty())
            std::memcpy(rdram, shadow.data(), size);
    }

    ~Backend() {
        if (ready) {
            app->workloadQueue->waitForWorkloadId(app->state->workloadId);
            app->presentQueue->waitForPresentId(app->state->presentId);
            app->workloadQueue->waitForIdle();
            app->presentQueue->waitForIdle();
            app->end();
        }
        app.reset();
        RT64::SetRenderHooks(nullptr, nullptr, nullptr);
        recomp_sdl_input_destroy(controls);
        if (window)
            SDL_DestroyWindow(window);
        if (video_initialized)
            SDL_QuitSubSystem(SDL_INIT_VIDEO | SDL_INIT_EVENTS);
    }
};

void *create(const RecompRdpCreateInfo *info) {
    if (active || !info->rdram || (info->rdram_size != 0x400000 && info->rdram_size != RdramMax))
        return nullptr;
    try {
        auto s = std::make_unique<Backend>();
        s->rdram = info->rdram;
        s->size = info->rdram_size;
        s->fail = info->fail;
        const char *gbi = std::getenv("RECOMP_RT64_GBI");
        s->allow_gbi = !gbi || std::strcmp(gbi, "0") != 0;
        if (info->size >= offsetof(RecompRdpCreateInfo, toggle_rumble) && info->rom_header) {
            for (size_t i = 0; i < info->rom_header_size && i < s->header.size(); ++i)
                s->header[i ^ 3] = info->rom_header[i];
        }

#ifndef _WIN32
        // The fork's Linux Vulkan WSI uses a native X11 window (including XWayland).
        if (!std::getenv("SDL_VIDEODRIVER"))
            SDL_SetHint(SDL_HINT_VIDEODRIVER, "x11");
#endif
        SDL_SetMainReady();
        if (SDL_InitSubSystem(SDL_INIT_VIDEO | SDL_INIT_EVENTS) != 0) {
            std::fprintf(stderr, "RT64: SDL video initialization failed: %s\n", SDL_GetError());
            return nullptr;
        }
        s->video_initialized = true;
        const char *fill = std::getenv("RECOMP_RT64_FILL_SCREEN");
        s->fill_screen = fill && std::strcmp(fill, "1") == 0;
        const char *mode_setting = std::getenv("RECOMP_RT64_FULLSCREEN");
        const bool fullscreen = s->fill_screen || (mode_setting && std::strcmp(mode_setting, "1") == 0);
        int width = RECOMP_RDP_WINDOW_WIDTH, height = RECOMP_RDP_WINDOW_HEIGHT;
        if (fullscreen) {
            // Gamescope can retain the requested Xwayland surface size even for
            // a fullscreen-desktop window. Start at the actual display mode.
            SDL_DisplayMode mode{};
            if (SDL_GetDesktopDisplayMode(0, &mode) != 0 || mode.w <= 0 || mode.h <= 0) {
                std::fprintf(stderr, "RT64: cannot read fullscreen display mode: %s\n", SDL_GetError());
                return nullptr;
            }
            width = mode.w;
            height = mode.h;
        }
        s->window =
            SDL_CreateWindow(info->title ? info->title : "RT64", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, width,
                             height, fullscreen ? SDL_WINDOW_FULLSCREEN_DESKTOP : SDL_WINDOW_RESIZABLE);
        SDL_SysWMinfo wm{};
        SDL_VERSION(&wm.version);
        if (!s->window || !SDL_GetWindowWMInfo(s->window, &wm))
            return nullptr;
        s->window_title = SDL_GetWindowTitle(s->window);

        RT64::Application::Core core{};
#ifdef _WIN32
        if (wm.subsystem != SDL_SYSWM_WINDOWS)
            return nullptr;
        core.window = wm.info.win.window;
        const uint32_t thread = GetCurrentThreadId();
#else
        if (wm.subsystem != SDL_SYSWM_X11) {
            std::fprintf(stderr, "RT64: this build requires SDL X11 (XWayland is supported)\n");
            return nullptr;
        }
        core.window.display = wm.info.x11.display;
        core.window.window = wm.info.x11.window;
        const uint32_t thread = 0;
#endif
        core.HEADER = s->header.data();
        // The owner parses commands and completes native color/depth writeback
        // while the guest is parked. RT64 workers consume queue-owned snapshots.
        // Its address space is 8 MiB even when the guest has only 4 MiB installed.
        if (s->size < RdramMax)
            s->shadow.resize(RdramMax);
        core.RDRAM = s->shadow.empty() ? s->rdram : s->shadow.data();
        core.DMEM = s->dmem.data();
        core.IMEM = s->imem.data();
        core.MI_INTR_REG = &s->mi;
        core.DPC_START_REG = &s->dpc[0];
        core.DPC_END_REG = &s->dpc[1];
        core.DPC_CURRENT_REG = &s->dpc[2];
        core.DPC_STATUS_REG = &s->dpc[3];
        core.DPC_CLOCK_REG = &s->dpc[4];
        core.DPC_BUFBUSY_REG = &s->dpc[5];
        core.DPC_PIPEBUSY_REG = &s->dpc[6];
        core.DPC_TMEM_REG = &s->dpc[7];
        core.VI_STATUS_REG = &s->vi.status;
        core.VI_ORIGIN_REG = &s->vi.origin;
        core.VI_WIDTH_REG = &s->vi.width;
        core.VI_INTR_REG = &s->vi.intr;
        core.VI_V_CURRENT_LINE_REG = &s->vi.current_line;
        core.VI_TIMING_REG = &s->vi.burst;
        core.VI_V_SYNC_REG = &s->vi.v_sync;
        core.VI_H_SYNC_REG = &s->vi.h_sync;
        core.VI_LEAP_REG = &s->vi.leap;
        core.VI_H_START_REG = &s->vi.h_start;
        core.VI_V_START_REG = &s->vi.v_start;
        core.VI_V_BURST_REG = &s->vi.v_burst;
        core.VI_X_SCALE_REG = &s->vi.x_scale;
        core.VI_Y_SCALE_REG = &s->vi.y_scale;
        core.checkInterrupts = ignore_interrupts;

        RT64::ApplicationConfiguration cfg;
        cfg.appId = "v64recomp-rt64";
        cfg.detectDataPath = false;
        cfg.useConfigurationFile = false;
        if (info->data_path)
            cfg.dataPath = info->data_path;
        s->app = std::make_unique<RT64::Application>(core, cfg);
        s->app->userConfig.graphicsAPI = RT64::UserConfiguration::GraphicsAPI::Vulkan;
        s->app->userConfig.resolution = RT64::UserConfiguration::Resolution::Manual;
        s->app->userConfig.resolutionMultiplier = 4.0;
        if (const char *requested = std::getenv("RECOMP_RT64_SCALE")) {
            if (requested[0] < '1' || requested[0] > '8' || requested[1]) {
                std::fprintf(stderr, "RT64: RECOMP_RT64_SCALE must be an integer from 1 to 8\n");
                return nullptr;
            }
            s->app->userConfig.resolutionMultiplier = requested[0] - '0';
        }
        s->app->userConfig.antialiasing = RT64::UserConfiguration::Antialiasing::MSAA4X;
        s->app->userConfig.threePointFiltering = false;
        s->app->enhancementConfig.textureLOD.scale = true;
        s->app->userConfig.refreshRate = recomp_rdp_native_rate(info) ? RT64::UserConfiguration::RefreshRate::Original
                                                                    : RT64::UserConfiguration::RefreshRate::Manual;
        s->app->userConfig.refreshRateTarget = 60;
        // LLE triangles are already projected; expanding their vertices again
        // would stretch them. Widescreen is applied by the guest aspect hook.
        s->app->userConfig.aspectRatio = RT64::UserConfiguration::AspectRatio::Original;
        s->app->enhancementConfig.presentation.mode = RT64::EnhancementConfiguration::Presentation::Mode::Console;
        s->app->emulatorConfig.framebuffer.renderToRAM = true;
        // RT64 runs its swap-chain draws on a worker, including generated frames.
        swapchain_frames.store(0, std::memory_order_relaxed);
        RT64::SetRenderHooks(nullptr, count_swapchain_draw, nullptr);
        if (s->app->setup(thread) != RT64::Application::SetupResult::Success) {
            std::fprintf(stderr, "RT64 initialization failed: %s\n", RT64::GlobalLastError.c_str());
            return nullptr;
        }
        s->ready = true;
        const char *pack = info->size >= offsetof(RecompRdpCreateInfo, texture_pack) + sizeof(info->texture_pack)
                               ? info->texture_pack
                               : std::getenv("RECOMP_TEXTURE_PACK");
        if (pack && *pack) {
#ifdef RECOMP_RT64_TEXTURE_PACK
            // Rice filenames use the cartridge header title, including its internal spaces.
            std::string title;
            for (unsigned i = 0x20; i < 0x34; ++i)
                title += static_cast<char>(s->header[i ^ 3]);
            while (!title.empty() && (title.back() == ' ' || title.back() == '\0'))
                title.pop_back();
            const bool log_loads =
                info->size >= offsetof(RecompRdpCreateInfo, log_texture_loads) + sizeof(info->log_texture_loads) &&
                info->log_texture_loads;
            if (!s->app->textureCache->loadTexturePack(std::filesystem::u8path(pack), title, s->size, log_loads)) {
                std::fprintf(stderr, "RT64 could not load texture pack: %s\n", pack);
                return nullptr;
            }
#else
            std::fprintf(stderr, "RT64: this checkout does not support --texture-pack: %s\n", pack);
            return nullptr;
#endif
        }
        s->app->swapChain->setVsyncEnabled(false);
        s->app->presentQueue->presentWaitEnabled = false;
        s->app->appWindow->sdlWindow = s->window;
        s->controls = recomp_sdl_input_create(s->window, info);
        if (!s->controls)
            return nullptr;
        active = s.get();
        return s.release();
    } catch (const std::exception& e) {
        std::fprintf(stderr, "RT64 initialization failed: %s\n", e.what());
        return nullptr;
    }
}

void destroy(void *opaque) {
    delete static_cast<Backend *>(opaque);
    active = nullptr;
}

void submit(void *opaque, const uint32_t *words, size_t n, bool) {
    auto& s = *static_cast<Backend *>(opaque);
    const auto start = Clock::now();
    s.full_sync = false;
    if (n) {
        s.prepare_submit();
        if (!s.app->processRecompiledRDP(words, n)) {
            s.fail("RT64 rejected a recompiled RDP batch", 0);
            std::abort();
        }
        s.finish_submit();
    }
    s.elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
}

bool ready(void *, bool) {
    return true;
}

void set_rdp_half_hook(void *opaque, RecompRdpHalfHook hook) {
    static_cast<Backend *>(opaque)->half_hook = hook;
}

void draw_half_packet(RT64::State *state, RT64::DisplayList **dl) {
    auto& s = *active;
    const uintptr_t command = reinterpret_cast<uintptr_t>(*dl);
    const uintptr_t base = reinterpret_cast<uintptr_t>(state->RDRAM);
    const uintptr_t offset = command - base;
    if (command < base || offset > s.size - sizeof(**dl)) {
        s.fail("RT64 half command outside RDRAM", uint32_t(offset));
        std::abort();
    }
    RecompRdpTriangleMesh mesh{};
    size_t used =
        s.half_hook(state->RDRAM, s.size, uint32_t(offset), state->rdp->otherMode.textPersp() == G_TP_PERSP, &mesh);
    if (!used) {
        RT64::GBI_F3D::rdpHalf1(state, dl);
        return;
    }
    if (used > (s.size - offset) / sizeof(**dl) || mesh.triangles > 4 || mesh.tile > 7 || mesh.levels > 7) {
        s.fail("RT64 invalid half-command mesh", uint32_t(offset));
        std::abort();
    }
    if (mesh.triangles)
        state->rdp->drawTris(mesh.triangles, mesh.position, mesh.texcoord, mesh.color, mesh.tile, mesh.levels);
    *dl += used - 1;
}

bool valid_ucode_addresses(const Backend& s, uint32_t code, uint32_t data) {
    // RT64 probes every signature length, including IMEM overlays after the initial DMA.
    return code <= s.size - 0x2000 && data <= s.size - 0x1000;
}

void guard_ucode_switch(RT64::GBI *gbi);

void load_ucode(RT64::State *state, RT64::DisplayList **dl) {
    auto& s = *active;
    auto *interpreter = state->ext.interpreter;
    const uint32_t code = (*dl)->w1 & 0xfffff8, data = state->microcode.half1 & 0xfffff8;
    if (!valid_ucode_addresses(s, code, data)) {
        s.fail("RT64 nested microcode outside RDRAM", code > s.size - 0x2000 ? code : data);
        std::abort();
    }
    // In-list overlays can replace a program at the same address. Identify its
    // current bytes before dispatching any commands through the new table.
    interpreter->UCode.textAddress = UINT32_MAX;
    RT64::GBI_F3DEX::loadUCode(state, dl);
    if (!interpreter->hleGBI) {
        s.fail("RT64 unsupported nested graphics microcode", code);
        std::abort();
    }
    guard_ucode_switch(interpreter->hleGBI);
}

void guard_ucode_switch(RT64::GBI *gbi) {
    for (unsigned op : {F3DEX_G_LOAD_UCODE, F3DEX2_G_LOAD_UCODE}) {
        if (gbi->map[op] == RT64::GBI_F3DEX::loadUCode)
            gbi->map[op] = load_ucode;
    }
}

bool submit_display_list(void *opaque, const RecompGraphicsMicrocode *ucode, uint32_t code, uint32_t data,
                         uint32_t list, uint32_t bytes) {
    auto& s = *static_cast<Backend *>(opaque);
    if (!s.allow_gbi || !valid_ucode_addresses(s, code, data) || ((code | data | list | bytes) & 7) || !list ||
        list > s.size - 8 || bytes > s.size - list)
        return false;
    const auto start = Clock::now();
    s.prepare_submit();
    auto *interpreter = s.app->interpreter.get();
    // A title can load a different program at the same address. The frontend
    // authenticated the bytes before every call, so invalidate the address cache
    // when that identity changes.
    if (s.last_microcode != ucode) {
        interpreter->UCode.textAddress = UINT32_MAX;
        s.last_microcode = ucode;
    }
    interpreter->loadUCodeGBI(code, data, true);
    if (!interpreter->hleGBI || interpreter->hleGBI->ucode == RT64::GBIUCode::Unknown)
        return false;
    guard_ucode_switch(interpreter->hleGBI);
    if (!s.interpolating && s.app->userConfig.refreshRate != RT64::UserConfiguration::RefreshRate::Original) {
        s.interpolating = true;
        s.app->enhancementConfig.presentation.mode = RT64::EnhancementConfiguration::Presentation::Mode::SkipBuffering;
        s.app->updateEnhancementConfig();
        std::fprintf(stderr, "RT64: direct display lists for %s (matrix interpolation)\n", ucode->name);
    }
    auto& half = interpreter->hleGBI->map[F3D_G_RDPHALF_1];
    const auto previous_half = half;
    if (s.half_hook && previous_half == RT64::GBI_F3D::rdpHalf1)
        half = draw_half_packet;
    s.app->processDisplayLists(s.app->core.RDRAM, list, 0, true);
    half = previous_half;
    s.finish_submit();
    if (!(s.mi & 1)) {
        s.fail("RT64 display list did not complete SP", list);
        std::abort();
    }
    s.elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
    return true;
}

void collect(void *opaque, uint64_t *elapsed, uint64_t *cpu) {
    *elapsed = static_cast<Backend *>(opaque)->elapsed;
    *cpu = 0;
}

bool full_sync(void *opaque) {
    return static_cast<Backend *>(opaque)->full_sync;
}

void set_vi(void *opaque, const RecompViRegisters *regs, uint32_t base) {
    auto& s = *static_cast<Backend *>(opaque);
    s.vi = regs ? *regs : RecompViRegisters{};
    s.vi_base = base;
    if (!regs)
        return;
    const RT64::VI decoded = s.app->core.decodeVI();
    // RT64 derives the base by subtracting a scanline; for modes that use the
    // actual base as VI_ORIGIN, compensate only in RT64's register snapshot.
    if (decoded.visible() && s.vi.origin == base) {
        const uint32_t offset = s.vi.origin - decoded.fbAddress();
        if (uint64_t(base) + offset < s.size)
            s.vi.origin += offset;
    }
}

bool present(void *opaque) {
    auto& s = *static_cast<Backend *>(opaque);
    recomp_window_fps(&s.fps, s.window, s.window_title.c_str(),
                      swapchain_frames.exchange(0, std::memory_order_relaxed));
    // No framebuffer dimensions exist until the guest has programmed the VI.
    if (!s.vi.width || !(s.vi.y_scale & 0xfff))
        return false;
    const auto vi = s.app->core.decodeVI();
    if (vi.visible()) {
        // State::updateScreen snapshots the VI image and can upload the
        // tracked framebuffer, whose height may exceed the scanout height.
        const auto extent = vi.fbSize();
        const uint32_t base = vi.fbAddress();
        const uint8_t siz = vi.fbSiz();
        uint64_t count = siz >= 2 ? (uint64_t(extent.x) << (siz - 1)) * extent.y : 0;
        const auto *fb = s.app->state->framebufferManager.find(base);
        if (fb && fb->width == extent.x && fb->siz == siz) {
            const uint64_t upload_bytes = uint64_t(fb->imageRowBytes(fb->width)) * fb->height;
            count = std::max({count, uint64_t(fb->RAMBytes), upload_bytes});
        }
        if (base > RdramMax || count > RdramMax - base) {
            s.fail("RT64 VI framebuffer outside RDRAM", base);
            std::abort();
        }
        // Four-MiB games use a padded RT64 mirror. Its unused tail has no
        // corresponding bytes in the guest allocation.
        if (!s.shadow.empty() && base < s.size)
            std::memcpy(s.shadow.data() + base, s.rdram + base, std::min(size_t(count), s.size - base));
    }
    // Keep SDL events in the common input layer rather than installing RT64's filter.
    int width, height;
    SDL_GetWindowSize(s.window, &width, &height);
    const bool refresh =
        width != s.last_present_width || height != s.last_present_height || s.native_aspect != s.last_present_aspect;
    s.last_present_width = width;
    s.last_present_height = height;
    s.last_present_aspect = s.native_aspect;
    s.app->state->updateScreen(vi, false, s.native_aspect, refresh);
    return false;
}

bool capture(void *opaque, const char *path) {
    auto& s = *static_cast<Backend *>(opaque);
    // Diagnostic PPM of the native VI source, not the enhanced swapchain image.
    const RT64::VI vi = s.app->core.decodeVI();
    if (!vi.visible() || !(s.vi.y_scale & 0xfff) || !vi.width) {
        FILE *file = std::fopen(path, "wb");
        if (!file)
            return false;
        constexpr char blank[] = "P6\n1 1\n255\n\0\0\0";
        const bool ok = std::fwrite(blank, 1, sizeof(blank) - 1, file) == sizeof(blank) - 1;
        return std::fclose(file) == 0 && ok;
    }
    const auto fb = vi.fbSize();
    const uint32_t width = fb.x, height = fb.y, base = s.vi_base;
    const size_t bpp = (s.vi.status & 3) == 3 ? 4 : 2;
    if (!width || !height || width > 4096 || height > 4096 || base % bpp ||
        uint64_t(base) + uint64_t(width) * height * bpp > s.size)
        return false;
    FILE *file = std::fopen(path, "wb");
    if (!file)
        return false;
    bool ok = std::fprintf(file, "P6\n%u %u\n255\n", width, height) > 0;
    std::vector<uint8_t> row(size_t(width) * 3);
    for (uint32_t y = 0; y < height && ok; ++y) {
        for (uint32_t x = 0; x < width; ++x) {
            const uint32_t addr = base + (y * width + x) * bpp;
            if (bpp == 4) {
                for (uint32_t c = 0; c < 3; ++c)
                    row[3 * x + c] = s.rdram[(addr + c) ^ 3];
            } else {
                const uint16_t rgb = (uint16_t(s.rdram[addr ^ 3]) << 8) | s.rdram[(addr + 1) ^ 3];
                row[3 * x] = ((rgb >> 11) & 31) * 255 / 31;
                row[3 * x + 1] = ((rgb >> 6) & 31) * 255 / 31;
                row[3 * x + 2] = ((rgb >> 1) & 31) * 255 / 31;
            }
        }
        ok = std::fwrite(row.data(), 1, row.size(), file) == row.size();
    }
    return std::fclose(file) == 0 && ok;
}

RecompInputEvent input_event(void *opaque, const SDL_Event *event) {
    auto& s = *static_cast<Backend *>(opaque);
    if (event->type == SDL_KEYDOWN && event->key.windowID == SDL_GetWindowID(s.window) && !event->key.repeat &&
        event->key.keysym.scancode == SDL_SCANCODE_F7) {
        s.wide = !s.wide;
        std::fprintf(stderr, "RT64 widescreen: %s\n", s.wide ? "on (supported game views)" : "off");
        return RECOMP_INPUT_CONSUMED;
    }
    return RECOMP_INPUT_CONTINUE;
}

bool input(void *opaque, RecompPad *pad) {
    auto& s = *static_cast<Backend *>(opaque);
    if (!recomp_sdl_input_events(s.controls, input_event, &s))
        return false;
    const auto *cfg = recomp_sdl_input_config(s.controls);
    s.native_aspect = 0.0f;
    if (cfg->aspect_update || s.fill_screen) {
        int width, height;
        SDL_GetWindowSize(s.window, &width, &height);
        const float aspect = s.wide && height > 0 ? std::max(StockAspect, float(width) / height) : StockAspect;
        const bool wide_view = cfg->aspect_update && cfg->aspect_update(cfg->aspect_userdata, aspect);
        // Fixed-camera and menu views can decline the guest projection change.
        // Full-screen fill still presents those authored frames across the panel.
        if ((wide_view || s.fill_screen) && aspect > StockAspect)
            s.native_aspect = aspect;
    }
    recomp_sdl_input_read(s.controls, false, pad);
    return true;
}

void configure_input(void *opaque, const RecompRdpInputConfig *cfg) {
    recomp_sdl_input_configure(static_cast<Backend *>(opaque)->controls, cfg);
}

RecompMouseFrame mouse(void *opaque) {
    return recomp_sdl_input_mouse_frame(static_cast<Backend *>(opaque)->controls);
}

RecompCameraStick camera(void *opaque) {
    return recomp_sdl_input_camera_stick(static_cast<Backend *>(opaque)->controls);
}

void set_window_title(void *opaque, const char *title) {
    auto& s = *static_cast<Backend *>(opaque);
    s.window_title = title;
    SDL_SetWindowTitle(s.window, title);
}

RecompRumbleOutput rumble_output(void *opaque) {
    return recomp_sdl_input_rumble_output(static_cast<Backend *>(opaque)->controls);
}

const RecompRdpPlugin api = [] {
    RecompRdpPlugin t{};
    t.abi = RECOMP_RDP_ABI_V1;
    t.size = sizeof(t);
    t.name = "RT64";
    t.create = create;
    t.destroy = destroy;
    t.submit = submit;
    t.ready = ready;
    t.collect = collect;
    t.full_sync = full_sync;
    t.set_vi = set_vi;
    t.present = present;
    t.capture = capture;
    t.input = input;
    t.set_input_config = configure_input;
    t.mouse_frame = mouse;
    t.camera_stick = camera;
    t.rumble_output = rumble_output;
    t.submit_display_list = submit_display_list;
    t.set_rdp_half_hook = set_rdp_half_hook;
    t.set_window_title = set_window_title;
    return t;
}();
} // namespace

extern "C" RECOMP_RDP_EXPORT const RecompRdpPlugin *recomp_rdp_plugin_v1() {
    return &api;
}
