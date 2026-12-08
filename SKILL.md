---
name: add-game
description: Add or finish an N64 game port in v64recomp, from ROM identification and checked symbol discovery through native execution, rendered gameplay, and cleanup of temporary tests and unused files. Use when bringing a new ROM revision into this repository or resolving an incomplete port's startup and runtime blockers.
---

# Add a game to v64recomp

Work from the repository root. Carry the port through boot, menus, and playable
rendered gameplay with working input and audio. A successful build or static
report is an intermediate milestone. Prioritize getting the game running before
broad regression work, then finish focused validation, documentation, and cleanup.
Continue investigating failures until the requested milestone works or a concrete
external blocker prevents further progress; record the exact blocker and the
next actionable step when that happens.

## Read the current implementation

Inspect `git status --short` and applicable `AGENTS.md` instructions first;
preserve unrelated changes. Read [README.md](README.md),
[recompilation](docs/recompilation.md), [native hooks](docs/native-hooks.md),
and [debugging](docs/debugging.md). Consult [OS emulation](docs/os-emulation.md),
[threading](docs/threading.md), and [audio](docs/audio.md) for relevant failures.

Choose the closest existing port by loading model and runtime requirements:

- `games/quake-us/`: a relatively simple initial ROM-to-RAM mapping.
- `games/oot-us-v12/`: compressed images, DMA, overlays, relocations, and callback analysis.
- `games/perfectdark-us-v11/`: compressed Rare images and custom virtual-address mapping.
- `games/goldeneye-us/` and `games/shadowman-us/`: ROM paging and refill code using shared TLB state.

Use these as implementation references. Derive addresses, fingerprints, RAM size,
microcode, scheduler globals, save type, and timing from the new ROM. Existing
ports have different completeness levels and are not universal templates.

Use available web search and browsing to find relevant public work before
reconstructing unfamiliar systems from scratch, and revisit the search when a
runtime blocker suggests a specific subsystem. Search the game title, platform
and revision with terms such as `decompilation`, `disassembly`, `symbols`,
`recomp`, `reverse engineering`, or the failing SDK/microcode/function name.
Inspect public repositories, symbol maps, port findings, engine/data-format
tools, emulator implementations and issue discussions for concrete hints.
Prefer the original project, source code and technical notes over summaries.

Treat external names, addresses, layouts and fixes as hypotheses. Distinguish a
matching decompilation from a partial disassembly, recompilation attempt or
another platform's engine reimplementation. Verify the ROM hash/revision, load
map, instruction bytes, ABI, complete table bounds and runtime behavior relevant
to each hint before adding roots, hooks or fixes here. A project's function
count or successful build does not prove complete discovery or playable output.
Record useful source links and revisions in the game's notes, together with
what was verified locally; identify cached, inaccessible or unverified findings.
Keep reference checkouts private under `build/` or `/tmp`, avoid making them
build dependencies, and do not fetch ROMs or extracted game assets.

## 1. Identify the ROM and establish the load map

1. Locate the user-provided ROM. Identify its byte order, normalize it, and compute
   the normalized size and SHA-1. Inspect the header for title, region, revision,
   and entry address. Choose a stable ID such as `title-us` or `title-us-v12`.
   Do not fetch or commit ROMs or extracted copyrighted assets.
2. Create `games/<game>/profile.toml` pinned to those exact bytes. Once the profile
   exists, use `tools/import_rom.py --profile games/<game>/profile.toml --rom PATH`
   to verify and place the normalized ROM in ignored `local/`.
3. Disassemble the entry path. Trace initial copies, decompression, BSS clearing,
   jumps to system/main entry, and initial thread creation. Determine ROM offsets,
   guest virtual addresses, load sizes, code/data boundaries, and 4/8 MiB RAM use.
   A region may contain data and RSP microcode as well as CPU instructions.
4. Describe discovery regions, boot/code sections, roots, bootstrap parameters,
   BSS range, and the original thread objects, stacks, priorities and scheduler
   globals. Verify their RDRAM ranges and aliases. Trace where the entry sets
   the stack and where `osStartThread` first makes an `OSThread` runnable.
