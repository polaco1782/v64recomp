# RDP backends

The default is the built-in GLES3 renderer (WebGL 2 in the browser). Desktop games
can opt into a native module without changing the recompiled game or RSP:

```sh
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

## Build and install desktop plugins

The desktop script puts `gles3.so` and `parallel-rdp.so` (or the corresponding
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

A direct CMake game build produces the game and the GLES module without fetching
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

## Interface and RT64

[`include/rdp_plugin.h`](../include/rdp_plugin.h) defines the versioned C table
returned by `recomp_rdp_plugin_v1`. The runtime owns the RSP program and passes
raw 32-bit RDP words to the selected backend, whether they came from a
recompiled microcode or direct DPC DMA. It also owns the VI snapshot and the
guest interrupts: SP completion is posted first, and DP completion follows
only for a collected batch with FULL_SYNC and visible RDRAM writes.

An RT64 module should enter at its
[LLE `Interpreter::processRDPLists`](https://github.com/rt64/rt64/blob/main/src/hle/rt64_interpreter.cpp),
not its HLE microcode/GBI interpretation. The current Application-level entry
takes addresses into a memory area; an adapter needs a bounded word-span
entry (or a bridge at the interpreter level), plus RDRAM writeback/queue
coherency and VI presentation. RT64 must not take over SP/DP delivery from the
v64recomp core.

## ROM-free smoke test

```sh
bin=build/rdp/bin
SDL_VIDEODRIVER=offscreen RECOMP_GLES2_TEXTURE_EDITOR=0 \
  "$bin/recomp_check_rdp_plugin" test-gles.ppm --rdp gles3.so
SDL_VIDEODRIVER=offscreen \
  "$bin/recomp_check_rdp_plugin" test-parallel.ppm --rdp parallel-rdp.so
```

The test submits a raw RDP list with FULL_SYNC, verifies the color image in
RDRAM and an untouched sentinel, and checks the center pixel after VI
presentation. A subsequent list without FULL_SYNC must not report a sync.
