# Native debugging

## Shared performance timing

The shared desktop pacer honors the host presentation deadline between guest
fiber dispatches. Timer, VI, AI and RSP receipts are still polled on the owner
thread. When the process falls a full display slot behind, it rebases the host
presentation clock instead of drawing a burst to repay old deadlines. This
does not alter guest clock rates, priorities, interrupt ordering, or audio
sample rates. A native task already in progress can still finish after that
deadline, and an external workload can still exhaust CPU or GPU time.

For load-related glitches, compare a normal run and a run with the usual
background activity using separate timing CSVs. In Debug, also use
`--audio-trace FILE` to compare queued audio and observed underruns. Measure
under the same renderer, resolution and scene; a frame drop alone does not
identify an audio, CPU scheduler or graphics bottleneck.

Set `RECOMP_TIMING` to a new CSV filename before launching any game in Debug or
Release. Its parent directory must exist; existing reports are never replaced.
Recording is off by default. CSV creation/header errors warn and disable profiling
without preventing the game from starting. Later CSV write errors also disable
profiling; existing reports remain untouched. Remove `RECOMP_TIMING` to stop
requesting profiling in subsequent launches. Rebuild after changing the timing
implementation.
For the current Quake II slowdown investigation:

```powershell
$env:RECOMP_TIMING = "build/quake2-debug-$(Get-Date -Format yyyyMMdd-HHmmss).csv"
.\build\bin\Debug\quake2-us.exe
Remove-Item Env:RECOMP_TIMING
```

Spend several seconds in a smooth area and then the slow area before closing
normally. The CSV is flushed about once per second and receives a final partial
window on shutdown. Repeat in Release with a different filename for comparison.
No ROM data, RAM contents or input events are recorded.

Each row contains `elapsed_s`, `window_ms`, `logical_cpus`, `cpu_cores`, and a
`*_count` / `*_ms` pair for each category below. Values are window deltas, not
lifetime totals. Divide a count by `window_ms / 1000` to obtain its rate.
`cpu_cores` is total process CPU time divided by wall time, including backend
workers: 1.0 means one logical CPU's worth of work, not 1% machine usage. On a
16-thread system, 1.0 is roughly 6.25% total CPU. A value of -1 means unavailable.

| Category | What it measures |
| --- | --- |
| `dispatch` | Guest scheduler resumptions; count only. |
| `checkpoint` | Due checkpoint actions, not skipped loop checks; count only. |
| `context_sync` | Wall time serializing guest thread contexts and queues. |
| `guest_run` | Wall time executing a guest fiber until it yields or requests a main-stack callback, including local stack-switch overhead. This is **not** isolated guest CPU time. |
| `host_callback` | Native services invoked through the guest-to-owner callback path. |
| `graphics` | Display-list processing and submission, including render submission and synchronization. This is **not** GPU execution time. |
| `graphics_cpu` | Calling-thread CPU time during graphics submission; excludes blocked time, render workers and GPU execution. Windows CPU accounting is coarse, so compare multi-second totals. A zero count means no valid CPU sample. |
| `present` | Presentation preparation in the renderer. |
| `audio` | Native DSP synthesis. |
| `sleep` | Sleeps requested by the shared frame-pacing helper. |
| `display` | Host presentation calls, including calls that repeat the same framebuffer. |
| `vi_swap` | Guest framebuffer address changes selected for visible scanout by the emulated VI manager. Use this to measure drawing cadence in double- or triple-buffered games. |

Categories overlap: graphics/audio can be inside host callbacks, and guest-side
context synchronization can be inside `guest_run`. Do not sum them as exclusive
frame costs. Long spans are charged when they finish, so a window can exceed
1000 ms in a category. RT64 swaps asynchronously and can draw several frames
from one host presentation call. Its window title measures its swap-chain draw
rate. Games with custom pacing outside the shared helper do not contribute to
`sleep`.

