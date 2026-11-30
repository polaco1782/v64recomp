#include "rdp_plugin.h"
#include "aligned_alloc.hpp"
#include "context.hpp"
#include "device.hpp"
#include "filesystem.hpp"
#include "global_managers_init.hpp"
#include "rdp_device.hpp"
#include <SDL.h>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <memory>

namespace {
using Clock = std::chrono::steady_clock;

bool granite_active;

struct GraniteLifetime {
    bool initialized = false;

    ~GraniteLifetime() {
        if (initialized) {
            Granite::Global::deinit();
            granite_active = false;
        }
    }
};

struct Backend {
    GraniteLifetime granite;
    Vulkan::Context context;
    Vulkan::Device device;
    std::unique_ptr<void, Util::AlignedDeleter> staging;
    std::unique_ptr<RDP::CommandProcessor> processor;
    uint8_t *rdram = nullptr;
    size_t ram_size = 0;
    void (*fail)(const char *, uint32_t) = nullptr;
    uint64_t elapsed = 0;
    bool full_sync = false;
    RecompViRegisters vi{};
    std::vector<RDP::RGBA> rgba;
    unsigned width = 0, height = 0;
    unsigned texture_width = 0, texture_height = 0;

    bool video_open = false;
    SDL_Window *window = nullptr;
    SDL_Renderer *display = nullptr;
    SDL_Texture *texture = nullptr;
    RecompInput *controls = nullptr;
    RecompRdpInputConfig input_config{};
    RecompCameraStick camera{};

