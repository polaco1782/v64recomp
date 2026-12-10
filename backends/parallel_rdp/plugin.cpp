#include "rdp_plugin.h"
#include "../window_fps.h"
#include "rdp_commands.h"
#include "renderer_input.h"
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
#include <string>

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

struct MidpointImage {
    RecompViRegisters vi{};
    std::vector<RDP::RGBA> rgba;
    unsigned width = 0, height = 0;
};

struct Backend {
    GraniteLifetime granite;
    Vulkan::Context context;
    Vulkan::Device device;
    std::unique_ptr<void, Util::AlignedDeleter> staging;
    std::unique_ptr<RDP::CommandProcessor> processor;
    std::unique_ptr<void, Util::AlignedDeleter> mid_staging;
    std::unique_ptr<RDP::CommandProcessor> mid_processor;
    RecompRdpMidpoint midpoint{};
    bool midpoint_pending = false;
    MidpointImage mid_images[RECOMP_RDP_FRAME_SLOTS];
    uint32_t base = 0;
    uint8_t *rdram = nullptr;
    size_t ram_size = 0;
    void (*fail)(const char *, uint32_t) = nullptr;
    uint64_t elapsed = 0;
    bool full_sync = false;
    RecompViRegisters vi{};
    std::vector<RDP::RGBA> rgba;
    unsigned width = 0, height = 0;
    std::vector<RDP::RGBA> next_rgba;
    std::string window_title;
    RecompWindowFps fps{};
    RecompScanoutFrames scanouts{};
    unsigned texture_width = 0, texture_height = 0;

    bool video_open = false;
    SDL_Window *window = nullptr;
    SDL_Renderer *display = nullptr;
    SDL_Texture *texture = nullptr;
    RecompSdlInput *controls = nullptr;