High handoff counts and context time suggest scheduler overhead; high graphics
or presentation time suggests renderer processing/backpressure; high process
CPU with long guest waits suggests CPU work but does not identify a particular
guest function. Low CPU usage alone does not distinguish a game wait from a GPU
or synchronization wait. Use this report to choose a targeted profiler or
experiment, not as proof of a bottleneck. Enabling timing adds clock reads at
service boundaries and periodic CSV writes; it does not time every instruction
or alter checkpoint intervals, game speed, simulation, or graphics settings.

## Debugger and diagnostics

For a new game, start with [adding a ROM and debugging a new port](adding-a-rom.md).
It covers mapping discovery, missing host/guest symbols, GDB, memory corruption
and the shared diagnostic scripts under `tools/`.

Configure and build with `python3 tools/build.py <game> --debug`. The binary is
`build/<game>-debug/bin/<game>`; use `--help` for options. Both configurations
compile `games/<game>/main.c`; generated sources live under the build's
`generated/` directory. Both use the same named command-line options.

Linux Release builds move debug sections into a compressed `<game>.debug`
sidecar beside the executable and add a `.gnu_debuglink`. GDB and compatible
address resolvers can use that matching file for source locations. Keep the
sidecar with build artifacts; copying only the executable is sufficient to run
the game. The native symbol table, dynamic exports and unwind information remain
in the executable for crash reports, profiling and live repair. Debug retains
its embedded debug information; MSVC uses PDB files in both configurations.
Disable separation with `-DRECOMP_SEPARATE_DEBUG_INFO=OFF` when needed.
Both Linux modes explicitly link as PIE; the profiler and crash resolver account
for the module's runtime relocation base.

Debug builds automatically print timestamped diagnostics to stderr: game and ROM
identity, boot/code loads, native OS hook entry arguments and caller addresses,
thread creation/start/stop/exit and priority changes, scheduling and queue waits,
event bindings, controller setup, ROM DMA, RSP tasks, and EEPROM/SRAM access.
Save logs include paths, offsets, sizes, results, and persistence failures.
Controller Pak initialization reports the absent accessory.
Once per second while the scheduler runs, status lines show thread states, VI
retraces/framebuffer, input reads, and EEPROM counters.

Debug prints a cumulative `[stats]` line to the console every 15 seconds of
host monotonic time. Each OS call made since the previous report appears
directly beneath it as a name and count, for example `osRecvMesg 42`.
Checked guest calls use their bound symbol. Direct host calls use the native
handler name. The first interval includes startup calls. Each report resets the per-handler
counts. The `os_calls` total on the summary line continues from boot.

Use `--stats-seconds 5` for five-second reports or `--stats-every 60` for a
report every 60 presentations. The last interval option wins. A zero interval
disables both the summary and its per-handler breakdown.

- `mips` counts translated guest CPU instructions as their generated host code
  executes, including nops and executed delay slots. Native hook bodies and
  annulled slots contribute zero. `rsp_instructions` counts completed RSP runs
  separately. `os_calls` counts entries to shared native OS handlers, including
  calls outside the sampled logs.
- `vi` counts emulated retraces. `ai` counts accepted audio DMAs, alongside
  completions, FIFO-full rejections, posted events, and submitted bytes.
- `dl` counts submitted graphics OSTasks, including resumes. The summary also
  shows audio and total OSTasks, SP/DP task events, standalone RDP submissions
  (`raw_dp`), and 32-bit command words sent to the renderer.
- The remaining totals cover recorded guest function calls, scheduler dispatches
  and checkpoints, successful queue sends and receives, timer firings, PI DMA
  transfers and bytes, SI events, controller operations, and save I/O.

Frequent events print their first eight occurrences and then powers of two per
call site and host thread; OS entries include the cumulative call count. Set
`RECOMP_DEBUG_FULL=1` to print every sampled event. Save operations and thread
lifecycle events always print. These diagnostics are compiled out of Release.
For example: `build/quake-us-debug/bin/quake-us --frames 300 2>/tmp/quake-debug.log`.

