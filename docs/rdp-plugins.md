# RDP backends

The default is the built-in GLES3 renderer (WebGL 2 in the browser). Desktop games
can opt into a native module without changing the recompiled game or RSP:

```sh
./duke-us --rdp software
./duke-us --rdp gles3.so
./duke-us --rdp parallel-rdp.so
./duke-us --rdp ./plugins/parallel-rdp.so
./duke-us --rdp builtin
```

Use `.dll` on Windows. A bare filename is resolved next to the game executable;
paths with a directory are used as supplied. An explicitly requested module
that can't load, rejects the ABI or fails to initialize is an error, not a silent
fallback. Modules run native code inside the game process; only load ones you
trust. The browser has no dynamic loader. The GLES module must come from the
same v64recomp build as the game; it uses a separate, private host bridge for
features such as cheats and texture editing.

For a desktop executable with no GLES renderer linked in, configure with
`-DRECOMP_GLES_BUILTIN=OFF`. With no flag it loads the adjacent `gles3` module;
`--rdp builtin` is unavailable in that build. This option does not affect WASM,
which always links its GLES renderer and never builds a module.

## Software rendering

Run a desktop game with `--rdp software`. The game loads the adjacent `software.so`
(`software.dll` on Windows). A CPU worker rasterizes graphics tasks while the game
continues running. The worker reads a snapshot of guest memory. At task completion
the main thread publishes the color and depth bytes the RDP wrote, then delivers
the DP event for a full sync. Direct DPC submissions remain synchronous.
Set `RECOMP_SOFTWARE_RENDER_THREAD=0` to run drawing and frame filtering on the main thread.

The rasterizer point-samples native texels from TMEM and writes native-resolution
color and depth pixels to guest RDRAM.
A second worker applies HQ2x to changed VI frames at twice their native width and
height. SDL presents the most recently filtered frame on the main thread. If the
filter is busy, the window repeats the previous frame. Debug captures contain the
displayed frame. Headless
runs can use `SDL_VIDEODRIVER=dummy`.

Press **F6** to cycle from full rendering through colored wireframes and solid
colored polygons, then back to full rendering. Textured surfaces keep a color
keyed to their texture image. Untextured draws use their fill or shading color.
Wireframes outline individual primitives against black, including adjacent
primitives that share a material.

The rasterizer supports fill and textured rectangles, shaded and perspective-textured
triangles, TMEM tile/block and palette loads, basic one- and two-cycle color
combining, alpha blending and depth compare/update. The rasterizer uses one
coverage sample per pixel and progressive VI scanout. Hardware coverage and
depth-delta rules, texture LOD and hardware three-point filtering, YUV conversion, dither and VI
postprocessing are outside this mode's current scope.

## Build and install desktop plugins

The desktop script puts `gles3.so`, `software.so` and `parallel-rdp.so` (or the corresponding
`.dll` files) next to every game in `build/<game>-release/bin/` or
`build/<game>-debug/bin/`. It fetches the pinned paraLLEl-RDP source once, then
shares the native Vulkan plugin build across games and configurations. No plugin
is fetched, built or installed for `--wasm`.

```sh
python3 tools/build.py quake-us --release
./build/quake-us-release/bin/quake-us --rdp parallel-rdp.so
```

Use `--parallel-rdp-source DIR` (or `RECOMP_PARALLEL_RDP_SOURCE_DIR`) to reuse a
recursive checkout. Use `--without-parallel-rdp` to skip Vulkan in an offline
build. Neither option changes the built-in renderer. The old `--gles` flag still
works as an alias for `--desktop`, but build directory names no longer contain
`-gles`. Existing build directories are not moved.

### Manual CMake build

A direct CMake game build produces the game and the GLES and software modules without fetching
dependencies. To build the Vulkan module manually, use the pinned upstream
revision:

