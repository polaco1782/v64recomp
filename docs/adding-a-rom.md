# Adding a ROM and debugging a new port

Importing a ROM for an existing game and adding support for a different game are
different amounts of work. For an already supported revision, follow the ROM
import commands in the [README](../README.md#build-and-play). A new game needs
verified CPU mappings, discovery metadata, native services, a runtime application,
and graphics/audio support. Changing the filename or SHA-1 alone does not port it.

This guide follows the current repository implementation. Run shell commands from
the repository root. `newgame-us` is a placeholder for your new game ID; replace
it consistently. Addresses in the Duke examples apply only to that pinned ROM.

## 1. Prepare the tools

Install the build dependencies listed in the README: Python 3.11+, a C/C++
compiler, CMake, Ninja, OpenSSL 3, SDL2, libcurl, OpenGL ES 3 headers and a
GLES3 driver. Set up the Python environment:

```sh
python3 -m venv .venv
.venv/bin/python -m pip install -r requirements.txt
```

Agents must run the tested repository command for each supported operation,
including one-off checks. See [the mandatory tool rule](../AGENTS.md#required-rom-investigation-tools).
Run `.venv/bin/python tools/analyze.py --help` to list analysis commands and
append `--help` to a subcommand for its accepted inputs.

| Tool | Purpose |
| --- | --- |
| GDB | Stop at runtime failures, inspect host and guest state, catch native faults, interrupt hangs, set watchpoints. |
| `tools/analyze.py diagnose` | Collect verified mapping, coverage, callback, crash and RSP evidence for one ROM issue; see [the model workflow](rom-diagnostics.md). |
| `tools/compare_native_hooks.py` | Report potential SDK variants for full-body/ABI review against exact catalog bodies in private reference ROMs; never installs hooks. |
| `tools/analyze.py sdk-symbols` | Match SDK signatures in the verified analysis image and report names, confidence, caller evidence, hardware-access candidates and native-handler coverage without changing discovery. |
| GNU binutils: `nm`, `addr2line`, `objdump` | Find missing host symbols and resolve native addresses against the matching executable. |
| `tools/analyze.py rom` | Identify a ROM before a profile exists; show normalized hashes, header, bytes, disassembly and range hashes. |
| `tools/import_rom.py` | Normalize and import a ROM after its profile pins size and SHA-1. |
| `tools/discover.py` | Follow CPU control flow using explicit load mappings; write `symbols.json`. |
| `tools/translate.py` | Audit instructions and targets; write `coverage.json`, optionally emit C. |
| `tools/generate_game.py` | Run registered game preparation, discovery, translation and CMake source splitting. |
| `tools/package_rom.py` | Create an embedded content image by zeroing verified CPU instructions while preserving cartridge offsets; see [ROM packaging](rom-packaging.md). |
| `tools/analyze.py address` | Resolve a guest address to section, byte offset, entry/instruction ownership, gaps, errors and known references. |
| `tools/analyze.py disassemble` | Resolve a generated name such as `recomp_s3_7f068008` through `symbols.json` and show verified MIPS plus recompiled x86-64 instructions when a build executable is available. |
| `tools/analyze.py dump-cpu` | Export all checked CPU text as a packed binary, disassembly and address manifest, plus the separate IPL3 boot block; see [CPU code dumps](dumping-cpu-code.md). |
| `tools/analyze.py callbacks` | Find callback address materializations, direct/checked callers and bounded data pointers; show MIPS context, ownership and fingerprints without changing discovery metadata. |
| `tools/analyze.py candidates` | Find potentially missing entries from owned address-producing code, image-wide pointers, stack frames and direct calls in candidate bodies; report bounded control-flow and ownership checks. |
| `tools/analyze.py export-rom` | Export and verify the same prepared CPU image used by discovery, including decompressed code. |
| `tools/analyze.py crash` | Summarize a controlled crash and resolve native frames with `addr2line`. |
| `tools/desktop_replay.py` | Replay text inputs in the launched app's X11 window, capture Release scenes and record the bounded process result. Use `--save FILE` for a dedicated replay save. |
| Optional MIPS disassembler/decompiler, such as Ghidra | Investigate loaders, BSS bounds, callbacks and data structures. Configure big-endian VR4300/MIPS III semantics and the verified address mapping. |

System tools such as GDB and binutils must be installed on the host. The shared
project scripts live in `tools/`; ROM-specific preparation and adapters belong
in `games/<game>/`. Rabbitizer, pinned in `requirements.txt`, supplies the scripts'
MIPS decoding. A matching original ELF/map helps name functions but is not required.

## 2. Identify the exact revision before importing it

```sh
.venv/bin/python tools/analyze.py rom '/path/to/New Game.v64'
```

Record the normalized SHA-1, ROM size, header entry, country and revision bytes in
your port notes. SHA-1 here identifies the complete normalized ROM; the title and
revision byte alone cannot establish that the bytes match. The inspector accepts
`.z64`, `.v64` and `.n64` byte orders based on magic, independently of filename.
It reads the input without modifying it. Profile hashes refer to big-endian bytes,
so hashing the original byte-swapped file with `sha1sum` gives a different result.

Create `games/newgame-us/README.md` with the identity, initial evidence and current
milestone. Keep ROMs and extracted images in ignored `local/` or `build/`.

## 3. Recover the ROM-to-RAM mappings and boot state

Start with the entry address in the ROM header, then inspect IPL/startup code to
establish which ROM bytes it loads there. Determine each CPU code region's source
offset, guest address and byte size. Also identify BSS clear bounds, startup
parameters, RAM size, thread objects/stacks and scheduler globals. Do not infer a
code region's end from the end of the ROM: ROMs contain data and RSP microcode.

For an uncompressed mapped range:

```text
ROM offset = region.rom_offset + (guest_address - region.vram)
```

For example, Duke's profile maps ROM `0x1000` to guest `0x8004b400`. Therefore
guest `0x8004b450` corresponds to ROM `0x1050`. Inspect it with:

```sh
.venv/bin/python tools/analyze.py rom local/duke.us.z64 \
  --offset 0x1050 --vram 0x8004b450 --size 0x40
```

The disassembler uses your supplied mapping; readable assembly is evidence to
investigate, not proof that a region is executable code. Check branches, delay
slots, callers and loaders together.

For compressed/paged code, implement deterministic preparation in
`games/newgame-us/generate.py`, exporting:

```python
def prepare(rom: bytes, profile: dict, output: Path) -> tuple[bytes, dict]:
    # Verify compressed inputs and decoded sizes/hashes.
    # Return an analysis image containing decoded code, and updated mappings.
    ...
```

For preparation that uses only ROM bytes and profile data, a game can expose the
same logic through `prepare_analysis(rom, profile)`. The analysis tools use this
hook for read-only inspection without allocating a temporary directory.

An explicitly downloadable demo may also export `ensure_rom(profile)` from its
`generate.py`. The driver calls it before loading the ROM or checking the
generation cache. Keep the pinned source URL, size and checksums in that game's
single profile. Bad Apple and Media Player import the shared fetch/cache helper
from `tools/fetch_rom.py`. This is an opt-in build prerequisite for those homebrew
targets, not a default download policy for commercial games. The helper downloads
atomically into ignored `local/`, reuses a verified cache offline, and rejects
mismatched local files.

Examples are OOT's [Yaz0/overlay preparation](../games/oot-us-v12/prepare.py)
and Perfect Dark's [RareZip preparation](../games/perfectdark-us-v11/generate.py).
Preparation may append decoded sections to the analysis image. Their reported
offsets then refer to that image, not to compressed cartridge offsets. Keep the
original normalized cartridge as the runtime ROM and reproduce the game's actual
loading/paging/overlay behavior in its adapter.

For overlays that occupy the same guest addresses at different times, declare a
shared `overlay_group` on the initially unloaded regions. OoT instead assigns
overlays separate analysis addresses and relocates them at runtime. Preserve
the section identity when checking SDK routines in either layout. For a CPU TLB
address, trace the refill or mapping that makes the page accessible.

## 4. Write the pinned profile and import the ROM

Create `games/newgame-us/profile.toml`. The following is a concrete **Duke-only
example of the minimum static-discovery fields**, not values to reuse in a new
game. Replace all identity and mapping values with your measured results:

```toml
[game]
name = "Duke Nukem 64 (US)"
rom = "../../local/duke.us.z64"
rom_sha1 = "98d6778004becc672eba0a5e887f6e3f3d1b5c15"
rom_size = 0x800000
ram_size = 0x800000
entry_symbol = "entry_point"
code_sections = [".main"]
boot_sections = [".main"]

[discovery]
regions = [{name = ".main", vram = 0x8004b400, rom_offset = 0x1000, size = 0xbf880}]
```

`discovery.entry_vram` can override the header entry for a verified analysis
layout. `game.fpu_fr` defaults to 0; use 1 only when the game uses independent
64-bit FPRs, and set `RecompSchedulerConfig.fpu_fr1` consistently in both builds.
The runtime `[bootstrap]` fields are consumed by your game's config generator;
they are not a universal loader that automatically boots every profile.

Add checked roots, transfers, tables, hooks, boundaries and checkpoints directly
to this same `profile.toml` as the investigation advances. Every game uses one
complete profile for ROM import, source generation and diagnostic tools.

Once the new profile has the correct `game.rom`, size and hash:

```sh
.venv/bin/python tools/import_rom.py \
  --profile games/newgame-us/profile.toml --rom '/path/to/New Game.v64'
```

Import verifies identity before writing and refuses to overwrite different bytes.

## 5. Discover a small startup path and audit it first

For a flat image whose mappings are already present in the profile:

```sh
.venv/bin/python tools/discover.py \
  --profile games/newgame-us/profile.toml \
  --output build/newgame-us-report/symbols.json
.venv/bin/python tools/translate.py \
  --profile games/newgame-us/profile.toml \
  --metadata build/newgame-us-report/symbols.json \
  --output build/newgame-us-report --report-only
```

The standalone CLIs do not run a game's `prepare()` or `finalize_metadata()`.
For compressed code or game-specific finalization, register the generator as
described in step 7, then use:

```sh
.venv/bin/python tools/generate_game.py --game newgame-us \
  --output build/newgame-us-report --report-only
```

Read these artifacts before trying to compile:

| Artifact | Evidence to inspect |
| --- | --- |
| `symbols.json` | `sections`, function names/aliases, `instruction_addresses`, `discovery_errors`, `unvisited_ranges`, discovery origins and issues. |
| `function-candidates.json` | Unregistered entry candidates, source sites, first-16-byte fingerprints and bounded body checks. Generated before translation for every game; candidates are not added to the registry automatically. |
| `coverage.json` | `summary`, each function's `status` and `errors`, metadata issues and code inventory completeness. |
| `pending-boundaries.json`, if the adapter emits it | Explicit unimplemented function bodies that will fail if reached. |

The normal loop is: inspect the first unsupported site, correct the mapping or
metadata/service, regenerate, and check that the specific error disappeared.
An inventory with many `ready` functions may still omit callbacks and overlays.
Unvisited bytes may be data or code; do not mark all gaps as code or claim a
complete port from a report-only run.

## 6. Resolve native services, callbacks and computed jumps

Use the shared libultra catalog for both public calls such as `osRecvMesg`
and internal helpers such as `__osSiRawStartDma`. Discovery checks the ROM
for known bodies automatically. To investigate what is still running as
translated code, scan the prepared image and its matching metadata. Choose a
new output directory on each run.

```sh
.venv/bin/python tools/analyze.py sdk-symbols --game newgame-us \
  --metadata build/newgame-us-report/symbols.json \
  --output build/newgame-us-report/sdk-symbols
```

1. **Find the caller.** In `report.json`, inspect candidate ownership, section,
   callers and native status. Start with calls from selected translated code.
   Follow checked indirect transfers, thread entries and callbacks as well as
   direct calls. For a caller already replaced, inspect the native handler to
   see which guest helpers it actually invokes. Use `--scope sections` to find
   an otherwise hidden helper. That scan also covers data and interior labels.
   Record dormant paths and ambiguous matches separately from live SDK gaps.
   [Report fields and confidence](native-hooks.md#identifying-rom-routines-and-reviewing-handler-gaps)
2. **Prove the SDK variant.** Inspect the complete linked routine, including
   its delay slots, arguments, return values, callees and the globals they use.
   Small getters and queue wrappers can look identical after relocation while
   operating on game data. Once ownership and ABI are established, add the
   variant to the symbol's `native_signatures` in `tools/symbols.json`. Record
   the prefix (`expected_words`), `body_size`, full-body `sha256` and
   `handler`. Use the catalog's linked-callee, address-operand or placement
   checks wherever binding depends on them. Leave uncertain bodies translated.
   [Catalog and signature examples](native-hooks.md#native-replacements)
3. **Implement the observable operation.** Reuse or extend `runtime/os/` and
   expose the shared handler through `include/recomp_os.h`. Trace the effects
   the guest can observe, including result registers, RAM writes, blocking,
   DMA direction, busy/error status and completion delivery. Route direct
   hardware accesses through the shared memory and device implementations.
   For example, Majora's Mask opens the save image with `recomp_flash_open`.
   Its original save worker uses shared SDK handlers and the PI/FlashRAM
   device for erase, write-buffer DMA, page programming and reads. A new
   FlashRAM game can use the same path. Bind disabled debugger/RDB routines
   to `recomp_os_skip` with the checked return convention. Keep genuinely
   game-owned loaders or extensions in the game directory. [FlashRAM behavior](os-emulation.md#flashram-saves)
4. **Check the generated result.** Remove the superseded per-game hook and its
   registration because an explicit profile replacement takes precedence at
   its address. Regenerate, confirm the selected entry is `hooked` in
   `coverage.json`, and verify the handler in the generation log or generated
   C. GoldenEye retains an `osRecvMesg` override for its graphics wake on the
   scheduler thread. Other ports use the shared queue service. [GoldenEye's scheduler](../games/goldeneye-us/README.md#performance-investigation)

Callbacks often enter through pointers in data or through `jalr`, so direct-call
discovery can miss them. Investigate pointer source, loader and surrounding code
before adding a `[discovery]` root. Partial checked entry inventories use:

```json
{
  "format_version": 1,
  "rom_sha1": "<SHA-1 of the actual discovery image>",
  "complete": false,
  "entries": [
    {"vram": 2147487744, "origin": "checked-root", "sha256": "<SHA-256 of first 16 bytes>"}
  ]
}
```

That address is illustrative. Set `discovery.entry_inventory` to the inventory's
path relative to the profile. Record why each entry is a function. The helper
functions in `tools/metadata_candidates.py` propose pointer/materialized-address
candidates; they are not a standalone CLI or proof of code. Full classifications
have a different schema validated by `tools/code_inventory.py`.

Review `function-candidates.json` before progressing a partial port. Generation
scans address arithmetic, register copies, stored addresses and call arguments
in owned code, plus aligned pointers throughout the verified analysis image.
The image-wide scan also sees script operands and asset callback records outside
the CPU load mappings. A bounded body probe checks instruction validity, control
flow and overlap with owned code; clean candidate bodies expose further direct
callees. Checked switch-table words and already owned interiors are excluded.
Stack frames supply additional candidates for routines without pointer references.

Run the static preflight before the first desktop run and after each reviewed
discovery batch:

```sh
.venv/bin/python tools/analyze.py review-candidates --game newgame-us \
  --build-dir build/newgame-us-debug --preflight
```

This refreshes report-only generation, ranks callback argument families, collects
all selected translation gaps and scans SDK boundaries in one command. It leaves
the profile and executable untouched. Reports live in
`build/newgame-us-debug/candidate-review/newgame-us/preflight/`; read
`summary.json`, `ranked.json` and the linked SDK report. Review a shared callee's
callback ABI and all its producers together, register the verified family, then
repeat until the newly exposed static gaps have been addressed. Build and run
after that pass. Runtime evidence remains necessary for mutable dispatch tables,
loaded sections and gameplay behavior.

`stack-argument` evidence identifies an o32 outgoing stack word, its store and
the call that receives it, including stores in delay slots. Unknown/partial
overwrites, frame changes, joins and intervening calls discard that evidence.
The ranked `callback_groups` collect targets by callee and argument location;
an address passed as an integer or data pointer still needs to be ruled out.
No argument family is automatically promoted solely because its bodies decode.

The ranked `object_callback_groups` connect constant pointer stores with indirect
calls loading the same object-field offset. Review the constructor, object
identity (including embedded subobjects), consumer and full target bodies
together. Equal offsets in unrelated structures are only a search hint.
`analyze.py candidates` follows ordinary and branch-likely null checks before
a `jalr`. On the non-null path a `beql` skips its delay slot. When paths
converge, the report retains each field load PC if the base register and field
offset agree across the incoming paths. For indexed
callbacks, the report follows straight-line shift/add/shift arithmetic such as
`((index << 2) + index) << 2` to identify a 20-byte record stride. Verify the
selector's bounds independently before declaring a checked `function_tables`
entry. The scan can continue into adjacent data past the last reachable row.
`summary.json` also lists calls that still rely on runtime registered targets;
zero translation errors does not establish complete callback coverage.

`tools/analyze.py probe-roots` follows a proposed root through normal discovery
without changing checked inputs. `tools/analyze.py review-candidates --roots-only --codex`
uses that probe, asks Codex to verify the entry and its pointer source, and
keeps an accepted root in `profile.toml` only after ROM and generation checks.
Subsequent builds reuse the saved root without another AI review. The
`candidate-review-roots` CMake target runs a bounded batch of this review.
`candidate-review-tables` checks indirect-call groups. Games opting into
`auto_candidate_review` run both bounded reviews when their checked profile or
runtime missing-call requests change; the saved profile and marker keep routine
builds from repeating Codex review.
If an indirect caller has no proven selector bound, review its individual
ROM pointer slots as possible roots instead of declaring an unbounded
`function_tables` entry. Keep only distinct closed bodies that pass normal
discovery and translation.

Discovery also follows proven constant callback flows automatically for partial
profiles with checked registered-call policy. It traces entry arguments through
register copies along a callee's owned control flow to `jalr`, including delay
slots, branch-likely paths and call clobbers. If an owned caller passes a constant
mapped code address in that argument, discovery adds the unowned target and
repeats until no new entries appear. Constant `jalr` targets are handled too.
This also covers incoming o32 stack arguments when exact entry-relative SP
adjustments prove the load in the straight entry prologue, before control flow
or a possible incoming-area write. A callback
already captured in a saved register remains traceable across calls.
The fully fingerprinted shared `osCreateThread` handler establishes its deferred
entry argument directly; discovery records that native ABI and body SHA-256.
Constant calls to an entry sharing a translated function's terminal `jr ra`
delay word remain discoverable. Only that single shared instruction is allowed;
the ordinary overlap validator still rejects other interior entries.
Recovered functions have origin `inferred-callback` and `entry_sources` recording
the caller, instruction word, argument, callee and consuming indirect-call sites.
Mutable memory values, raw pointer matches and prologue guesses do not authorize
this inference; complete checked code inventories retain their existing entries.

Reports in `build/` are ignored by Git. Preserve manual callback decisions in the
game's checked `startup-entries.json` or code inventory, with its analysis ROM
identity, entry fingerprint and useful source evidence. A callback fully
recovered by proven shared inference needs no duplicate root; inspect its
`entry_sources` and document the reviewed ABI in the port notes. Keep a
`checked-root` when manual evidence is still required. Generation does not
rewrite these inputs; speculative candidates remain diagnostic output.

To collect source evidence for existing entries too, such as a callback that
previously crashed and has since been registered:

```sh
.venv/bin/python tools/analyze.py candidates --game duke-zero-hour-us \
  --metadata build/duke-zero-hour-us-debug/generated/duke-zero-hour-us/symbols.json \
  --include-registered --output build/duke-zero-hour-functions.json
```

`likely` prioritizes review; it does not prove function boundaries or callback ABI.
`review` retains uncertain bodies and weaker evidence. Random pointer-only hits
that fail the body check are counted separately. Check each source, the actual
table/bytecode consumer and the complete body before adding a checked entry or
table to discovery. This scan does not recover code that preparation has not
decompressed/mapped, runtime-generated addresses, or relocated pointers whose
source representation differs from the mapped address.

For `unresolved indirect transfer`, inspect the exact `jr`/`jalr` and preceding
instructions, including the delay slot. Determine whether it is a switch, callback,
tail call or saved return. A checked switch table needs its instruction `pc`,
`expected_word`, `table_vram`, `count` and SHA-256 of all table bytes. Derive the
count from the bounds check, not from how many following words resemble pointers.
`jump_tables` describes local computed jumps; `function_tables` describes indirect
calls. Explicit `transfers` handles proven fixed target sets and return patterns.
Use `restrict_targets = true` on a complete function table to emit checked
targets at that site when the profile also allows registered indirect calls.
The existing [Duke startup metadata](../games/duke-us/profile.toml) provides examples.

Keep these declarations in the game's single `profile.toml`, including overlay
load mappings and game-specific table configuration. Do not keep a second JSON
configuration inventory for dispatches or overlays. Compressed tables use the
same `jump_tables` / `function_tables` fields; the game's `prepare()` resolves
their bytes and preserves the instruction, bounds, fingerprint and target checks.
For example, GoldenEye resolves its `jump_tables` from verified decompressed
startup data, while OoT reads its overlay mappings from `discovery.overlays`.
ROM-bound JSON code/entry inventories remain separate evidence files.

For fixed-address overlay slots, give overlapping discovery regions the same
nonempty `overlay_group`; these sections must start unloaded. Add `section` with
the region name to partial entry-inventory roots and dispatch declarations whose
addresses overlap. Discovery follows calls and local flow in the current
section. Cross-section calls into an ambiguous slot need a section-qualified
checked root at the target. Runtime lookup still requires exactly one loaded
function at that address; the game loader must invalidate the old section and
verify the complete replacement before activating it. Auto-detected native
bodies retain their section identity, and custom hooks in an overlapping slot
also need `section`. Verify overlay loading, switches and native dispatch with
the exact ROM and the affected gameplay path.

`allow_registered_indirect_calls` permits runtime lookup only with a checked
code/entry inventory. It does not discover missing entries or make arbitrary
targets safe. Keep loaded-section and `prepare_call` checks on direct calls too.
An `unsupported_function` boundary can make an explicitly partial build possible;
reaching it remains a porting failure to investigate.

## 7. Add the native application and CMake integration

Use this required layout for every game, retaining all game-specific state under
its directory. [AGENTS.md](../AGENTS.md) defines the repository-wide rules for
models adding or extending ports:

```text
games/newgame-us/
  README.md
  profile.toml
  generate.py
  audio.h
  ...                       # shared headers, loaders, hooks and adapters
  startup-entries.json       # when checked callback roots are available
  CMakeLists.txt
  main.c                    # one entry point and lifecycle for both builds
  *.txt                     # maintained replay inputs, when useful
```

Keep one complete `profile.toml`; do not add game profile inheritance chains or
alternative profile filenames. Keep all headers and shared adapters in the parent
directory. Both configurations compile the same `main.c`; do not add `debug/`
or `release/` source folders, separate entry points, or thin runner wrappers.
Keep the common startup and frame loop together, with small
`#ifdef RECOMP_DEBUG` blocks for game-specific diagnostics. Independent input,
graphics, paging or codec adapters may remain separate root-level files.
Every Python helper must serve generation or a documented, maintained command;
every JSON file must have a reader or profile declaration. Editor entries and
cache globs do not establish use. Remove one-off scanners/importers after their
reviewed findings are recorded, and keep replay inputs in the runtime's text
format without JSON duplicates.

Read an existing app for structure, then replace its ROM-specific assumptions.
[Duke's main.c](../games/duke-us/main.c) is a compact example, but its
thread addresses, timing calibration and audio profile are Duke-specific.

1. Export `write_config(profile, metadata, output, startup)` from `generate.py`.
   It writes the generated `game_config.h` consumed by `main.c`: pinned identity, boot addresses,
   runtime globals and any adapter descriptors. Add `prepare`,
   `finalize_metadata` or `configure_translation` only when needed, with checks.
   The shared driver calls preparation before discovery, finalization before
   saving metadata, and translation configuration only for actual generation.
   A game that needs to adjust decoded operands can export
   `customize_instructions(metadata, decoded, replaced)`. It checks the original
   instruction words and edits the decoded instructions in place for normal
   generation, coverage reports and live modules. It returns any additional
   coverage fields. Duke uses this hook for its expanded DukeMatch player tables.
   An optional `write_report(rom, profile, metadata, report, output)` writes
   game-specific analysis after translation in both generation and report mode.
   Set `REQUIRE_COMPLETE_INVENTORY = True` only for a complete CPU inventory;
   this retains the translator's discovery-issue and unresolved-boundary checks.
2. Initialize `Runtime` with the generated registry and boot-section states,
   verify/attach the original ROM through `recomp_game_rom`, load the verified
   initial CPU bytes, and supply the measured boot parameters. Preserve the
   ROM's BSS clear and establish when its scheduler globals are safe to use.
   The ROM helper installs the shared crash reporter. Use `recomp_fail(message,
   address)` or `recomp_game_require(condition, message, address)` for all fatal
   errors in either mode; keep crash serialization and diagnostic capture in
   the core rather than adding a game-specific handler.
3. Configure clock, scheduler, platform, IO and task services using the measured
   guest globals. Enter a libultra cartridge through
   `recomp_run_ipl(rt, entry, fpu_fr1)` using the ROM's entry and FPU mode.
   Its startup code establishes its stack and creates the first real
   `OSThread`. The first `osStartThread` that makes a thread runnable returns
   control to the host for dispatch, including at priority zero. The IPL
   context uses host storage. [Cartridge startup and guest threads](threading.md)
4. Create the renderer and audio backend. Identify actual task types and microcode
   from submitted tasks. For RSP audio, pin the bootstrap, executable text and overlays in `[audio.rsp].images`
   and bind the generated program in `audio.h`. Supply any required graphics
   extensions; an unknown RSP task is not fixed by declaring it standard graphics
   or skipping it. For Zelda-style JPEG tasks, declare the task descriptor and initialized data
   in `[jpeg]`, reference the checked bootstrap variants and JPEG text in `[jpeg.rsp]`,
   and link `recomp_jpeg`.
   For an SP-only task with a fixed descriptor, fixed `ucode_data` and no
   command list, pin the 64-byte descriptor, data and text in `[rsp.fixed_task]`.
   Name its bootstrap variants from `[graphics.rsp].images`. Ocarina of Time
   uses `recomp_rsp_fixed_task_matches` to validate the task at load and
   `recomp_rsp_run_sp_only` to execute its program.
   Declare graphics RSP images and their verified identities in the game profile.
5. Run the scheduler, input, presentation and deadlines from the app loop.
   Use `recomp_game_input`, `recomp_game_present` and
   `recomp_game_audio_create` from `game.h` so shared Debug replay, captures and
   audio recording work after game-specific input mapping. Keep SDL
   input/window operations and RSP task execution on their owner thread. Drain pending rendering work and destroy backends before runtime teardown.
   Once the guest clock follows wall time, use `recomp_game_pace(rt, deadline)`
   between presentations so VI/AI/timers and queued RSP completions remain
   serviced. The emitter recognizes an empty branch-to-self or a verified
   `osYieldThread` loop with NOP delay slots. The scheduler can park a
   priority-zero thread at those loops while device and memory polls keep running.
   Keep synthetic-clock bootstrap, calibration, busy-poll handling and
   frame-exact diagnostic routes in the adapter when they need different
   behavior. See the game-by-game [pacing policy](profiling.md#frame-pacing-and-stutter).
6. Parse options once with `recomp_game_options` in `main`. Debug automatically
   supports `--input`, `--wav`, `--audio-trace`, `--capture-every` and
   `--trace-calls`. Core dispatch retains the last 128 guest-call addresses.
   Do not add per-game argument adapters, controller replay parsers, report writers or
   standalone test/check scripts. Keep essential ROM and runtime validation in
   both builds. See [Debug options](debugging.md) for input and output formats.

Organize `main.c` in this order: includes, game state, static helpers and native
hooks, then `main`. This outline shows the shared lifecycle; `game_init`,
`game_step` and `game_destroy` stand for your ROM-specific static implementations
in the same file, not runtime APIs or a second runner translation unit:

```c
#include "game.h"
#include "game_config.h"
#include "generated.h"
/* Game state and ROM-specific static helpers go here. */

int main(int argc, char **argv) {
    RecompGameOptions options;
    int parsed = recomp_game_options(argc, argv, &options);
    if (parsed)
        return parsed < 0 ? 2 : 0;

    Game game; /* Define only the state this title needs. */
    game_init(&game, &options); /* Runtime, recomp_game_rom, services and backends. */
    recomp_run_ipl(&game.runtime, BOOT_ENTRY, false); /* Example cartridge with FR=0. */
    uint64_t deadline = recomp_game_monotonic();
    for (uint32_t frame = 0; !options.frames || frame < options.frames; frame++) {
        RecompPad pad = {.connected = true};
        if (!recomp_renderer_input(game.renderer, &pad))
            break;
        recomp_game_require(recomp_game_input(&game.runtime, 0, &pad), "controller update failed", 0);
        game_step(&game); /* ROM-specific scheduler budget and device service. */
        recomp_game_require(recomp_game_present(game.renderer), "presentation failed", 0);
#ifdef RECOMP_DEBUG
        /* Only necessary, title-specific diagnostics; no second loop. */
#endif
        deadline = recomp_game_next_deadline(deadline, 16666667); /* Use the title's verified period. */
        recomp_game_pace(&game.runtime, deadline);
    }
    game_destroy(&game); /* Audio, renderer, runtime, owned ROM allocation. */
    return 0;
}
```

Use the entry constant emitted by the game's config generator and the FPU mode
verified in step 4. Use the title's measured timing and scheduler budget. Create audio
through `recomp_game_audio_create` during initialization. Do not leave empty
conditional blocks, placeholder types or speculative helpers in the finished port.

The minimal game `CMakeLists.txt` is:

```cmake
set(RECOMP_ROM "${CMAKE_SOURCE_DIR}/local/newgame.us.z64")
set(RECOMP_SAVE "${CMAKE_SOURCE_DIR}/local/saves/newgame-us.eeprom")
# Set RECOMP_GAME_SOURCES here if the adapter needs additional translation units.
# Use parent-folder paths for shared sources, e.g. set(RECOMP_GAME_SOURCES pager.c).
# main.c is automatic in both builds; RECOMP_DEBUG guards optional diagnostics.
include("${CMAKE_SOURCE_DIR}/cmake/Game.cmake")
```

Use the actual save medium/path; add required target libraries after the include.
Register `newgame-us` in **both** root `CMakeLists.txt`'s `RECOMP_GAMES` and
`tools/generate_game.py`'s `GAMES`. The driver uses `profile.toml` and `generate.py`
in every game's parent directory. Shared headers belong there too; CMake includes
that directory and the generated output directory in both builds.
Explicit CMake configurations then work without presets:

```sh
cmake -S . -B build/newgame-us-debug -G Ninja \
  -DRECOMP_GAME=newgame-us -DCMAKE_BUILD_TYPE=Debug
cmake --build build/newgame-us-debug -j 4
```

Add one configure preset named after the game ID. Inherit `game`, add its
normal (`compile`) and preparation (`prepare`) build presets, and a matching
workflow that runs configure, preparation and build. Use the same layout as
`sm64-us` in `CMakePresets.json`. The flag launcher discovers games from
the workflow list. For example, `python3 tools/build.py newgame-us --debug`
runs the native Debug workflow with four compiler jobs. Add optional VS Code entries in `.vscode/tasks.json` and
`.vscode/launch.json`. Update the root import/game lists and `docs/status.md` with
the actual milestone. `cmake/Game.cmake` handles generated-source caching/splitting,
mode-specific app selection, debug flags, and `run`/`report` targets. Configuration
errors from generation are recorded in `build/newgame-us-debug/generation.log`.

### Game-side frame-rate patches

Start with the game's main loop and its framebuffer exchange. Use the ROM
disassembly to trace which code waits for retraces, computes elapsed time,
advances simulation and builds the next display list. Two games can both
draw at 30 FPS and require different patches.

* Banjo-Kazooie has a map setting for the number of retraces between frames.
  Selecting the game's one-retrace setting during play lets its VI manager
  keep the original swap and elapsed-time logic. See the [Banjo profile](../games/banjo-kazooie-us/profile.toml).
* Quake 64 measures gameplay time in elapsed retraces. Its patch lowers the
  minimum wait for a swap and wakes the game's graphics scheduler when new
  work arrives. See the [Quake profile](../games/quake-us/profile.toml).
* GoldenEye's graphics scheduler can already produce a frame per retrace.
  During missions its patch wakes the scheduler as soon as a new graphics
  task is ready. The level timer still measures elapsed retraces.
  See the [GoldenEye port](../games/goldeneye-us/README.md).
* Quake II can also draw every retrace. At that rate its integer game clock
  loses part of a millisecond each frame. The single-player patch carries
  that fraction forward and keeps the next 100 ms entity and weapon update
  aligned with the previous deadline. Each `sw` site has a checked
  `store_handler` in the [Quake II profile](../games/quake2-us/profile.toml).
* Doom 64 has a fixed-rate ticker. Its game-side drawer can sample the world
  twice per tick. The extra draw must preserve actor state and avoid consuming
  random numbers or advancing sky animation twice. See the [Doom drawer](../games/doom64-us/frame_rate.c).
* Duke Nukem 64 already has a draw routine that accepts a fraction of a
  simulation tick. Its patch runs the normal update every two retraces, draws
  halfway between the two poses immediately after the update, then draws the
  endpoint on the following retrace.
  See the [Duke frame hooks](../games/duke-us/main.c).

Keep the addresses and handlers with the game. Register the smallest appropriate
CPU hook in its `profile.toml`, including the owning function's verified hash
and any affected instruction words. Guard the changed behavior with
`recomp_game_60fps()` from `game.h`. Set `RECOMP_GAME_60FPS` to `ON` in the
game's `CMakeLists.txt` before including `cmake/Game.cmake`. This enables the
shared launch option and Windows checkbox. The game continues to build and
submit its own display lists through the existing renderer interface.

Quake's `after_call_hooks` run after specific direct `jal` instructions.
Each entry identifies the caller, its full-body SHA-256 and the call site's
instruction word and target. The original callee returns before the game
handler receives the runtime and read-only CPU context. A `local_word_branches`
entry can match the value read by a verified `lw` and jump to an existing
forward instruction in the same function, as Quake does for its scheduler
wake message.

Replay the same gameplay inputs with `--60fps` and `--native-fps`. For a
game that flips framebuffers, compare `vi_swap_count` in the timing CSV over
equal wall-clock gameplay intervals. Check movement distance, animation and
weapon timing, menus and audio against the original timing. Quake can submit
several graphics tasks per displayed frame, so its task count alone cannot
establish the drawing rate. [Timing CSV fields](debugging.md)

## 8. Track a missing symbol or guest function

First classify the failure:

| Message or symptom | Where to investigate |
| --- | --- |
| Compiler says an identifier is undeclared | Missing C declaration/header, or wrong generated config. |
| Linker says `undefined reference to recomp_...` | Native handler absent, wrong linkage, or source/library omitted from CMake. |
| Generator says symbol/root missing or ambiguous | Names/aliases, mappings, checked roots and profile inheritance. |
| Runtime says `unregistered or unloaded function` | Guest target lacks an entry, or its section/overlay is not active. |
| Runtime says `ambiguous loaded function` | More than one active registry entry for the canonical guest address. |

For a missing host symbol, search declaration, implementation and build wiring:

```sh
rg -n 'recomp_example' include runtime backends games tools
cmake --build build/newgame-us-debug --verbose
# Replace this archive with the library expected to supply the symbol:
nm -A --defined-only build/newgame-us-debug/librecomp_runtime.a | rg 'recomp_example'
```

If the declaration and implementation exist, verify the defining `.c` is compiled
and linked, and that a C++ implementation exports the required C linkage. A TOML
handler name does not create a C implementation. For a missing generated
`recomp_sN_ADDRESS`, inspect that build's registry in generated `functions.c` and
`generated.h`, selected functions, and `generation.log`; regenerate through CMake.

For a missing **guest** function, take the reported target and the caller's guest
PC/RA from GDB or the crash report. Inspect the matching metadata, for example:

```sh
.venv/bin/python tools/analyze.py address \
  --metadata build/duke-us-debug/generated/duke-us/symbols.json \
  --address 0x8004b450 --rom local/duke.us.z64
```

Use your port's paths and address. The inspector reports section ID/name, byte
offset, aliases, exact instruction ownership, unvisited ranges and nearby errors.
With `--rom`, it verifies the image, scans discovered J/JAL sites and disassembles
the requested window. Checked indirect targets are reported even without ROM
bytes. It does not recover dynamic callers or prove which section is active.

For a compressed/paged port, export the prepared image first:

```sh
.venv/bin/python tools/analyze.py export-rom --game newgame-us \
  --metadata build/newgame-us-debug/generated/newgame-us/symbols.json \
  --output build/newgame-us-debug/analysis-rom.bin
.venv/bin/python tools/analyze.py address \
  --metadata build/newgame-us-debug/generated/newgame-us/symbols.json \
  --rom build/newgame-us-debug/analysis-rom.bin --address 0x80001000
```

Replace that illustrative address with the actual compiled guest address. The
exporter uses the game's in-memory preparation hook where available and provides
a temporary directory for prepare hooks that emit files. It validates the image
against metadata and refuses to overwrite a different existing image. Coverage
beside `symbols.json` is loaded automatically. Use `--coverage` to select another
matching report. Keep the artifacts from one generation because equal ROM hashes
alone cannot establish equal profile or generator versions.

Now follow the evidence:

1. **Address unmapped:** check the DMA/decompressor, virtual address mapping and
   overlay relocation. For relocated code, convert the live address using the
   adapter's relocation records to the compiled analysis address first.
2. **Mapped but not an entry:** inspect the calling `jalr` and pointer producer.
   Decide whether this is a real callback, an internal label, a corrupted pointer
   or a bad return. Add a checked entry only after proving an actual function ABI.
3. **Entry exists:** search generated `functions.c` for it, check selection and the
   native handler, then inspect `rt->section_loaded[section_id]` at the failure.
   Confirm the loader activates it only after copying/relocating the correct code.
4. **Multiple active entries:** fix overlay ownership/activation and any canonical
   address mapping. `recomp_lookup` resolves canonical addresses first and rejects
   ambiguity; preserving that check exposes incorrect loading.
5. Regenerate and rerun the same trigger. Verify execution continues beyond the
   previous missing target. Returning silently from an unknown address hides it.

## 9. Capture and investigate a crash with GDB

Build Debug to track guest PCs at each translated instruction, including executed
delay slots. Release compiles these PC updates away, so its saved PC may only be
the initial thread entry. The failure's explicit address and host frames remain
useful in Release. A host instruction pointer such as `$pc` is an x86/host address;
`ctx->pc` is a guest MIPS address.

Reproduce with a bounded run, retaining logs and a separate crash directory:

```sh
mkdir -p local/diagnostics/newgame-us
./build/newgame-us-debug/bin/newgame-us --frames 300 \
  --crash-dir local/diagnostics/newgame-us \
  2>local/diagnostics/newgame-us/debug.log
```

`--frames` counts presentations in most apps; it is not a timeout or instruction
budget, so a guest hang may prevent the bound from being reached. Use a desktop
session for rendered tests. An SDL/X11/GLES initialization failure occurs before
game acceptance and does not establish a guest crash. Add `--trace-calls` for a
focused reproduction; `RECOMP_DEBUG_FULL=1` expands sampled diagnostics and can
produce substantial output. See [debugging options](debugging.md) for availability.

For a controlled failure routed through `recomp_fail`:

```sh
.venv/bin/python tools/analyze.py crash /path/to/crash-report.json
```

Omitting the path selects the latest report under `local/crashes/` or `build/`,
which could belong to another game. Pass custom-directory reports explicitly.
Keep the exact executable, generated sources, metadata, log, JSON and `.rdram.bin`
together before rebuilding. `inspect_crash.py` uses recorded module paths and
`addr2line`; moved/replaced binaries cannot reliably resolve the old stack.
Its legacy "last tracked call/FP location" label refers to the saved guest PC;
the tracking precision depends on the build. Debug reports include `recent_calls`
from shared dispatch; Release leaves that history empty.

For a live diagnosis:

```sh
gdb --args ./build/newgame-us-debug/bin/newgame-us --frames 300
```

```gdb
set pagination off
break recomp_fail
run
bt full
thread apply all bt
info args
```

At `recomp_fail`, inspect its `message` and `address` arguments. Use `up` or
`frame N` to select the generated caller/native hook that has `ctx` and `runtime`
or `rt` in scope, then:

```gdb
p/x ctx->pc
p/x ctx->gpr[31]
p/x ctx->gpr[29]
p/x ctx->gpr[4]@4
list
```

`gpr[31]` is guest RA, `gpr[29]` SP, and `gpr[4..7]` the first four o32 arguments.
For a normal JAL/JALR caller, RA often points eight bytes past the call because
of the delay slot. Saved-RA/shared epilogues and nonlocal returns need their actual
ABI, not a blanket `RA - 8` rule. Use the address inspector on both failing target
and call site. To stop on an ordinary generated entry, take the exact C name it
reports, for example `break recomp_s0_8004b450` for the Duke example. A native hook
uses its handler's C name instead. A breakpoint at guest address `*0x8004b450`
would address host memory and is not the way to break on translated code.

For SIGSEGV/SIGABRT outside controlled checks, GDB stops at the signal. Capture
`bt full`, `thread apply all bt`, registers and the first meaningful project frame.
Optional host cores can be enabled with `ulimit -c unlimited`; retrieve the core
according to the host's `kernel.core_pattern`/systemd configuration, then load it
with `gdb /path/to/exact/executable /path/to/core`. A sandbox that denies `ptrace`
cannot run live GDB: reproduce from a permitted desktop terminal. Crash-report
inspection itself does not require ptrace.

## 10. Find the cause of corrupted memory or a hang

Follow the bad value to its writer, rather than changing the final check:

1. Read the failure message and classify its address: guest pointer, instruction,
   physical byte, task/microcode address or host fault. Not every failure address
   is an instruction PC.
2. Select the responsible thread/frame. Inspect registers and the load/store or
   call that consumed the value. Check width, alignment and pointer provenance.
3. Compare the affected memory against BSS, heap, stack, thread objects, task
   output and framebuffer ranges. For direct KSEG0/KSEG1 aliases only, physical
   address is `guest & 0x1fffffff`; custom TLB/paged addresses need the adapter.
4. Watch the known RAM location during the next reproduction to find the writer.
   For an aligned word in direct RDRAM, after selecting a frame with `Runtime *rt`:

   ```gdb
   set $guest_word = 0x803ff000
   set $physical = $guest_word & 0x1fffffff
   p/x rt->rdram_size
   watch -l *(uint32_t *)(rt->rdram + $physical)
   continue
   ```

   This is an illustrative address; use the corrupt location and check it is
   within RDRAM. Recreate watchpoints after relaunch because the host buffer can
   move. Guest RAM is word-swapped: byte address `p` is stored at `rdram[p ^ 3]`,
   a 16-bit access at `p ^ 2`, and an aligned 32-bit word at `p`. Arbitrary byte
   dumps are not big-endian ROM bytes. Do not use a direct-RAM watchpoint formula
   for custom virtual mappings.
5. Fix the lifetime, mapping, ABI or instruction semantics that produced the bad
   state. Rerun the original trigger and continue beyond it; check the evidence
   that would have detected the old failure.

A historical example from the former snapshot/worker backend is OOT's
`guest wrote an in-flight task output` at physical
`0x003ff003`. It fell within the synthetic IPL object at guest `0x803ff000`, which
overlapped memory reused for a framebuffer. The scheduler kept writing the
stopped thread's context into that buffer. OoT now enters through
`recomp_run_ipl`, which keeps boot registers on the host until the first
libultra thread starts. See [OoT startup](../games/oot-us-v12/main.c).

For a hang, interrupt GDB with Ctrl-C and inspect **all** threads. If a guest is
spinning, inspect its PC/RA and the condition it awaits. If guest threads are
blocked on queues, trace the expected sender, VI/timer deadline, SI/PI completion
or SP/DP event through `runtime/`. Check whether backend work finished and whether
the owner published its event. `recomp_scheduler_run`'s resume budget is not an
instruction limit: code without checkpoints/hooks may never yield. Avoid calling
scheduler/runtime functions from GDB merely to inspect them; they can mutate state
or deadlock. Read structures and existing snapshots/logs instead.

For suspected host memory errors, a separate sanitizer build can help. Apply
compile **and** link sanitizer flags consistently to the app and implicated shared
libraries; instrumenting only a generated file misses runtime/backend writes.
Keep that evidence separate from normal-build timing and behavior.

## 11. Validate the port and record its boundary

First get startup and rendered gameplay working; then broaden regression coverage.
Use separate Debug and Release build directories:

```sh
cmake -S . -B build/newgame-us-release -G Ninja \
  -DRECOMP_GAME=newgame-us -DCMAKE_BUILD_TYPE=Release
cmake --build build/newgame-us-release -j 4
./build/newgame-us-release/bin/newgame-us --frames 600
```

Check progressively: boot/BSS and original thread creation; first task and menu;
interactive gameplay; graphics correctness, audio, input and saves; scene/level
transitions and overlay reloads; repeated launches and longer play. Run the same
failure trigger in Debug and Release after a fix. A muted run can isolate playback
issues but cannot validate audio. A successful build, report, headless startup or
nonzero frame counter alone does not prove rendered gameplay or a complete port.

For a new SDK binding, compare the shared handler with the original routine on
the same inputs. Check the guest-visible results relevant to the operation,
including queue contents and wake order, DMA byte ranges, or save contents
after reopening. Replay the original trigger. If another title uses the changed
handler, replay that title's affected path as well. In the handoff, identify the ROM and sections
audited, the reachable public and internal calls migrated, and any remaining
dormant or unproven candidates. State whether the evidence covers direct
calls, checked indirect transfers or an observed execution path.

Run the focused checks for changes to discovery, emission or runtime behavior.
Run `tools/format.sh`, regenerate the browsable projects with
`python3 tools/msvc_solution.py`, and check the final diff:

```sh
git diff --check
```

Update the game's README and `docs/status.md` with what actually ran, remaining
unsupported functions/tasks, unresolved transfers and progression gaps. For a
partial handoff, add `games/newgame-us/RESUME.md` with ROM identity, commands,
artifact paths, last validated milestone, exact next blocker and reproduction.
Keep a short evidence trail for each crash fix: trigger → report/PC → mapping →
root cause → change → rerun beyond the previous failure.
