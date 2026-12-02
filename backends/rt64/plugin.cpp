#include "rdp_plugin.h"
#include "renderer_input.h"

#include "hle/rt64_application.h"
#include "hle/rt64_present_queue.h"
#include "hle/rt64_workload_queue.h"
#include <SDL_syswm.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <memory>
#include <vector>

namespace {
using Clock = std::chrono::steady_clock;
constexpr size_t RdramMax = 8u << 20;
constexpr uint32_t MiDp = 0x20;
constexpr float StockAspect = 4.0f / 3.0f;

bool active;

void ignore_interrupts() {} // RT64's MI register here is private, never the guest's.

struct Backend {
    SDL_Window *window = nullptr;
    RecompSdlInput *controls = nullptr;
    bool video_initialized = false, ready = false, full_sync = false;
    uint8_t *rdram = nullptr;
    size_t size = 0;
    void (*fail)(const char *, uint32_t) = nullptr;
    std::vector<uint8_t> shadow = std::vector<uint8_t>(RdramMax);
    std::array<uint8_t, 64> header{};
    std::array<uint8_t, 4096> dmem{}, imem{};
    // RT64's native API requires these pointers; no v64recomp registers alias them.
    uint32_t mi = 0;
    std::array<uint32_t, 8> dpc{};
    RecompViRegisters vi{};
    uint32_t vi_base = 0;
    uint64_t elapsed = 0;
    bool wide = true;
    float native_aspect = 0.0f, last_present_aspect = 0.0f;
    int last_present_width = 0, last_present_height = 0;
    std::unique_ptr<RT64::Application> app;

    void drain() {
        app->workloadQueue->waitForWorkloadId(app->state->workloadId);
        app->presentQueue->waitForPresentId(app->state->presentId);
        app->workloadQueue->waitForIdle();
        app->presentQueue->waitForIdle();
    }

    ~Backend() {
        if (ready) {
            drain();
            app->end();
        }
        app.reset();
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
        s->window = SDL_CreateWindow(info->title ? info->title : "RT64", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                     960, 720, SDL_WINDOW_RESIZABLE);
        SDL_SysWMinfo wm{};
        SDL_VERSION(&wm.version);
        if (!s->window || !SDL_GetWindowWMInfo(s->window, &wm))
            return nullptr;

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
        core.RDRAM = s->shadow.data();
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
        s->app->userConfig.refreshRate = RT64::UserConfiguration::RefreshRate::Manual;
        s->app->userConfig.refreshRateTarget = 60;
        // LLE triangles are already projected; expanding their vertices again
        // would stretch them. Widescreen is applied by the guest aspect hook.
        s->app->userConfig.aspectRatio = RT64::UserConfiguration::AspectRatio::Original;
        s->app->enhancementConfig.presentation.mode = RT64::EnhancementConfiguration::Presentation::Mode::Console;
        s->app->emulatorConfig.framebuffer.renderToRAM = true;
        if (s->app->setup(thread) != RT64::Application::SetupResult::Success) {
            std::fprintf(stderr, "RT64 initialization failed: %s\n", RT64::GlobalLastError.c_str());
            return nullptr;
        }
        s->ready = true;
        s->app->swapChain->setVsyncEnabled(false);
        s->app->presentQueue->presentWaitEnabled = false;
        s->app->appWindow->sdlWindow = s->window;
        s->controls = recomp_sdl_input_create(s->window, info);
        if (!s->controls)
            return nullptr;
        active = true;
        return s.release();
    } catch (const std::exception& e) {
        std::fprintf(stderr, "RT64 initialization failed: %s\n", e.what());
        return nullptr;
    }
}

void destroy(void *opaque) {
    delete static_cast<Backend *>(opaque);
    active = false;
}

void submit(void *opaque, const uint32_t *words, size_t n, bool) {
    auto& s = *static_cast<Backend *>(opaque);
    const auto start = Clock::now();
    s.full_sync = false;
    if (n) {
        // Drain the previous frame before replacing the private RDRAM mirror.
        s.drain();
        std::memcpy(s.shadow.data(), s.rdram, s.size);
        s.mi = 0;
        if (!s.app->processRecompiledRDP(words, n)) {
            s.fail("RT64 rejected a recompiled RDP batch", 0);
            std::abort();
        }
        s.full_sync = (s.mi & MiDp) != 0;
        if (s.full_sync) {
            // RT64's synchronous native writeback already completed at FULL_SYNC.
            std::memcpy(s.rdram, s.shadow.data(), s.size);
        }
    }
    s.elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
}

bool ready(void *, bool) {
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
    // No framebuffer dimensions exist until the guest has programmed the VI.
    if (!s.vi.width || !(s.vi.y_scale & 0xfff))
        return false;
    s.drain();
    std::memcpy(s.shadow.data(), s.rdram, s.size);
    // Keep SDL events in the common input layer rather than installing RT64's filter.
    int width, height;
    SDL_GetWindowSize(s.window, &width, &height);
    const bool refresh =
        width != s.last_present_width || height != s.last_present_height || s.native_aspect != s.last_present_aspect;
    s.last_present_width = width;
    s.last_present_height = height;
    s.last_present_aspect = s.native_aspect;
    s.app->state->updateScreen(s.app->core.decodeVI(), false, s.native_aspect, refresh);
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
    if (cfg->aspect_update) {
        int width, height;
        SDL_GetWindowSize(s.window, &width, &height);
        const float aspect = s.wide && height > 0 ? std::max(StockAspect, float(width) / height) : StockAspect;
        if (cfg->aspect_update(cfg->aspect_userdata, aspect) && aspect > StockAspect)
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

RecompRumbleOutput rumble_output(void *opaque) {
    return recomp_sdl_input_rumble_output(static_cast<Backend *>(opaque)->controls);
}

const RecompRdpPlugin api = [] {
    RecompRdpPlugin t{};
    t.abi = RECOMP_RDP_ABI_V1;
    t.size = sizeof(t);
    t.name = "RT64 (RDP LLE)";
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
    return t;
}();
} // namespace

extern "C" RECOMP_RDP_EXPORT const RecompRdpPlugin *recomp_rdp_plugin_v1() {
    return &api;
}
