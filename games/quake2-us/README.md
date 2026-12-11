# Quake II US revision 0

The port uses the original cartridge code, GLES3 graphics, standard NAudio and
**8 MiB of RDRAM with the Expansion Pak enabled**. The cartridge's startup screen
confirms “Expansion Pak detected. Features enabled.” Full-game progression is
not yet validated. Debug and Release build, the bounded Debug replay reaches
Strogg Outpost with first-person rendering and nonzero audio output, and the user
confirmed that the game runs well. Further testing stopped at the user's request;
save/reload, sustained audio quality and broader progression remain unverified.

Single-player mouse-look and WASD are enabled by default. Mouse wheel changes
weapons; Space/right-click jumps; Shift changes run speed while held; Tab pauses.
Esc releases/recaptures the mouse and F4 recaptures it. See
[controller findings and adapter controls](controller.md) for the complete
mapping, verified ROM evidence and remaining gameplay checks. This adapter has
static verification and Debug/Release build coverage; the user confirmed it
works well in gameplay.

## Gameplay timing at 60 FPS

Quake II can already submit and display a complete game frame on each NTSC
retrace. Actual throughput depends on the scene and the RSP/RDP backend.
The default `--60fps` mode corrects two timing errors in live single-player
gameplay. The cartridge passes elapsed retraces to `0x80022940` and computes
its floating-point physics delta in seconds. Its separate integer millisecond
clock discards a fraction on every update. The patch carries that fraction
forward using the exact NTSC conversion of 50/3 milliseconds per retrace.
Weapons and entity logic use a 100 ms deadline. The patch advances it on its
original interval even when a frame arrives late. A stall still executes at
most one logic tick per game update.

`--native-fps` selects the cartridge's original timing. Both modes use the
original controller, audio, graphics task scheduler and framebuffer swaps.
Menus, demos, multiplayer and intermissions use the cartridge clock.

To compare the modes, run the Debug build with `--frames 2850 --input
games/quake2-us/first-level.txt --save <fresh-pak-path>` and select each mode
in turn. The replay enters Strogg Outpost, fires the blaster and strafes right.
The shared `RECOMP_TIMING` report records distinct displayed framebuffers in
`vi_swap_count`.

The 2,850-presentation replay produced these results on Windows with an
optimized Debug game executable. Swap rates cover seven consecutive
one-second windows in Strogg Outpost. Tick rates and median blaster shot
intervals come from the guest clock and actual projectile calls during play.

| Backend at 1× | Mode | VI swaps/s | Game ticks/s | Blaster interval |
| --- | --- | ---: | ---: | ---: |
| GLES3, compiled RSP | Native | 36.1 | 8.03 | 0.633 s |
| GLES3, compiled RSP | 60 FPS | 35.7 | 10.02 | 0.500 s |
| RT64, Release HLE module | Native | 60.0 | 8.60 | 0.583 s |
| RT64, Release HLE module | 60 FPS | 60.1 | 10.01 | 0.500 s |

The strafe finished at the same position in both GLES3 runs and within one
game unit in the two RT64 runs.

## Adjustable field of view

Keypad **+ / −** adjusts the horizontal field of view from the original 90°
to 140° in active single-player gameplay. The setting is
independent of mouse capture and starts at stock each launch. Returning to
the minimum uses the original projection and culling path unchanged. Menus,
demos and other viewports use the cartridge's original path.

The N64 port builds its fixed-point projection at `0x8000db68`: horizontal
edges ±4 and vertical edges ±3 at a near plane of 4. The display-list setup at
`0x8000dc84` loads that matrix. The game-local adapter scopes diagonal scaling to
the single-player draw and graphics-list flush at `0x80022e4c`. Inside that draw,
the CPU's plane builder at `0x8000eae4` temporarily receives correspondingly
scaled right/up basis vectors. The cartridge still calculates plane distances,
sign bits and BSP/box visibility; the original vectors and matrix are restored.
The full ROM bodies and scoped calls are verified during generation.

The wider view has static ROM coverage; first-person wide-angle presentation,
geometry at the edges and any interrupted-frame transitions remain to be
checked in a live desktop run.

## ROM and launch

Supply `Quake II (U) [!].z64` locally. The exact normalized identity is:

- Size: `0xc00000` (12 MiB), big-endian.
- SHA-1: `2edb00e602e7c2813a5d6a04dfec80487627237a`.
- Header title: `QUAKE II`; country `0x45`; revision `0`; entry `0x80000400`.

Run from the repository root:

```sh
.venv/bin/python tools/import_rom.py --profile games/quake2-us/profile.toml \
  --rom '/path/to/Quake II (U) [!].z64'
python3 tools/build.py quake2-us --release
./build/quake2-us-release/bin/quake2-us
```

Controller Pak storage defaults to `local/saves/quake2-us.mpk`. Use `--save FILE`
for a separate image. Both configurations use the same game adapter and shared
core crash reporter. Debug uses the same `main.c` with shared input replay and captures:

```sh
python3 tools/build.py quake2-us --debug
./build/quake2-us-debug/bin/quake2-us --frames 2400 \
  --capture-every 240
```