Set `RECOMP_DEBUG_INPUT=1` to log changes in the controller state supplied by the
frontend or replay: port, connection, N64 button mask and stick axes. Correlate
these timestamps with screenshots and SI reads before attributing a missing
reaction to game logic. This verifies frontend delivery; guest consumption still
depends on the game's controller polling. Analog controllers can produce many
changes, so enable it only for a focused input investigation.

Set `RECOMP_DEBUG_QUEUE=0x800bea10` to trace every successful send, receive and
blocking wait for one guest message queue. The trace includes the message,
remaining count, caller thread and guest PC; cached/uncached aliases match.

Generated Debug code updates `ctx->pc` before every translated MIPS instruction,
including branches, jumps, nops, and executed delay slots. Annulled branch-likely
slots do not update it. Native calls restore the call-site PC after the delay
slot so blocking hooks and thread snapshots identify the caller. Addresses use
the compiled guest layout, including for relocated code.
`RECOMP_TRACE` compiles to a no-op in Release, with no argument evaluation or
PC stores; the retained context field holds the scheduler's initial thread entry.
Release failure boundaries still report their known address directly.

Debug runs the same bootstrap and frame loop as Release. Routine captures are
opt-in; the old positional launch interface, per-game boot reports and SM64
scripted validation modes have been removed. Use F12 for the shared cheat menu.

| Option | Behavior |
| --- | --- |
| `--stats-seconds N` | Print statistics every N elapsed seconds (default 15, 0 disables). |
| `--stats-every N` | Print statistics every N presentations (0 disables). |
| `--trace-calls` | Trace guest calls in core dispatch for every title. Recent-call crash history is always retained in Debug. |
| `--input FILE` | Controller-zero replay after host input mapping. Decimal rows: frame, N64 buttons, stick X, stick Y. Frames start at 0 for every game; blank lines and `#` comment lines are allowed. |
| `--capture-every N` | Capture every N presentations to `build/<game>-debug/debug-output/<game>/frame-NNNNNN.ppm`; 0 disables capture. |
| `--wav FILE` | Record PCM through the shared audio backend; Media Player records its decoded MP3 PCM. |
| `--audio-trace FILE` | Record shared AI/playback queue timing as CSV. |
| `--frames N` | Presentation limit; 0 runs until close. Media Player counts decoded MP3 frames. |

Replay and screenshots apply to games using the N64 renderer/input helpers.
Media Player uses its own SDL interface, so `--input`, `--capture-every` and
`--audio-trace` do not apply to it. Bad Apple has no guest controller input.
The replay holds the last row until the next specified frame, including after EOF.
Use a final neutral row when buttons should be released. Malformed values or
out-of-order frames fail explicitly.

Write replay rows directly in a text file. This short example presses Start for
one presentation; choose timings that match the title and scene being reproduced:

```sh
cat > /tmp/quake-input.txt <<'EOF'
0 0 0 0
300 4096 0 0
301 0 0 0
EOF
./build/quake-us-debug/bin/quake-us --input /tmp/quake-input.txt --frames 900
```

For a ROM-free check of RDP edge coverage, build and run the optional desktop
GLES probe. On Linux with SDL's offscreen driver:

```sh
cmake -S . -B build/coverage-check -DRECOMP_GAME=none -DRECOMP_BUILD_GRAPHICS=ON
cmake --build build/coverage-check --target recomp_check_rdp_coverage
SDL_VIDEODRIVER=offscreen RECOMP_GLES2_SCALE=1 build/coverage-check/recomp_check_rdp_coverage
```

The probe draws a recorded Duke 64 edge packet with synthetic colors and depth.
It checks a sample missed by the old expansion, an uncovered neighbor and an
occluder that must keep its color. Run at scales 2–4 for additional smoke checks.
The native opaque edge repair uses RDP sample locations only on clear-depth
pixels; it is not a complete RDP coverage, blender or Z implementation.

**F6** advances one view per press in Debug and Release.