5. Model compressed code and overlays before discovering them. Implement
   deterministic image preparation and fingerprint the resulting analysis image
   using the existing loader conventions. Preserve the original ROM identity for
   import/runtime validation. Keep analysis offsets distinct from original ROM
   DMA offsets and runtime addresses. Handle relocations, PI DMA, section
   load/unload state, and virtual mappings in the game adapter as needed.

A matching decompilation, ELF, map, or older emulator symbol table can supply
hypotheses. Verify its revision and compare the relevant bytes and layout before
using it. Names and addresses from another revision are not evidence by themselves.
Do not introduce an external source tree as a build dependency for symbol lookup.

## 2. Integrate the game with the current build

Keep game-specific files under `games/<game>/`. Put shared services in `runtime/`,
`include/`, `backends/`, or `tools/` only when their behavior is actually shared.
Follow the required filenames and source placement in [AGENTS.md](AGENTS.md).
Use the same structure for every new game; older layouts and external reference
projects do not override it. Keep all headers, shared adapters and generation
helpers in the game's root folder. Use one `main.c` for both build modes.
Do not create `debug/` or `release/` source directories, separate app entry points,
or thin `run.c`/`run.h` launchers. Keep any retained replay inputs beside the code.

Create the files the port needs:

- `profile.toml`: exact ROM identity, load map, bootstrap configuration, checked
  discovery roots/transfers and game-specific hooks. Shared libultra bindings
  come from the catalog. Use one complete profile per game.
- `startup-entries.json`: ROM-bound partial function-entry inventory when needed.
- `generate.py`: configuration emission and optional preparation/metadata
  hooks, following `tools/generate_game.py`'s current interface.
- Parent-folder headers, adapters and audio profiles shared by both builds.
- `main.c`: one entry point, game state, bootstrap, frame loop and teardown for
  both builds; small `#ifdef RECOMP_DEBUG` blocks for game-specific diagnostics.
- `CMakeLists.txt` and `README.md`: build integration and accurate game instructions.

Do not split the profile into additional TOML files or introduce an inheritance
chain. Keep checked tables in `[discovery]`: `jump_tables` for local switches,
`function_tables` for indirect calls, and `transfers` for other checked target
sets or returns. Use the standard `pc`, `expected_word`, `table_vram`, `count`,
`sha256` and optional `indices` fields for dispatch tables. Keep overlay mappings
and game-specific table configuration in the same profile, rather than JSON
configuration sidecars. Preparation helpers read these declarations and resolve
compressed data; they do not maintain a second table inventory. ROM-bound JSON
code/entry inventories remain separate evidence files.

Export `write_config(profile, metadata, output, startup)` from the
parent-folder `generate.py`, emitting `game_config.h` under the generated build
directory, with optional hooks as documented in
[adding a ROM](docs/adding-a-rom.md). Keep game-specific generation logic there
rather than adding game-ID branches to the shared driver.

Register the ID in root `CMakeLists.txt`'s `RECOMP_GAMES` and
`tools/generate_game.py`'s `GAMES`. Add one game-ID configure and workflow preset in
`CMakePresets.json` with its matching prepare and compile build presets, and
matching `.vscode/tasks.json` and `launch.json` entries. Native workflows
promote live functions before compilation. Build with
`python3 tools/build.py <game> --debug` or `--release`. Follow `cmake/Game.cmake` for ROM/save defaults,
additional sources, generated headers, source splitting, and mode selection. Ensure new preparation
inputs participate in CMake dependencies and generation cache invalidation.
Use the shared GLES renderer and declare graphics microcode in the game profile.
List only additional root-level translation units in `RECOMP_GAME_SOURCES`;
`cmake/Game.cmake` always compiles `main.c`. Keep separate input, graphics, paging
or codec adapters only for independent responsibilities. Check source lists,
tool paths and docs against this layout before handing off the port.