    ~Backend() {
        recomp_sdl_input_destroy(controls);
        if (texture)
            SDL_DestroyTexture(texture);
        if (display)
            SDL_DestroyRenderer(display);
        if (window)
            SDL_DestroyWindow(window);
        if (video_open)
            SDL_QuitSubSystem(SDL_INIT_VIDEO);
        // The processor owns resources in device; the device owns context handles.
        mid_processor.reset();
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
    if (!scale || std::strcmp(scale, "4") == 0)
        flags = RDP::COMMAND_PROCESSOR_FLAG_UPSCALING_4X_BIT;
    else if (std::strcmp(scale, "2") == 0)
        flags = RDP::COMMAND_PROCESSOR_FLAG_UPSCALING_2X_BIT;
    else if (std::strcmp(scale, "1") != 0) {
        std::fprintf(stderr, "RECOMP_PARALLEL_RDP_SCALE must be 1, 2 or 4\n");
        return nullptr;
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
        if (!recomp_rdp_native_rate(info))
            flags |= RDP::COMMAND_PROCESSOR_FLAG_HOST_VISIBLE_HIDDEN_RDRAM_BIT;
        s->processor = std::make_unique<RDP::CommandProcessor>(s->device, s->staging.get(), 0, s->ram_size,
                                                               s->ram_size / 8, flags);
        if (!s->processor->device_is_supported()) {
            std::fprintf(stderr, "Vulkan device does not support paraLLEl-RDP\n");
            return nullptr;
        }

        if (!recomp_rdp_native_rate(info)) {
            s->mid_staging.reset(Util::memalign_calloc(alignment, (s->ram_size + alignment - 1) & ~(alignment - 1)));
            if (!s->mid_staging)
                return nullptr;
            s->mid_processor = std::make_unique<RDP::CommandProcessor>(s->device, s->mid_staging.get(), 0, s->ram_size,
                                                                       s->ram_size / 8, flags);
            if (!s->mid_processor->device_is_supported())
                return nullptr;
        }

        SDL_SetMainReady();
        if (SDL_InitSubSystem(SDL_INIT_VIDEO) != 0)
            return nullptr;
        s->video_open = true;
        s->window =
            SDL_CreateWindow(info->title, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, RECOMP_RDP_WINDOW_WIDTH,
                             RECOMP_RDP_WINDOW_HEIGHT, SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI);
        if (s->window) {
            s->window_title = SDL_GetWindowTitle(s->window);
            // Mouse look uses relative counts; the 640x480 logical size is for scanout.
            SDL_SetHint(SDL_HINT_MOUSE_RELATIVE_SCALING, "0");
            s->display = SDL_CreateRenderer(s->window, -1, SDL_RENDERER_ACCELERATED);
            if (!s->display)
                s->display = SDL_CreateRenderer(s->window, -1, SDL_RENDERER_SOFTWARE);
        }
        s->controls = recomp_sdl_input_create(s->window, info);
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

void update_vi(RDP::CommandProcessor& processor, const RecompViRegisters& v) {
    using Reg = RDP::VIRegister;
    processor.set_vi_register(Reg::Control, v.status);
    processor.set_vi_register(Reg::Origin, v.origin);
    processor.set_vi_register(Reg::Width, v.width);
    processor.set_vi_register(Reg::Intr, v.intr);
    processor.set_vi_register(Reg::VCurrentLine, v.current_line);
    processor.set_vi_register(Reg::Timing, v.burst);
    processor.set_vi_register(Reg::VSync, v.v_sync);
    processor.set_vi_register(Reg::HSync, v.h_sync);
    processor.set_vi_register(Reg::Leap, v.leap);
    processor.set_vi_register(Reg::HStart, v.h_start);
    processor.set_vi_register(Reg::VStart, v.v_start);
    processor.set_vi_register(Reg::VBurst, v.v_burst);
    processor.set_vi_register(Reg::XScale, v.x_scale);
    processor.set_vi_register(Reg::YScale, v.y_scale);
}

bool enqueue(Backend& s, RDP::CommandProcessor& processor, const uint32_t *words, size_t count, bool state_only) {
    bool sync = false;
    for (size_t i = 0; i < count;) {
        const unsigned op = rdp_opcode(words[i]);
        const size_t n = rdp_packet_words(words[i]);
        if (n > count - i) {
            s.fail("truncated paraLLEl-RDP packet", static_cast<uint32_t>(i * 4));
            std::abort();
        }
        bool draw = op <= RDP_CMD_TRI_SHADE_TEX_Z || op == RDP_CMD_FILL_RECT || op == RDP_CMD_TEX_RECT ||
                    op == RDP_CMD_TEX_RECT_FLIP;
        // Reserved N64 opcodes overlap internal paraLLEl control messages.
        if (op >= RDP_CMD_TRI_FILL && !(state_only && draw))
            processor.enqueue_command(static_cast<unsigned>(n), words + i);
        sync |= op == RDP_CMD_FULL_SYNC;
        i += n;
    }
    return sync;
}

void set_midpoint(void *opaque, const RecompRdpMidpoint *frame) {
    auto& s = *static_cast<Backend *>(opaque);
    s.midpoint = *frame;
    s.midpoint_pending = true;
}

void render_midpoint(Backend& s, const uint32_t *native, size_t count) {
    auto& processor = *s.mid_processor;
    std::memcpy(s.mid_staging.get(), s.rdram, s.ram_size);
    if (!s.midpoint_pending) {
        enqueue(s, processor, native, count, true);
        processor.idle();
        return;
    }
    auto frame = s.midpoint;
    s.midpoint_pending = false;
    auto& image = s.mid_images[frame.slot];
    // A raw submission has no frame slot. The shared renderer invalidates
    // its scanout history before dispatching it.
    image.vi = {};
    bool draw = frame.words && s.base && (s.vi.status & 3) >= 2;
    if (draw) {
        // Hidden coverage and the low depth bits are inputs to blending and Z.
        std::memcpy(processor.begin_read_hidden_rdram(), s.processor->begin_read_hidden_rdram(),
                    processor.get_hidden_rdram_size());
        processor.end_write_hidden_rdram();
    }
    // Keep registers and texture loads in step even on stationary frames.
    enqueue(s, processor, draw ? frame.words : native, draw ? frame.count : count, !draw);
    processor.idle();
    if (draw) {
        auto vi = s.vi;
        vi.origin = frame.address + (vi.origin - s.base);
        update_vi(processor, vi);
        processor.scanout_sync(image.rgba, image.width, image.height);
        if (image.width && image.height)
            image.vi = s.vi;
    }
}

void submit(void *opaque, const uint32_t *words, size_t word_count, bool) {
    auto& s = *static_cast<Backend *>(opaque);
    const auto start = Clock::now();
    s.full_sync = false;
    if (word_count) {
        if (s.mid_processor)
            render_midpoint(s, words, word_count);
        std::memcpy(s.staging.get(), s.rdram, s.ram_size);
        s.full_sync = enqueue(s, *s.processor, words, word_count, false);
        s.processor->idle();
        std::memcpy(s.rdram, s.staging.get(), s.ram_size);
        recomp_scanout_completed(&s.scanouts, words, word_count);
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
    static_cast<Backend *>(opaque)->base = base;
    static_cast<Backend *>(opaque)->vi = regs ? *regs : RecompViRegisters{};
}

void display(Backend& s) {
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
    recomp_window_fps(&s.fps, s.window, s.window_title.c_str(), recomp_scanout_presented(&s.scanouts));
}

bool present(void *opaque) {
    auto& s = *static_cast<Backend *>(opaque);
    if ((s.vi.status & 3) >= 2) {
        std::memcpy(s.staging.get(), s.rdram, s.ram_size);
        update_vi(*s.processor, s.vi);
        s.processor->scanout_sync(s.next_rgba, s.width, s.height);
    } else {
        s.next_rgba.clear();
        s.width = s.height = 0;
    }
    recomp_scanout_native(&s.scanouts, s.base ? s.base : s.vi.origin, s.width, s.height, s.next_rgba.data(),
                          s.rgba.data());
    s.rgba.swap(s.next_rgba);
    s.processor->begin_frame_context();
    display(s);
    return false;
}

bool present_midpoint(void *opaque, unsigned slot) {
    auto& s = *static_cast<Backend *>(opaque);
    auto& image = s.mid_images[slot];
    if (!recomp_rdp_same_scanout(&image.vi, &s.vi))
        return false;
    s.rgba.swap(image.rgba);
    s.width = image.width;
    s.height = image.height;
    recomp_scanout_midpoint(&s.scanouts);
    s.processor->begin_frame_context();
    display(s);
    return true;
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
    if (!recomp_sdl_input_events(s.controls, nullptr, nullptr))
        return false;
    const auto *config = recomp_sdl_input_config(s.controls);
    if (config->aspect_update)
        config->aspect_update(config->aspect_userdata, 4.0f / 3.0f);
    recomp_sdl_input_read(s.controls, false, pad);
    return true;
}

void configure_input(void *opaque, const RecompRdpInputConfig *config) {
    recomp_sdl_input_configure(static_cast<Backend *>(opaque)->controls, config);
}

RecompMouseFrame mouse_frame(void *opaque) {
    return recomp_sdl_input_mouse_frame(static_cast<Backend *>(opaque)->controls);
}

RecompCameraStick camera_stick(void *opaque) {
    return recomp_sdl_input_camera_stick(static_cast<Backend *>(opaque)->controls);
}

RecompRumbleOutput rumble_output(void *opaque) {
    return recomp_sdl_input_rumble_output(static_cast<Backend *>(opaque)->controls);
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
    table.mouse_frame = mouse_frame;
    table.camera_stick = camera_stick;
    table.rumble_output = rumble_output;
    table.set_midpoint = set_midpoint;
    table.present_midpoint = present_midpoint;
    return table;
}();
} // namespace

extern "C" RECOMP_RDP_EXPORT const RecompRdpPlugin *recomp_rdp_plugin_v1() {
    return &api;
}