| Press | View |
| --- | --- |
| 1 | Four panels showing Final frame, Color map, Texture blend, and Wireframe |
| 2 | Four panels showing TEXEL0, TEXEL1, Dual-texture result, and Blend equation |
| 3–9 | Fullscreen Color map, Texture blend, Wireframe, TEXEL0, TEXEL1, Dual-texture result, then Blend equation |
| 10 | Fullscreen Color Combiner |
| 11 | Fullscreen final frame |

The final frame includes presentation effects. Color map shows material and vertex
colors with texture color removed, preserving cutout silhouettes. Texture blend
shows the unlit texture colors with the game's alpha and LOD weights. Wireframe
shows triangle edges and rectangle outlines.

Cyan contours in Texture blend and Dual-texture result mark visible surfaces
that use both tiles in a single RDP draw. Blend equation uses magenta contours
and shows combiner RGB before fog and framebuffer blending.
Hover over a contour or its interior in Texture blend to see three matching
patches and the draw's RGB and alpha equations. On the dual-texture page, pointing
at any panel selects the same surface in the equation panel. The inspector uses
the center of the scene while gameplay has the mouse captured. F6 preserves
gameplay mouse control throughout the cycle. The Blend equation overlay sits
next to the sample and shows the active combiner cycles and RGBA values (0–255).
It does not modify the game's textures or framebuffer.

TEXEL0 and TEXEL1 show each tile wherever the draw uses it, including single-tile
draws. An unused tile is black and an alpha-only tile appears in grayscale.
Dual-texture result continues to show only draws that use both tiles. Blend
equation also shows draws with just one tile. In the equations, T0 and T1 refer
to the sampled tiles in either cycle, and prev is the previous cycle's output.
Debug captures use the selected layout. Guest framebuffer reads use the normal color image.

Color Combiner isolates draws whose combiner uses no texels. It shows the
combiner's RGB output before fog or framebuffer blending, outlined in magenta
over the dimmed game image. Aim at a highlighted draw to see its equation,
the PRIM, SHADE and ENV inputs it uses, and the final RGBA. Fill and copy
commands are not highlighted; copy textures still appear in TEXEL0.

`RECOMP_DUKE_PERFORMANCE=1` and
`RECOMP_NIGHTMARE_PERFORMANCE=1` retain those games' timing logs.

The shared callback and function-candidate inspectors propose roots for review.
The shared crash inspector reads both release and debug reports. Use the
matching executable and generated sources to resolve addresses accurately.

To display the original MIPS and available recompiled x86-64 instructions for a
generated function in one run, use:

```sh
.venv/bin/python tools/analyze.py disassemble recomp_s3_7f068008
```

For an unidentified SDK routine or a hardware-register failure, generate a
diagnostic SDK symbol/handler report against the matching build metadata:

```sh
.venv/bin/python tools/analyze.py sdk-symbols --game hexen-us \
  --metadata build/hexen-us-debug/generated/hexen-us/symbols.json \
  --output build/hexen-us-debug/sdk-symbols
```