Follow the starter pattern in [adding a ROM](docs/adding-a-rom.md#7-add-the-native-application-and-cmake-integration):
includes, game state, static helpers/native hooks, then `main`. Parse options once
with `recomp_game_options`; initialize runtime, ROM, services and backends; boot;
run the common frame loop; tear down. Use `recomp_game_input`,
`recomp_game_present` and `recomp_game_audio_create` so Debug replay, captures and
audio recording come from the shared game layer. Core dispatch supplies tracing.
Do not recreate per-game argument shims, controller replay parsers, report writers or
standalone validation harnesses. Release retains all runtime correctness checks.

CMake is the user-facing build/run selector. Python handles generation and
analysis. Do not recreate obsolete per-game Python build/launch wrappers.
Share required runtime adapters between Release and Debug. Keep normal Release
play quiet, with correctness checks and crash reporting; keep routine traces,
captures, reports, and diagnostic probes in Debug. Persistent translation fixes
belong in checked metadata or generator code, never in generated C.
All games use `recomp_fail(message, address)` or
`recomp_game_require(condition, message, address)` for fatal errors.
`recomp_game_rom()` installs the common core crash reporter in both modes,
including positional debug launches. Do not implement per-game failure callbacks
or crash writers; extend the shared reporter when additional common diagnostics
are needed. Guest-call history is recorded by core dispatch in Debug.

## 3. Discover functions and triage missing symbols

Use the actual generation pipeline, including the game's preparation hooks:

```sh
.venv/bin/python tools/generate_game.py --game <game> \
  --output build/<game>-report --report-only
```

Read `symbols.json`, `coverage.json` and `function-candidates.json`. Inspect per-function errors,
metadata issues, unsupported instructions, ownership conflicts, and unresolved
transfers rather than only summary counts. Use `tools/discover.py`,
`tools/translate.py`, `tools/code_inventory.py`, and `tools/common.py` to confirm
the accepted schemas. Use the same complete `games/<game>/profile.toml` throughout
discovery, translation and runtime configuration so registered-call policy and
checked metadata remain consistent.

Distinguish a missing semantic name from a missing executable target. A verified
address-based function name is sufficient for translation. For each blocker,
record the guest PC, caller and delay slot, section, target, mapped ROM/image
offset, instruction bytes, and evidence for the proposed classification.

| Symptom | Investigation and durable fix |
| --- | --- |
| Host compiler/linker reports a missing C symbol | Check generated header/config output, handler declarations and definitions, CMake source lists, and the selected game. Fix the producing input or build dependency. |
| Direct guest call has no discovered callee | Map the encoded target to the correct section; verify its body and boundaries. Correct the region or add a checked root, then rerun discovery. |
| `unregistered or unloaded function` | Check the registry and loaded-section state separately. Trace the caller and target register. Missing callbacks need checked roots; present but unloaded functions need the loader/overlay lifecycle fixed. |
| Unresolved `jalr` callback | Trace pointer-table reads, registration code, relocations, and address materialization. Verify candidate function entries and seed discovery. Dynamic registered-call policy still requires a valid loaded target. |
| Computed `jr` or switch dispatch | Find the index/bounds calculation and table, including the delay slot. Verify table size, bytes, every destination, and whether destinations are local labels or separate functions. Add checked jump-table/transfer metadata. |
| Overlapping functions or nonsense instructions | Revisit code/data classification, function ownership, shared tails, delay slots, section overlap, decompression, and relocations. Do not grow a code region merely to absorb the error. |
| Privileged instruction, hardware access, or unknown SDK routine | Trace the active caller. Bind a verified SDK service through the catalog, implement device behavior in the shared runtime, and keep game-specific paging policy in the loader or ROM code. |

For callback discovery, use `tools/analyze.py callbacks` and
`tools/analyze.py candidates`, which share the scans in
`tools/metadata_candidates.py`. Adapt ranges to the new game and exclude known
switch tables/data.
Treat pointer scans, stack-prologue scans, and valid-looking MIPS as candidates.
Review call sites, instruction flow, alignment, section identity, and code/data
ownership before adding entries. Do not blindly apply another game's analyzer.

Agents must use the tested repository CLI for every investigation it supports,
including one-off checks. Follow [the mandatory tool rule](AGENTS.md#required-rom-investigation-tools).
Check `tools/analyze.py --help`
and the subcommand help before selecting a command. Before metadata exists,
use `rom` for identification, range hashes and mapped disassembly. With
metadata, use `address` for a PC, `disassemble` for an owned function, and
`dump-cpu` for verified CPU bytes, assembly and an address manifest. For a
partial inventory pass `--allow-partial` to dump only discovered instructions.
Use `tools/compare_native_hooks.py` for full-body SDK candidate comparisons.
Do not duplicate these operations in temporary scripts or inline snippets.
Extend and document the closest maintained tool when a needed operation is
missing.

- For every new ROM, use the heuristic function scanner before the first gameplay
  replay and review it again after a coherent discovery correction. Generation
  already writes `function-candidates.json`; inspect its `likely` candidates and
  `indirect_tables`, not just summary counts. To print the ranked table/candidate
  evidence, run `tools/analyze.py candidates --game <game> --metadata
  <matching-symbols.json> --output build/<game>-function-candidates.json` with the
  repository Python environment. Prefer the table families connected to owned
  `jalr` call sites over isolated raw pointers. `indexed-table-call` references
  provide the pointer load, table base, slot and consumer PC; the bounded scan
  does not establish the selector's legal range (`bounds_verified` stays false).
  Inspect complete table bounds, bytes, calling convention and instruction
  ownership before promoting entries into checked metadata. Also inspect table
  targets marked `review`: reaching the bounded body-probe limit does not rule
  out a real callback. Never bulk-register
  the candidate list. See [ROM diagnostics](docs/rom-diagnostics.md) for report
  interpretation. For already registered targets, use
  `tools/analyze.py candidates --game <game> --metadata PATH
  --include-registered --output build/<game>-function-candidates.json`.
- A table with an unproved selector range cannot become a checked
  `function_tables` declaration. Its exact ROM pointer slots may still support
  individual roots after the consumer, distinct entry boundaries, closed bodies,
  and full discovery and translation are checked. Leave ambiguous slots out.
- When likely candidates form a disconnected call tree, run
  `tools/analyze.py probe-roots --game <game> --build-dir build/<game>-debug`
  to see what a temporary root would discover. Use
  `tools/analyze.py review-candidates --game <game> --build-dir build/<game>-debug
  --roots-only --codex` for bounded Codex review; accepted entries are written
  to the checked profile after ROM and generation validation. The CMake
  `candidate-review-roots` target runs this review explicitly. A dry-run
  discovery result alone is not proof of a real entry.
- Shared discovery automatically follows constant callback arguments when a
  translated callee's owned control flow proves that argument reaches `jalr`.
  It also follows constant indirect-call targets and repeats to a fixed point.
  This uses the partial profile's checked registered-call policy; complete code
  inventories retain their classifications. Inspect `inferred-callback` origins
  and `entry_sources` in `symbols.json` for the caller/consumer evidence. This
  inference does not promote raw pointers, mutable memory values or prologue
  candidates.

Generated reports under `build/` are ignored by Git. Keep manually reviewed
callback decisions and their source evidence in the game's checked
`startup-entries.json` (or complete code inventory), bound to the analysis ROM
identity and first-16-byte SHA-256. Callbacks fully recovered by proven shared
inference do not need duplicate roots: inspect their generated `entry_sources`
and document the verified producer/consumer ABI in the port notes. Retain a
checked entry when the flow requires manual evidence that shared inference
cannot establish. Do not copy speculative candidate lists into checked
inventories. Normal generation must not rewrite checked inputs.
- `tools/analyze.py disassemble recomp_s<id>_<address> --game <game>
  --metadata build/<game>-debug/generated/<game>/symbols.json` resolves a native
  stack's generated function name and disassembles its verified owned instructions.
- `tools/analyze.py callbacks --game <game> --metadata PATH --target ADDRESS`
  shows direct callers, checked transfers and address materializations, with MIPS
  context including delay slots. Repeat `--target` to inspect both a callback and
  the traversal/registration function that receives it. Increase `--before` or
  `--after` to trace arguments rather than registering only the crashed target.
- Add `--data SECTION:START:END` to find a callback in a bounded pointer table.
  Without `--target`, supply `--text SECTION:START:END` to report unowned candidate
  targets from owned code and the supplied data ranges. Ends are exclusive;
  establish code/data boundaries first. `--include-owned` also lists known entries
  when reviewing a complete table; data-range fingerprints are printed too.
  `--json build/<game>-report/callbacks.json` preserves structured evidence.

These inspectors can prepare the pinned ROM with `--game`; use `--rom` only with
the exact normalized/prepared analysis image. For callback inspection, select
`--section` for ambiguous overlay addresses and inspect overlapping text mappings
separately. The image-wide candidate scan requires nonoverlapping mappings. Candidate reports do
not modify inventories or prove callback ABI, table bounds or complete bodies.
Review the producer and consumer, then add checked roots or the whole verified
dispatch table and regenerate. When another repeated investigation needs custom
Python, add a reusable operation under `tools/` and document its command here;
keep ROM-specific preparation and decisions in the game module/profile.

Checked partial entries bind `rom_sha1`, entry VRAM, origin, and a SHA-256 of the
first 16 bytes. That prefix identifies an entry; it does not establish full body
size. Jump-table metadata binds the transfer's `expected_word`, table address,
count, and table SHA-256; explicit transfers check their instruction and targets.
For overlapping overlay addresses, preserve section identity and verify the
schema's ability to distinguish them rather than merging by address alone.
Derive all checks from the verified ROM or prepared image, not guessed constants.

Rerun discovery and the report after each coherent metadata correction. Confirm
the original issue disappeared and no new ownership conflict appeared. A partial
inventory stays `complete = false`. A complete code inventory must classify all
configured bytes, with checked coverage and fingerprints.

## 4. Bind libultra and its internals to the shared runtime

For camera/FOV changes, use [Finding and changing field of view](docs/field-of-view.md).
It documents candidate discovery, guest ABI/data-flow checks, CPU visibility,
ROM-bound wrappers and focused validation, including the Duke investigation.

Run the SDK scan on the prepared image and the metadata from step 3. It
resolves existing shared bindings and reports candidates for missing ones.

```sh
.venv/bin/python tools/analyze.py sdk-symbols --game <game> \
  --metadata build/<game>-report/symbols.json --missing-only \
  --output build/<game>-sdk-review
```

1. Follow calls from selected translated functions to both public `os*` entries
   and private helpers such as `__osSiRawStartDma`. A game can call either
   directly. Inspect the caller PC, section and checked indirect targets in
   `report.json`. A replaced caller's ROM instructions describe its former call
   graph. Check whether the native handler calls back into the guest and whether
   the helper has another live caller. Use `--scope sections` to investigate
   undiscovered helpers. Use `--section` to inspect each overlay that shares an
   address, then trace the loader and caller to establish which overlay executes.
   Record dormant code and ambiguous matches separately from confirmed migration work.
2. Reuse `tools/symbols.json` for every verified reachable SDK service. For a
   new variant, verify its whole body including delay slots, its calling
   convention, linked calls and the guest globals it reads or writes. Add its
   size, prefix and complete-body SHA-256 under the symbol's `native_signatures`.
   Use `jal_callees` where correctness depends on the linked targets. Use
   `address_offsets` for linked globals the handler needs and `rom_locations`
   when identical bodies have different owners. Imported `sdk_signatures`,
   relocation-masked CRCs and `symbols.map` supply leads. Keep uncertain code
   translated while investigating its ownership. Direct native calls retain
   loaded-section checks and `recomp_prepare_direct_call`. Ambiguous addresses
   still go through runtime lookup.
3. Reuse or implement the handler in `runtime/os/` and declare its guest-call
   interface in `include/recomp_os.h`. Preserve o32 arguments and results,
   guest memory writes, error returns, blocking, wakeups and completion order.
   Route SDK calls and direct register or DMA accesses to the same device state.
   For example, FlashRAM write-buffer DMA stages the bytes and page programming
   commits them. Compare the save bytes before and after the program command
   and check the DMA completion message.
4. For a proven cache no-op or disabled RDB/RMON service, use the checked
   `recomp_os_skip` binding and supply `skip_return` when the caller consumes
   a result. Check each return convention against the ROM. Keep genuinely
   game-owned loaders or explicitly requested behavior in game code. GoldenEye's
   `osRecvMesg` override serves its private graphics wake on the ROM scheduler
   thread. New ports use shared message queues.
5. After editing the catalog, run the organizer and its read-only check.

   ```sh
   .venv/bin/python tools/merge_symbol_database.py
   .venv/bin/python tools/merge_symbol_database.py --check
   ```

   Remove a superseded game hook and its profile registration before
   regenerating. Explicit profile hooks take precedence at their address.
   Verify the expected section and entry are `hooked` in `coverage.json` and
   check the handler name in the generation log or generated C. Check the
   callers again, including parent bindings whose callee guards depended on
   the former translated body. Compare the new binding with the original ROM
   on the affected path, including error cases, persisted bytes or completion
   messages as applicable. Replay the original trigger in both builds.

See the [SDK scan and binding statuses](docs/native-hooks.md#identifying-rom-routines-and-reviewing-handler-gaps)
and the [runtime service contracts](docs/os-emulation.md).

Do not stub unknown functions to return success, ignore task errors, relax
fingerprints, or disable worker conflict checks to make boot proceed. Explicit
unsupported failure boundaries can isolate unimplemented paths during partial
bring-up, with a verified address and reason. They remain unresolved work and
cannot stand in for behavior reached by the acceptance replay.

## 5. Run, diagnose, fix, and replay

Before the first desktop run, and after each coherent discovery correction,
run `tools/analyze.py review-candidates --game <game> --build-dir build/<game>-debug
--preflight`. Review its callback families, selected translation gaps and active
SDK boundary candidates in batches. Repeat static discovery/translation as the
reviewed graph expands, then build and exercise runtime behavior. Do not use
successive runtime missing-call failures as the primary function-discovery loop.
The report does not authorize speculative roots or unproved table bounds.

Configure and build separate modes once generation is viable:

```sh
python3 tools/build.py <game> --debug
./build/<game>-debug/bin/<game> --frames 300
```

Inspect `generation.log` when configuration fails. Check Python and GLES development dependencies before attributing toolchain failures to the port. The current playable CMake target requires graphics and
audio; use a bounded diagnostic path if headless bootstrap isolation is needed.

Use short bounded runs to reach successive milestones: BSS/system entry, initial
thread ABI, queues/events, first graphics/audio task, title, menu, gameplay, and
a level/mission or overlay transition. Extend bounds as progress requires.
Capture the exit result and inspect final artifacts; a process that was merely
started is not a passed run.

For crashes, retain the matching executable/generated sources, failure JSON,
RDRAM snapshot, recent calls, thread registers, and task state. Use
`tools/analyze.py crash`, Debug instruction PCs, and GDB when needed. Reproduce
the exact failing input/path, explain the causal chain from evidence, fix the
owning layer, regenerate/rebuild, and replay beyond the previous failure point.
For hangs, inspect runnable/blocked threads, queue ownership, event delivery,
guest time, busy waits, and worker completion rather than raising budgets alone.

Start a focused ROM investigation with `tools/analyze.py diagnose --game <game>
--metadata <matching-symbols.json> --crash <failure.json> --output <new-build-directory>`.
It verifies the game's analysis image and aggregates coverage, address ownership,
callback producers, crash state and task fingerprints. Without `--crash`, it
selects unsupported-transfer PCs from coverage. Read `report.txt` and
`summary.json`, then the linked evidence files before changing inputs. Explicit
`--address` and bounded `--data SECTION:START:END` narrow a callback investigation.
Follow [the model workflow](docs/rom-diagnostics.md), including artifact freshness,
loaded-section versus missing-entry diagnosis, complete-table verification and
exact-trigger replay. `tools/compare_native_hooks.py` can suggest unknown SDK
variants; its masked matches are hypotheses requiring full-body/ABI review.

For high CPU usage, use the maintained profiling workflows in
[CPU profiling](docs/profiling.md). Measure a settled **Release** scene; Debug's
unoptimized game code and diagnostics change the workload. Attribute costs to
guest threads, shared runtime, audio, GLES and driver work before optimizing.

- Apps using the shared command line support the built-in x86-64 Linux sampler,
  including packaged Steam Deck builds, without Python or `perf`:

  ```sh
  ./build/<game>-release/bin/<game> \
    --profile build/<game>-release/profile-scene \
    --profile-delay 20 --profile-seconds 30
  ```

  Use a new capture directory with an existing parent. The game continues after
  the timed capture; without `--profile-seconds`, exit normally to save it.
  Inspect `hotspots.txt`, `thread-hotspots.txt`, `functions.csv`, `stacks.folded`
  and `summary.json`. Check sampling failures, drops, overruns and truncated
  stacks before drawing conclusions. `--profile-hz 49` reduces sampling overhead.
- To attach to an already running Linux process, use the external tool:

  ```sh
  python3 tools/profile_execution.py threads --game <game> --duration 30
  python3 tools/profile_execution.py record --game <game> --duration 30 \
    --backend perf --output build/profiles/<game>-scene
  python3 tools/profile_execution.py report build/profiles/<game>-scene --tid <native-tid>
  ```

  Use `--pid` when the executable name is ambiguous. The `record` default is
  `--backend auto`, which keeps thread accounting if perf fails; `--backend perf`
  makes unavailable function sampling an explicit failure. Inspect `summary.json`,
  `perf-record.log`, `threads.csv`, `perf-self.txt` and `perf-calltree.txt`.
  A sandbox/PID namespace can hide desktop processes; capture where the PID is
  visible. Never treat a thread-only fallback as a sampled function profile.

Thread CPU percentages use one logical CPU as 100%; function sample percentages
describe the selected samples. Self cost excludes callees; inclusive/Children
cost overlaps and must not be summed. Resolve `recomp_s<section>_<address>` with
`tools/analyze.py disassemble` and the capture's matching generated metadata.
Keep the matching executable/generated sources. Built-in frame-pointer stacks
can be incomplete; use perf for DWARF unwinding or kernel attribution.
For an optimization, record focused correctness checks, helper timings and
generated CPU `.text` growth as applicable; see [code expansion](docs/code-expansion.md).
Compare equivalent gameplay scenes and frame times, then measure normal play
with profiling disabled. Helper speedups alone do not establish game CPU/FPS gains.

For an unsupported graphics/audio task, inspect the captured task bytes before
changing a microcode profile:

```sh
.venv/bin/python tools/analyze.py rsp-task local/crashes/<game>/crash-<id>.json \
  --rom local/<original-rom>.z64 --commands 32 \
  --extract build/<game>-report/rsp-task
```

The tool reads the shared reporter's RDRAM snapshot, converts its recorded byte
order, bounds-checks physical/KSEG ranges and verifies the supplied ROM identity.
It prints the complete OSTask, microcode SHA-256 fingerprints, ASCII identifiers,
exact original-ROM matches and a flat display-list opcode histogram. Use
`--opcode 0xb5` to filter command rows; `--commands 0` prints only the summary.
For games such as Hexen whose graphics descriptor stores command counts instead
of bytes, pass `--list-scale 8` after verifying the submission adapter. Nested
lists are not followed. Extracted bytes belong in ignored `build/` or `local/`.
Fingerprint the full verified text/data spans; a microcode name or an address
alone does not prove compatibility. Check the generated RSP program and its ROM-bound task registration. Replay
the triggering feature and transitions back to ordinary graphics, then visually
inspect the feature's output; accepting a task without rendering its commands
does not resolve the failure.

Pay particular attention to these runtime boundaries:

- For a retail cartridge, start its actual entry with
  `recomp_run_ipl(&rt, entry, fpu_fr1)` using the ROM's FPU mode. Boot runs
  on the host owner until the ROM starts its first runnable thread, including
  priority zero. Verify the next scheduler dispatch enters that thread. The
  runtime needs no synthetic guest thread or stack, per-game `osStartThread`
  hook, or configured idle-thread PC. The scheduler can park priority-zero
  threads at verified empty or yield-only loops. Polling loops keep executing.
- For `guest wrote an in-flight task output`, map the conflicting physical byte
  to guest aliases, thread objects/stacks, buffers, and task outputs. Fix the
  lifetime or scheduling error while retaining `recomp_worker_merge` checks.
- Verify graphics and audio microcode/task profiles independently. Trace malformed
  ADPCM or unsupported RSP tasks to their producer/profile/decoder. Muting output
  does not establish correct audio execution.
- Keep SDL window/input on the owner thread. Service VI/AI/timers/task completion
  often enough between presentation deadlines. Verify the game's counter/retrace
  calibration and avoid contaminating it with host startup delays.
- Exercise actual PI DMA/decompression, overlay activation/unloading/relocation,
  save type/persistence, and controller polling rather than assuming boot proves them.

## 6. Establish playable acceptance, then check shared regressions

Use the real X11/Xwayland desktop and GLES3 renderer. Headless boot or successful
GLES3 initialization cannot establish rendered gameplay. If desktop access is
unavailable, continue independent work and report that acceptance gap explicitly.

Verify title/menu navigation, starting play, visible scene updates, movement and
game-specific actions, working controller input, and audible audio. Check a
meaningful transition and save/reload when available in the tested path. Retain a
small deterministic replay in `games/<game>/` when it supports reproduction.
Write the runtime's text format directly: zero-based frame, button mask, stick X
and stick Y. Do not add JSON copies or conversion scripts.
Inspect captures visually. Separate presentation counts from actual game progress.

Build and run Release through the same exercised path; Debug success alone is
insufficient. Check a normal run without capture overhead for crashes, timing,
audio underruns/resets, and unintended routine output. Record duration, frame/task
counts, replay, and evidence paths. Do not infer game FPS from helper benchmarks
or claim full-game support from startup coverage and one playable scene.

For Release apps without an input-replay option, use the shared X11 keyboard
driver instead of rewriting desktop automation:

```sh
.venv/bin/python tools/desktop_replay.py \
  --executable build/<game>-release/bin/<game> --frames 4200 \
  --input games/<game>/play-through.txt \
  --output build/<game>-release/acceptance \
  --capture-at 29 --capture-at 49 --capture-at 65
```

It sends keys and captures only the window owned by its launched process, writes
`run.log`/`run.json`, and applies a wall-time limit. Captures require ImageMagick's
`import`; omit `--capture-at` when it is unavailable. Omit `--input` for an idle or
attract-mode run. This uses wall time at 60 Hz and maps nonzero analog axes to the
shared renderer's arrow keys, so it approximates a Debug replay. Inspect the
captures to confirm menu navigation and actual gameplay; a clean process exit
alone cannot establish them. Use the game's Debug replay for frame-exact input.

After the game runs, run focused checks for the shared code actually changed and
smoke an affected existing game. For emitter changes, regenerate Debug/Release,
inspect affected MIPS semantics including delay slots/branch-likely where relevant,
and verify Debug PC tracking stays compiled out of Release. Keep temporary
verification harnesses under ignored `build/` or `/tmp` and
remove them after recording the result. Do not add standalone test/check scripts
to the game layout.

## 7. Clean tests and remaining useless files before finishing

Cleanup is part of completing the port. Inspect the final tracked and untracked
diff against the starting status and identify files created by this work.

- Remove temporary tests, throwaway harnesses, one-off ROM scanners, scratch
  scripts, experimental patches, duplicate fixtures, unused copied game code,
  obsolete launchers, and abandoned configuration. Consolidate useful analysis
  under `tools/analysis/` or in the shared Debug support.
- Remove diagnostic logging/probes from normal Release play. Keep useful
  reproducible replay inputs and maintained investigation tools;
  remove obsolete validation harnesses without masking unresolved failures.
- Clean task-created disposable binaries, logs, WAVs, RAM dumps, screenshots,
  caches, and intermediate reports once their findings are recorded and they are
  no longer needed. Preserve evidence and matching build artifacts needed for an
  unresolved crash. Keep generated outputs under ignored `build/`, and private
  runtime data under ignored `local/`; commit only intentional documentation images.
- Before deleting a file, check imports/includes, CMake, generation dependencies,
  presets, editor tasks, and documentation references. Preserve required
  inventories, fingerprints, adapters, licenses, user ROMs, saves, texture packs,
  and unrelated existing files. Use targeted deletions; do not blanket-clean the
  worktree or shared `local/` and `build/` trees.
- Trace each retained Python helper to a generation import or maintained command,
  and each JSON file to a reader or profile declaration. A cache glob or editor
  project entry is not a consumer. Delete one-off analysis/import scripts once
  their reviewed results are recorded, plus unused replay fixtures and reports.
  Remove their documentation and project references in the same change.
- After cleanup, regenerate/build in a fresh directory when needed to show the
  port does not depend on deleted scratch artifacts. Rerun the affected acceptance
  path if executable inputs changed. Run `git diff --check` and review status for
  leftover references and accidental generated/private files. Run `tools/format.sh`
  and regenerate editor projects with `python3 tools/msvc_solution.py`.

Update the game's README, root game/import/build lists, and
[docs/status.md](docs/status.md) with the exact ROM revision, commands, observed
milestones, remaining unsupported paths, and unverified progression. Replace
stale instructions rather than preserving multiple competing workflows.

Finish with copy-pasteable repository-root build/run commands, what was observed
in gameplay, what checks passed, any concrete remaining blocker, and the cleanup
performed. Clearly distinguish playable acceptance from complete conversion.