```sh
git clone https://github.com/Themaister/parallel-rdp.git /path/to/parallel-rdp
git -C /path/to/parallel-rdp checkout 1cecd042b2619bc505c12bfdc713808386f2b54d
git -C /path/to/parallel-rdp submodule update --init --recursive
cmake -S . -B build/rdp -G Ninja -DRECOMP_GAME=none -DRECOMP_BUILD_GRAPHICS=ON \
  -DRECOMP_BUILD_PARALLEL_RDP=ON -DRECOMP_PARALLEL_RDP_SOURCE_DIR=/path/to/parallel-rdp
cmake --build build/rdp --target recomp_rdp_parallel_module recomp_check_rdp_plugin
```

Use the desired game in place of `none` to build it in the same directory. The
module embeds its shader sources, so moving the module does not require the
upstream checkout at runtime. Shader and pipeline caches are in-memory. It
still needs a compatible Vulkan driver; see
[paraLLEl-RDP's requirements](https://github.com/Themaister/parallel-rdp#vulkan-driver-requirements).
Keep the accompanying files in `bin/licenses/` when redistributing.

The paraLLEl-RDP backend defaults to native 1× scale. It uses blocking RDP
execution and an aligned RDRAM mirror with explicit writeback. It uses
paraLLEl-RDP's VI scanout and copies the resulting image to an SDL texture. This
costs extra memory transfers and is not the low-latency presentation path.
GLES3 and paraLLEl-RDP share keyboard, gamepad, WASD, and relative mouse
controls, including game-specific menu mappings and Escape/F4 to release or
recapture when mouse controls are enabled. Both support frame captures. GLES-specific
texture editing, cheats, effects and widescreen are not part of paraLLEl-RDP.

### Internal resolution

Try 2× first, or 4× if your GPU can handle the extra work:

```sh
RECOMP_PARALLEL_RDP_SCALE=2 ./build/quake-us-release/bin/quake-us --rdp parallel-rdp.so
RECOMP_PARALLEL_RDP_SCALE=4 ./build/quake-us-release/bin/quake-us --rdp parallel-rdp.so
```

The scale raises the RDP rendering and VI scanout resolution, not just the
window size. It leaves aspect ratio and the game's VI filters unchanged. The
native rendering pass still supplies guest-visible RDRAM; smaller off-screen
buffers and some UI draws may still use native resolution. 4× is more
expensive, especially with software Vulkan. Set the value to `1` or leave it
unset to use native resolution. This variable does not affect GLES or WASM.

## Interface

[`include/rdp_plugin.h`](../include/rdp_plugin.h) defines the versioned C table
returned by `recomp_rdp_plugin_v1`. The runtime checks each graphics OSTask's
microcode against the game profile. A renderer can accept the task's original
display list through the optional `submit_display_list` callback. Otherwise
the runtime executes the generated RSP program and passes its raw 32-bit RDP
words to the renderer. The runtime owns the VI snapshot and guest interrupts.
For a graphics OSTask it posts SP completion first. A CPU
call to `osDpSetNextBuffer` submits an independent command list and leaves
VI scanout under the game's VI manager. Both paths post DP completion after
a batch containing FULL_SYNC has written its results to RDRAM.

The game window shows the backend and graphics mode, for example
`Quake 64 [RT64] HLE`. HLE means the backend accepted the original display
list. LLE means the runtime executed the graphics RSP or submitted raw RDP
commands. Backends that support both modes show the first mode when graphics
work arrives and update the title whenever the path changes.

## RT64 from the v64recomp fork

The optional RT64 plugin uses the
[polaco1782/rt64 fork](https://github.com/polaco1782/rt64/tree/v64recomp),
based on `07fb593` plus the raw-RDP and native-aspect changes in the
`v64recomp-lle-plugin` branch. Point the script to that patched checkout with
its submodules initialized:

```sh
python3 tools/build.py quake-us --release --rt64-source ../rt64-v64
./build/quake-us-release/bin/quake-us --rdp rt64.so
```

The script picks up patched checkouts at `third_party/rt64` or `../rt64-v64`
automatically for all desktop games. For another location, set
`RECOMP_RT64_SOURCE_DIR` in the shell. Use `--without-rt64` to skip it. For
direct CMake builds, use `-DRECOMP_BUILD_RT64=ON` and
`-DRECOMP_RT64_SOURCE_DIR=/path/to/rt64-v64`. The script caches RT64 separately
from paraLLEl-RDP. No RT64 dependency is fetched for a regular build or for
WASM. The Linux module uses X11/XWayland and Vulkan.

RT64 recognizes supported microcodes by their task text and data. Its GBI
interpreter reads the original display list from guest RDRAM, preserving the
projection and model matrices used to interpolate consecutive game frames.
GoldenEye's Fast3D handler also decodes its packed background triangles.
An OSTask with an unsupported initial microcode or unrecognized bootstrap
goes through the generated RSP. Games that resume or single-step the halted
SP also use the generated RSP to preserve its execution state. When a display list requests a microcode
switch, RT64 checks the new program before continuing. An invalid or
unsupported switch stops with its RDRAM address, since earlier commands in the
list may already have written to memory. Direct DPC submissions always use
RT64's raw RDP interpreter. Set `RECOMP_RT64_GBI=0` to
use the generated graphics RSP for every task. Both paths publish DP completion
after FULL_SYNC and native framebuffer writeback. RT64 parses commands on the
host thread while the guest is parked. Its rendering and presentation workers
use snapshots owned by their queues. An 8 MiB game supplies RDRAM directly.
A 4 MiB game uses a padded 8 MiB mirror for RT64's address space and copies
the installed memory back after FULL_SYNC. VI presentation refreshes only the
scanout and tracked framebuffer span in that mirror.
RT64 uses the same SDL WASD, mouse and gamepad code as the other modules.
It defaults to 4× internal resolution and a 60 Hz presentation target. It
requests 4× MSAA and uses bilinear texture filtering and resolution-scaled
texture LOD, matching the original RT64 backend's image settings. The
target is limited by the display, rendering cost and RT64's interpolation
eligibility; it does not change guest timing. Set `RECOMP_RT64_SCALE=1` (or
another integer from 1 to 8) to change the internal scale.

Widening the window requests widescreen automatically; F7 toggles it. When a
game's aspect hook accepts the current view (GoldenEye, Banjo-Kazooie, Ocarina
of Time and Majora's Mask have hooks), RT64 fits the already-anamorphic guest
image to a wide viewport. Other views use their original 4:3 framing by default.
GoldenEye's Deck launcher sets `RECOMP_RT64_FULLSCREEN=1` to start at the
display's native resolution and aspect. Its menus retain their 4:3 framing.
The Ocarina of Time Deck launcher sets `RECOMP_RT64_FILL_SCREEN=1` to open RT64
fullscreen and fit those 4:3 frames across the panel as well. F7 switches back
to 4:3. Set the variable to `0` to start in a resizable window with the original
framing for menus and fixed-camera scenes. Raw LLE triangles cannot restore
geometry previously clipped by the guest. RT64 diagnostic PPM captures read
native VI RDRAM. To inspect the displayed aspect ratio, capture the window.

## ROM-free smoke test

```sh
bin=build/rdp/bin
SDL_VIDEODRIVER=dummy "$bin/recomp_check_rdp_plugin" test-software.ppm --rdp software
SDL_VIDEODRIVER=offscreen RECOMP_GLES2_TEXTURE_EDITOR=0 \
  "$bin/recomp_check_rdp_plugin" test-gles.ppm --rdp gles3.so
SDL_VIDEODRIVER=offscreen \
  "$bin/recomp_check_rdp_plugin" test-parallel.ppm --rdp parallel-rdp.so
SDL_VIDEODRIVER=x11 \
  "$bin/recomp_check_rdp_plugin" test-rt64.ppm --rdp rt64.so
```

The test submits a raw RDP list with FULL_SYNC, verifies the color image in
RDRAM and an untouched sentinel, and checks the center pixel after VI
presentation. A subsequent list without FULL_SYNC must not report a sync.