The directory must be new. Read `report.txt`, `report.json`, and `symbols.map`;
use `--scope sections` when investigating helpers pruned from discovery by a
higher-level native replacement. Unowned CRC matches remain candidates. Missing
handlers require behavior review, and calls inside replaced native bodies do
not establish an active runtime gap. See [SDK report interpretation](native-hooks.md#identifying-rom-routines-and-reviewing-handler-gaps).

The tool searches generated `symbols.json` files under `build/`, identifies the
game and verifies the ROM bytes before disassembly. It uses the game's preparation
hook for compressed code and prints only instructions owned by that function.
Use `--game goldeneye-us` to select a game, or `--metadata PATH` to select an exact
build's `symbols.json`. `--rom PATH` accepts an already prepared analysis image.
Both architectures are displayed by default. Select `--arch mips` for only MIPS,
`--arch x86` for only x86-64, or `--arch both` for both. The x86-only mode does not
load or prepare the ROM; the MIPS-only mode does not invoke `objdump`.
When equivalent metadata copies exist, lookup prefers a build with an executable,
then the newest metadata. The tool uses GNU `objdump` to append Intel-syntax host
disassembly from that build's `bin/<game>`. Use `--binary PATH` to select an
executable explicitly, paired with its matching `--metadata PATH`. The output
identifies both paths and notes if the binary predates the metadata. Without a
binary, `objdump`, or a retained function symbol, MIPS output remains available
and the tool explains why host disassembly is unavailable.

Every game uses the same core failure calls: `recomp_fail(message, address)` and
`recomp_game_require(condition, message, address)`. The shared ROM loader installs
the reporter in both modes. Reports
and RAM dumps go under `local/crashes/<game>/` by default; `--crash-dir` selects
another directory through the common command-line interface.

Recoverable HLE operations use `recomp_warn(message, address)`. It captures the
same native stack, guest state and RAM snapshot once per message/address site
(up to 32 sites per thread), writing `warning-*.json` and a matching RAM dump.
The report marks
`failure.severity` as `warning`; the process keeps running.
A graphics task whose microcode fails the game profile's identity check stops
with a crash report. When RT64 lacks a decoder for a verified task, the compiled
RSP executes it. SP completion follows task execution. DP completion requires
a FULL_SYNC. Malformed task receipts and memory bounds remain fatal.

The core writes ROM identity, failure details, loaded-section state, guest thread
registers (GPRs, FPRs, HI/LO and FPU control), task words, native stack frames and
a word-swapped RAM dump. Debug dispatch also retains the last 128 guest-call
addresses without needing a game-specific trace hook or `--trace-calls`.
Debug stack dumps include compiled C file names and line numbers in the terminal
and each JSON frame's `source` field. Linux uses `addr2line` (or
`llvm-addr2line`, selected at configure time); Windows uses the matching PDB.
Keep the executable's debug information available. Unresolved frames retain their
raw addresses. Generated game frames point into the build directory's C sources.
The inspector prefers the saved locations so rebuilding does not change them.

Game code does not provide its own failure callback or crash-report serializer.

### Finding missing indirect targets across games

To record the indirect transfers taken during play, give a Debug build a new
CSV path. Play the scene and exit normally. The runtime flushes each distinct
edge before dispatch, so the file is also usable if the game stops at a missing
target. For example, these commands capture and inspect a Turok 3 session.

```sh
tools/build.py turok3-us --debug
build/turok3-us-debug/bin/turok3-us --trace-edges build/turok3-first-run.csv
.venv/bin/python tools/analyze.py transfers \
    build/turok3-us-debug/generated/turok3-us/coverage.json \
    build/turok3-first-run.csv --output build/turok3-transfers.json
```

Use the same commands with another game ID. Pass additional CSV paths from
other levels or saves to merge the distinct edges. Add `--site 0x00269c0c`
to inspect one instruction, or omit the CSVs to inspect static coverage alone.
Each trace records the cartridge SHA-1 and a digest of the analysis section
layout, including the section bytes. A blank destination section means the
loaded mappings could not identify a unique section at that instant.

The report covers translated register calls, computed jumps, returns and
relocated direct calls. Ordinary direct branches and calls already carry a
destination in the instruction. `bounded` identifies an inferred local switch
with a checked index bound, `checked` a declared target set, `partial` known
targets at an open call site, and `unknown` a site without an enumerated target.
Returns are counted separately. A `registered-target` observation identifies a
compiled function reached at a site without a matching static edge. A `review`
or `unlisted-site` observation gives the source PC and destination to investigate.
Gameplay observations leave the static classification intact.

### Recovering a missing CPU target during play

Desktop games pause at a missing function or an unlisted checked transfer. Live repair
receives the caller PC and the loaded destination section when available. It compiles
verified guest code into a native module and resumes the paused call or jump. See
[Live code repair](live-repair.md).

The exit summary counts distinct new functions supplied by live modules and computed
jump destinations by section and address. To trace transfers during play, use
`--trace-edges` in Debug. Existing records under `local/cpu-observations/<game>/`
from earlier builds can still be validated and promoted by the normal desktop build.