Debug replay events count host presentations, while the cartridge uses guest VI
time. Capture overhead and a slower build can change the menu timing. Inspect
the resulting screens before treating a replay as gameplay acceptance. Diagnostic
output is under `build/quake2-us-debug/debug-output/quake2-us/`; crash reports and
RAM snapshots are under `local/crashes/quake2-us/`.

Quake II defaults to **optimized Debug** (`RECOMP_OPTIMIZE_DEBUG=ON`). The
translated CPU, runtime, audio and renderer adapter use compiler optimization
while retaining checked guest memory, captures, assertions, debug symbols and
the matching Debug CRT.

Optimized source stepping can skip lines or hide locals. For unoptimized
stepping, configure the same build directory with
`-DRECOMP_OPTIMIZE_DEBUG=OFF`, then rebuild. MSVC's `/RTC` compiler checks are
disabled in optimized Debug because they conflict with `/O2`; project-level
guest validation and crash diagnostics remain enabled. Changing this option
rebuilds the game and its local runtime and backends.
`--trace-calls` enables the shared core trace and prints every guest call
and can substantially slow the game.

For the remaining scene-dependent slowdown, use the shared `RECOMP_TIMING` CSV
report in either configuration; see [performance timing](../../docs/debugging.md#shared-performance-timing).
Capture both a smooth area and the slow area in one run. Process CPU utilization
alone does not establish whether the original game, scheduler or renderer is
limiting the frame rate. The report separates graphics wall time from calling-
thread CPU time to help distinguish processing cost from waits.

## Verified implementation

The initial load maps ROM `0x1000..0x72940` to guest
`0x80000400..0x80071d40`. The entry clears BSS
`0x80071d40..0x800a7e10`, sets SP to `0x80095fe8`, and jumps to `0x80000450`.
That startup creates mainproc at `0x800004ac`, which creates gameproc at
`0x80000540`. The shared IPL handoff gives the scheduler control when the
startup routine starts mainproc.

Mainproc's final path at `0x80000510` lowers its own priority to zero, then loops
over `osYieldThread` at `0x80000520`. The scheduler runs its initialization at
priority 10 and parks it when it reaches the yield-only loop at priority zero.

`osMemSize` is a data global at `0x80000318`, initialized to `0x800000` alongside
the 8 MiB runtime allocation. The cartridge reads it directly at `0x80006354`
and selects Expansion Pak features when it exceeds 4 MiB; no function hook is
needed for this read.

One complete `profile.toml` binds the ROM, load, bootstrap, switch tables and
function tables. `startup-entries.json` is a **partial** entry inventory: each
root has a first-16-byte fingerprint and reviewed callback provenance. It does
not classify every byte as code or data. Normal SDK routines use complete-body
SHA-256 signatures in the shared `tools/symbols.json` catalog.

Callback groups include:

- The 120 entity name/spawn records at `0x80066770`, selected by the bounds check
  at `0x80039444`. Types 0 and 79 have null callbacks.
- The 41 item records at `0x80065adc`, stride `0x3c`, with pickup/use/weapon
  pointers at offsets 4/8/12. Weapon firing passes through `0x8004775c`.
- The 18 controller actions at `0x80065764`, shared by buttons and analog axes.
- The 45 Mus sequence handlers at `0x8006baa0` for opcodes `0x80..0xac`.
- Entity think/touch/use/pain/die fields, mover completion and monster callbacks.
- Monster move descriptors and frame arrays: `0x80036ee8` bounds the frame
  index, reads `{first,last,frames,endfunc}`, and invokes `{ai,distance,think}`
  records at stride 12. The reviewed arrays contain 143 move descriptors.

The graphics task runs the recompiled cartridge microcode at `0x80062320`. The audio task uses boot/code/data at
`0x80060e20` / `0x800636f0` / `0x8006e2e0`, with exact task descriptors and hashes
in `audio.h`. Standard NAudio opcode 14 is a volume-rate update, which differs
from the filter in the existing MP3 and Conker modes.

The initial single-frame stall came from an untranslated next-framebuffer query
reading stale guest VI context after native swaps. Binding that SDK body to the
shared getter restores graphics scheduling. The current-mode query now reads
the selected native VI mode through the shared OS service as well.

## Analysis and references

```sh
.venv/bin/python tools/generate_game.py --game quake2-us \
  --output build/quake2-us-report --report-only
```

Use the shared callback and function-candidate inspectors for further discovery.
Review pointer producers, consumers and complete function boundaries before
adding entries.

Public research did not identify a matching N64 Quake II decompilation. The
[Q2N64 PC project](https://github.com/Joca64/Q2N64---PC) ports maps to the PC
engine; its code and addresses are not used here. SDK identification used the
repository's pinned [n64sym signatures](https://github.com/shygoo/n64sym/tree/ccf4600f3389f1a84bde23339225cf372fdf7712),
followed by local body/ABI review. Audio identification was checked against
[Mupen64Plus RSP HLE](https://github.com/mupen64plus/mupen64plus-rsp-hle/blob/8a7a472a7172eb2c8725b305eae26818ed7b51a2/src/hle.c)
and its standard NAudio command dispatcher.
No external source tree or downloaded game assets are build dependencies.