    ~Backend() {
        recomp_input_destroy(controls);
        if (texture)
            SDL_DestroyTexture(texture);
        if (display)
            SDL_DestroyRenderer(display);
        if (window)
            SDL_DestroyWindow(window);
        if (video_open)
            SDL_QuitSubSystem(SDL_INIT_VIDEO);
        // The processor owns resources in device; the device owns context handles.
        processor.reset();
    }
};

bool install_shaders(Granite::Filesystem& files) {
    files.register_protocol("rdp", std::make_unique<Granite::ScratchFilesystem>());
    files.register_protocol("builtin", std::make_unique<Granite::ScratchFilesystem>());
    // Do not read or write Granite's default cache in the build directory.
    files.register_protocol("cache", std::make_unique<Granite::ScratchFilesystem>());

    static const struct {
        const char *path;
        const char *source;
    } sources[] = {

#include "parallel_rdp_shaders.inc"
    };
    for (const auto& shader : sources)
        if (!files.write_string_to_file(shader.path, shader.source))
            return false;
    return true;
}

void *create(const RecompRdpCreateInfo *info) {
    if (granite_active || !info->rdram || (info->rdram_size != 0x400000 && info->rdram_size != 0x800000)) {
        std::fprintf(stderr, "paraLLEl-RDP requires one active instance and 4 or 8 MiB of RDRAM\n");
        return nullptr;
    }
    RDP::CommandProcessorFlags flags{};
    const char *scale = std::getenv("RECOMP_PARALLEL_RDP_SCALE");
    if (scale && std::strcmp(scale, "1") != 0) {
        if (std::strcmp(scale, "2") == 0)
            flags = RDP::COMMAND_PROCESSOR_FLAG_UPSCALING_2X_BIT;
        else if (std::strcmp(scale, "4") == 0)
            flags = RDP::COMMAND_PROCESSOR_FLAG_UPSCALING_4X_BIT;
        else {
            std::fprintf(stderr, "RECOMP_PARALLEL_RDP_SCALE must be 1, 2 or 4\n");
            return nullptr;
        }
    }

    try {
        auto s = std::make_unique<Backend>();
        Granite::Global::init(Granite::Global::MANAGER_FEATURE_FILESYSTEM_BIT);
        s->granite.initialized = granite_active = true;
        auto *files = GRANITE_FILESYSTEM();
        if (!files || !install_shaders(*files) || !Vulkan::Context::init_loader(nullptr))
            return nullptr;
        Vulkan::Context::SystemHandles handles{};
        handles.filesystem = files;
        s->context.set_system_handles(handles);
        if (!s->context.init_instance_and_device(nullptr, 0, nullptr, 0))
            return nullptr;
        s->device.set_context(s->context);

        // The runtime's malloc-backed RAM is not guaranteed to satisfy Vulkan
        // import alignment. Keep a private, aligned mirror for the first version.
        const auto& features = s->device.get_device_features();
        const size_t alignment = features.supports_external_memory_host
                                     ? features.host_memory_properties.minImportedHostPointerAlignment
                                     : 4096;
        s->ram_size = info->rdram_size;
        s->rdram = info->rdram;
        s->fail = info->fail;
        s->staging.reset(Util::memalign_calloc(alignment, (s->ram_size + alignment - 1) & ~(alignment - 1)));
        if (!s->staging)
            return nullptr;
        // Keep the native RDP pass for guest-visible RDRAM and texture feedback.
        // Supersampled readback replaces that pass with a resolved upscaled image.
        s->processor = std::make_unique<RDP::CommandProcessor>(s->device, s->staging.get(), 0, s->ram_size,
                                                               s->ram_size / 8, flags);
        if (!s->processor->device_is_supported()) {
            std::fprintf(stderr, "Vulkan device does not support paraLLEl-RDP\n");
            return nullptr;
        }

        SDL_SetMainReady();
        if (SDL_InitSubSystem(SDL_INIT_VIDEO) != 0)
            return nullptr;
        s->video_open = true;
        s->window = SDL_CreateWindow(info->title, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, 960, 720,
                                     SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI);
        if (s->window) {
            s->display = SDL_CreateRenderer(s->window, -1, SDL_RENDERER_ACCELERATED);
            if (!s->display)
                s->display = SDL_CreateRenderer(s->window, -1, SDL_RENDERER_SOFTWARE);
        }
        s->controls = recomp_input_create();
        if (!s->display || !s->controls) {
            std::fprintf(stderr, "paraLLEl-RDP: SDL presentation setup failed: %s\n", SDL_GetError());
            return nullptr;
        }
        return s.release();
    } catch (const std::exception& e) {
        std::fprintf(stderr, "paraLLEl-RDP initialization failed: %s\n", e.what());
        return nullptr;
    }
}

void destroy(void *opaque) {
    delete static_cast<Backend *>(opaque);
}

size_t packet_words(unsigned op) {
    constexpr size_t triangle_words[] = {8, 12, 24, 28, 24, 28, 40, 44};
    if (op >= 0x08 && op <= 0x0f)
        return triangle_words[op - 0x08];
    return op == 0x24 || op == 0x25 ? 4 : 2;
}

void submit(void *opaque, const uint32_t *words, size_t word_count, bool) {
    auto& s = *static_cast<Backend *>(opaque);
    const auto start = Clock::now();
    s.full_sync = false;
    // submit runs on the owner before the guest can resume. Blocking here
    // preserves texture DMA reads and avoids overwriting later CPU writes.
    if (word_count) {
        std::memcpy(s.staging.get(), s.rdram, s.ram_size);
        for (size_t offset = 0; offset < word_count;) {
            const unsigned op = (words[offset] >> 24) & 0x3f;
            const size_t count = packet_words(op);
            if (count > word_count - offset) {
                s.fail("truncated paraLLEl-RDP packet", static_cast<uint32_t>(offset * 4));
                std::abort();
            }
            // 0x01-0x04 are reserved on the N64 but are internal control
            // messages in paraLLEl-RDP. Never enqueue guest words as those.
            if (op >= 0x08)
                s.processor->enqueue_command(static_cast<unsigned>(count), words + offset);
            s.full_sync |= op == 0x29;
            offset += count;
        }
        // idle waits for the command ring, Vulkan and the non-coherent
        // writeback worker. The core raises DP_DONE only after the copy back.
        s.processor->idle();
        std::memcpy(s.rdram, s.staging.get(), s.ram_size);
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

void set_vi(void *opaque, const RecompViRegisters *regs, uint32_t) {
    static_cast<Backend *>(opaque)->vi = regs ? *regs : RecompViRegisters{};
}

void update_vi(Backend& s) {
    const auto& v = s.vi;
    using Reg = RDP::VIRegister;
    s.processor->set_vi_register(Reg::Control, v.status);
    s.processor->set_vi_register(Reg::Origin, v.origin);
    s.processor->set_vi_register(Reg::Width, v.width);
    s.processor->set_vi_register(Reg::Intr, v.intr);
    s.processor->set_vi_register(Reg::VCurrentLine, v.current_line);
    s.processor->set_vi_register(Reg::Timing, v.burst);
    s.processor->set_vi_register(Reg::VSync, v.v_sync);
    s.processor->set_vi_register(Reg::HSync, v.h_sync);
    s.processor->set_vi_register(Reg::Leap, v.leap);
    s.processor->set_vi_register(Reg::HStart, v.h_start);
    s.processor->set_vi_register(Reg::VStart, v.v_start);
    s.processor->set_vi_register(Reg::VBurst, v.v_burst);
    s.processor->set_vi_register(Reg::XScale, v.x_scale);
    s.processor->set_vi_register(Reg::YScale, v.y_scale);
}

bool present(void *opaque) {
    auto& s = *static_cast<Backend *>(opaque);
    if ((s.vi.status & 3) >= 2) {
        std::memcpy(s.staging.get(), s.rdram, s.ram_size);
        update_vi(s);
        s.processor->scanout_sync(s.rgba, s.width, s.height);
    } else {
        s.rgba.clear();
        s.width = s.height = 0;
    }
    s.processor->begin_frame_context();

    if (SDL_RenderClear(s.display) != 0) {
        s.fail("paraLLEl-RDP presentation clear failed", 0);
        std::abort();
    }
    if (s.width && s.height) {
        if (!s.texture || s.texture_width != s.width || s.texture_height != s.height) {
            if (s.texture)
                SDL_DestroyTexture(s.texture);
            s.texture = SDL_CreateTexture(s.display, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STREAMING,
                                          static_cast<int>(s.width), static_cast<int>(s.height));
            s.texture_width = s.width;
            s.texture_height = s.height;
            SDL_RenderSetLogicalSize(s.display, 640, 480); // VI dots can have non-square pixels.
        }
        if (!s.texture || SDL_UpdateTexture(s.texture, nullptr, s.rgba.data(), static_cast<int>(s.width * 4)) != 0 ||
            SDL_RenderCopy(s.display, s.texture, nullptr, nullptr) != 0) {
            s.fail("paraLLEl-RDP presentation failed", 0);
            std::abort();
        }
    }
    SDL_RenderPresent(s.display);
    return false;
}

bool capture(void *opaque, const char *path) {
    const auto& s = *static_cast<Backend *>(opaque);
    FILE *file = std::fopen(path, "wb");
    if (!file)
        return false;
    const unsigned width = s.width ? s.width : 1, height = s.height ? s.height : 1;
    bool ok = std::fprintf(file, "P6\n%u %u\n255\n", width, height) > 0;
    const unsigned char black[3]{};
    if (s.rgba.empty())
        ok &= std::fwrite(black, sizeof(black), 1, file) == 1;
    else {
        std::vector<uint8_t> rgb(s.rgba.size() * 3);
        for (size_t i = 0; i < s.rgba.size(); ++i) {
            rgb[3 * i + 0] = s.rgba[i].r;
            rgb[3 * i + 1] = s.rgba[i].g;
            rgb[3 * i + 2] = s.rgba[i].b;
        }
        ok &= std::fwrite(rgb.data(), 1, rgb.size(), file) == rgb.size();
    }
    return std::fclose(file) == 0 && ok;
}

bool input(void *opaque, RecompPad *pad) {
    auto& s = *static_cast<Backend *>(opaque);
    SDL_Event event;
    while (SDL_PollEvent(&event)) {
        if (event.type == SDL_QUIT || (event.type == SDL_KEYDOWN && event.key.keysym.scancode == SDL_SCANCODE_F10))
            return false;
        if (event.type == SDL_DROPFILE || event.type == SDL_DROPTEXT)
            SDL_free(event.drop.file);
        if (event.type == SDL_KEYDOWN && s.input_config.fov_adjust &&
            (event.key.keysym.scancode == SDL_SCANCODE_KP_PLUS || event.key.keysym.scancode == SDL_SCANCODE_KP_MINUS))
            s.input_config.fov_adjust(event.key.keysym.scancode == SDL_SCANCODE_KP_PLUS ? 1 : -1);
    }
    if (s.input_config.aspect_update)
        s.input_config.aspect_update(s.input_config.aspect_userdata, 4.0f / 3.0f);
    *pad = {};
    pad->connected = true;
    s.camera = {};
    if (!(SDL_GetWindowFlags(s.window) & SDL_WINDOW_INPUT_FOCUS))
        return true;
    const auto *keys = SDL_GetKeyboardState(nullptr);
    const auto& cfg = s.input_config;
    recomp_input_keyboard_stick(pad, keys, cfg.keyboard_c_buttons, cfg.wasd_stick || cfg.mouse_enabled);

    static constexpr struct {
        SDL_Scancode key;
        uint16_t button;
    } standard[] = {
        {SDL_SCANCODE_X, 0x4000}, {SDL_SCANCODE_Z, 0x2000}, {SDL_SCANCODE_TAB, 0x1000},
        {SDL_SCANCODE_C, 0x20},   {SDL_SCANCODE_V, 0x10},   {SDL_SCANCODE_I, 8},
        {SDL_SCANCODE_K, 4},      {SDL_SCANCODE_J, 2},      {SDL_SCANCODE_L, 1},
    };

    for (const auto& binding : standard)
        if (keys[binding.key])
            pad->buttons |= binding.button;
    if (keys[SDL_SCANCODE_RETURN])
        pad->buttons |= cfg.menu_confirm ? cfg.menu_confirm : 0x8000;
    if (cfg.menu_confirm) {
        if (keys[SDL_SCANCODE_W] || keys[SDL_SCANCODE_UP])
            pad->buttons |= 0x0800;
        if (keys[SDL_SCANCODE_S] || keys[SDL_SCANCODE_DOWN])
            pad->buttons |= 0x0400;
        if (keys[SDL_SCANCODE_A] || keys[SDL_SCANCODE_LEFT])
            pad->buttons |= 0x0200;
        if (keys[SDL_SCANCODE_D] || keys[SDL_SCANCODE_RIGHT])
            pad->buttons |= 0x0100;
    }
    recomp_input_poll(s.controls, pad, cfg.gamepad_camera ? &s.camera : nullptr);
    return true;
}

void configure_input(void *opaque, const RecompRdpInputConfig *config) {
    static_cast<Backend *>(opaque)->input_config = *config;
}

RecompCameraStick camera_stick(void *opaque) {
    return static_cast<Backend *>(opaque)->camera;
}

const RecompRdpPlugin api = [] {
    RecompRdpPlugin table{};
    table.abi = RECOMP_RDP_ABI_V1;
    table.size = sizeof(table);
    table.name = "paraLLEl-RDP";
    table.create = create;
    table.destroy = destroy;
    table.submit = submit;
    table.ready = ready;
    table.collect = collect;
    table.full_sync = full_sync;
    table.set_vi = set_vi;
    table.present = present;
    table.capture = capture;
    table.input = input;
    table.set_input_config = configure_input;
    table.camera_stick = camera_stick;
    return table;
}();
} // namespace

extern "C" RECOMP_RDP_EXPORT const RecompRdpPlugin *recomp_rdp_plugin_v1() {
    return &api;
}
