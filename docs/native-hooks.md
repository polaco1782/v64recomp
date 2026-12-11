# Shared native OS and library hooks

## Native replacements

The shared symbol database covers public `os*` calls, private `__os*`
helpers and common library routines. The generator resolves each ROM copy
in its own mapped section. The selected binding applies to both direct calls
and dispatch through a guest function pointer. [Symbol database](../tools/symbols.json) · [Resolver](../tools/native_hooks.py) · [Translator](../tools/translate.py)

| Catalog record | What the generator or analysis tool does with it |
| --- | --- |
| `sdk_signatures` and library `callers` / `callees` | Identify candidates and expected references for investigation. |
| `native_signatures` | Find the instruction prefix in a prepared ROM region, verify the full body SHA-256 and apply the record's placement and callee checks before binding its handler. |
| `entry_signatures` | Verify a callable ROM entry and let ordinary discovery translate its instructions. A native caller can invoke this original helper through a checked callback. |
| `inline_load_signatures` and `constant_word_accesses` | Keep the containing function translated. Check its full body and the exact instructions before routing a word load to a handler or applying a specified read value or discarded write at a verified address. |

The catalog covers standard OS services for threads, queues, events, clocks,
timers, VI/PI/AI, framebuffer queries, controller input/channel selection,
EEPROM, Controller Pak storage, Rumble Pak detection and motor control, RSP tasks, cache operations and
address translation. It also contains `memcpy`, `memset`, `bcopy`, `bzero`,
`bcmp`, `strlen` and `strchr`. Verified compiler/link variants share the same
native service; adding a variant does not require a game-specific binding.
The older emulator's `sym.c` helped identify candidates; its patch code is not
used. Neither that source tree nor a matching ELF/map is a build dependency.
Recognition is deliberately specific to known compiler/SDK bodies. A changed
instruction or delay slot prevents automatic replacement.

In the original 1080° and Nightmare Creatures ROMs, the RMON single-step
routine branches into the wait loop inside `__rmonIdleRCP`. The catalog
routes the 20-byte step routine and both idle entries to `recomp_os_skip`.
The idle routine's `alternate_entry` binds the loop at offset `0x24` after
verifying the full 68-byte routine.
The checked RMON worker entries in both games return immediately. Their
command dispatcher, breakpoint helpers and SP word wrappers also use
`recomp_os_skip`. Nightmare Creatures' RAMROM worker returns before it
registers the legacy transport queues.

When adding a game, trace an uncovered SDK call from its game caller through
the private helpers it reaches. Check the argument and return registers,
stack arguments, linked globals, device accesses and completion path against
that ROM. Reuse the existing shared handler when the variant has the same
behavior. If the ABI or observable behavior differs, implement the variant
in `runtime/os/` and register its verified body. An internal helper called
directly by game code needs its own checked entry. A helper reached only
inside a replaced body needs separate treatment when that body delegates to it.
The resolver rechecks dependent callers until every required callee still
matches. [SDK gap analysis](#identifying-rom-routines-and-reviewing-handler-gaps)

Use `recomp_os_skip` for a verified no-op such as coherent cache maintenance
or disabled RDB transport. Preserve the linked SDK's return convention with
`skip_return` when a caller consumes the result. Blocking, guest writes,
device commands and completion messages belong to the shared service.
[Debugger return conventions](os-emulation.md#preserving-scheduling-and-completion-behavior)

Game-profile `hooks` take precedence at their explicit address. Ordinary
libultra and hardware behavior belongs in the shared runtime. GoldenEye has
a scoped `osRecvMesg` override for its extra scheduler wake. Its separate
inflater hook verifies a relocated game section. [Retail audit and GoldenEye exception](os-emulation.md#coverage-of-the-retail-roms)

Shadow Man and Turok 2/3 execute the inline TLB invalidation loop in their
SN64 boot code. The checked boot mapper and its later SDK counterpart use
the same CP0 registers and indexed TLB writes as the translated instructions.

The catalog's `entry_signatures` keep callable ROM routines such as
`vm_unmap_range` in the function registry when the CPU can translate them.
Each signature verifies the complete body before discovery follows its
instructions. The native `__osSetTimerIntr` binding checks the complete
SDK bodies at its JAL targets. This distinguishes
the executable mapping from copies whose encoded calls resolve elsewhere.
Inline loops are discovered as part of the calling function.

When other functions share an SDK routine's complete body, the catalog can
require `rom_locations` as well as the fingerprint. Each location records the
pinned cartridge SHA-1, discovery section and entry address. The four retail
`osSyncPrintf` bindings use these checks because the same argument-spilling
stubs also appear at unrelated entries.

Translated word loads from AI_LEN and SP_STATUS read the same audio DMA length
and task status as the corresponding libultra calls. Writes to SP_STATUS apply
the task service's status commands. Cartridge transfers complete synchronously,
so PI_STATUS reads return idle and reset or interrupt-clear writes complete
immediately. These register accesses use the shared CPU memory path in both
direct-mapped segments. Direct cartridge reads, including Conker's polled reads
and integrity check, use the attached ROM.

For game-specific operations, a `[[word_load_hooks]]` group can still bind a
checked instruction to an adapter. It verifies the containing function's size
and SHA-256, the instruction and its registers. For `lw`, declare `handler`
to receive the effective address. For `sw`, declare `store_handler` to receive
the effective address and the low 32 bits of the source register. A group
containing only stores needs only `store_handler`.
Branch-likely delay slots run only on the taken path. Bad Apple's
pinned movie sequences use adapters to submit PCM and RDP work.

A `[[local_word_branches]]` group adds a conditional dispatch after an
original `lw`. Supply the owner's `section`, `vram`, `size` and `sha256`.
Each entry in `sites` specifies the load's `pc`, `expected_word` and
destination `register`, the 32-bit `value` to match, and a forward `target`
in the same function. The original instruction executes once. A match jumps
to the target and other values continue along the original path. The generator
checks both instruction boundaries and rejects delay slots or a replaced
load. Quake uses this to dispatch a work-ready message through its existing
scheduler. [Quake US profile](../games/quake-us/profile.toml)

A `[[after_call_hooks]]` group uses the same owner fields and names a
`handler`. Each site gives the `pc`, `expected_word` and `target` of an
original direct `jal`. Its delay slot and callee run normally. On return,
the handler receives `Runtime *` and `const MipsContext *` so it can inspect
the result. Quake uses this at the two calls that enqueue graphics work.

The catalog uses `constant_word_accesses` for the two absent-drive registers
read by `__osLeoInterrupt`. Each checked load validates the effective address
and supplies the same word as a raw PI read. A store marked `discard` checks
the address and ignores the value written to the unpopulated buffer manager.
The SDK's interrupt flow stays translated.

`__osLeoResume` delivers the linked PI event through the native scheduler. It
appends the message when the queue has space and makes one waiter runnable for
the next dispatch. The signature verifies both original thread-list helpers,
including Ocarina of Time's calls into its boot section.

The four checked `__osLeoAbnormalResume` variants read the disk handle's
control shadow, notify the PI queue if it has space, and restore bits
`0x00100401` in the guest interrupt mask. A waiting thread becomes runnable
after the message arrives and can run at the next dispatch. The
`jal_body` signature checks the complete notification callee and identifies
the linked event slot or table inside it.

Controller Pak bank selection uses two verified SDK interfaces. Older callers
supply a PFS handle with the desired bank at offset `0x65`. Newer callers pass
the bank in `a1`, and the SDK updates that byte after a successful write.
A bank-selection binding requires a verified `__osContRamWrite` target at its
linked call. A game override of that writer takes precedence. The Pak byte sum
and ID checksum operate on guest memory, including the SDK's halfword writes
to both ID checksum outputs. The SDK address and data CRC routines use the same
Joybus polynomials as the native Pak service. The SDK address argument is a
block number, and the data CRC covers exactly 32 bytes.

The checked `__osCheckId` variants select bank zero, read ID block one, and
compare all 32 bytes with the ID cached in the guest filesystem handle. They
retry a read once on `PFS_ERR_NEW_PACK` and return that error on a mismatch.
Their `jal_callees` entry pins the symbol and handler for the one-argument
`__osPfsSelectBank`. Other SDKs pass the bank as a second argument.

The SI and PI access routines use their SDK queues in guest memory. Creation
seeds a one-message queue. Acquire blocks until it receives the token, and
release sends it back without blocking. The compiler variants use different
stack slots for the received message. A separate initializer uses the linked
flag, queue and message buffer from its own body. `callee_function` selects
its zero-based index in `jal_callees` so the generated acquire wrapper can
call it on first use. A wrapper with multiple dependencies can use
`callee_functions` to pass several checked targets in order. When a callback
needs the original guest return address, `callee_return` selects its index in
that same JAL list. The wrapper passes the return address before the callback
arguments. For translated packet helpers, a `jal_callees` entry pins the
helper's full size and SHA-256. Adding its `symbol` also requires the matching
translated entry to pass its ROM location and jump checks.
Required callees match in the caller's section. For verified calls from
Ocarina of Time's later-loaded code into its boot services,
`allow_boot_callees` also accepts a target in a single, unambiguous boot
mapping. Game replacements take precedence.

Checked `osContSetCh` variants acquire the SDK's SI token, update both the
native poll count and the linked channel count, and write `0xfe` to the SDK's
last-command byte before releasing the token. Conker's PI access routines use
their own linked queue for the game's cartridge reads.

Raw PI DMA delivers one PI event after the transfer. Each checked
`osPiRawStartDma` reads the linked `osRomBase` that the IPL initializes.
DMA advances from the translated DRAM start in physical memory and shares
SRAM storage with queued DMA. Extended DMA obtains the cartridge base from
the PI handle and the length from the fifth o32 argument.
1080° and Nightmare Creatures update the SDK's current handle pointer for the
selected domain. Ocarina of Time and Perfect Dark update the cached timing
fields when the handle type changes. Their `osInitialize` calls the checked
`__createSpeedParam` during cartridge boot. It sets both handle types to 7,
copies the IPL cartridge timings into the first handle and writes the four
reset timing bytes into the second. The catalog's `jal_offsets` selects the
calls to this helper and the RDB mapper inside the full initializer
fingerprint. Both callees must match. Initialization runs the PI timing
helper and skips the RDB mapper.
[IPL2 cartridge timing setup](https://github.com/decompals/N64-IPL/blob/master/src/pifrom.s)

The checked cartridge and drive ROM initializers set up the linked PI handle
and insert it into the SDK list once. Cartridge timings come from the ROM
header. The drive ROM handle uses the SDK's fixed timings even when no drive
is attached. Older cartridge initializers leave the handle's speed field
intact. The checked raw word-read variants use `osRomBase` and read the
attached cartridge through the native PI service.

For a native routine that needs a linked
guest global, `address_offsets` identifies the LUI and the signed displacement
from the load, store or ADDIU within its fingerprinted body. The pairs supply
the linked globals in handler argument order. The generated binding reads any
relocated operands from the loaded code, including 1080°'s bootup USO.
The raw extended PI word routines take the handle, device offset and word or
output pointer in `a0..a2`. They share SRAM with PI DMA and complete without
posting a PI event. Reads also support the attached cartridge ROM. The native
platform has no 64DD attached, so writes to its windows have no device effect
and reads repeat the low 16 address bits. Other device protocols require a
device-specific implementation. The absent-device read value follows the
undriven bus after address selection. [PI bus reference](https://github.com/ares-emulator/ares/blob/master/ares/n64/pi/bus.hpp)

The checked `osPiReadIo`, `osPiWriteIo` and `osEPiWriteIo` wrappers hold the
SDK PI access token through the native word transfer, then return the
transfer's result. Their signatures check all three linked calls. Read and
write wrappers can have identical instructions once the JAL targets are masked.
`osEPiLinkHandle` inserts a handle at the front of the guest list with
interrupts masked.

In 1080°, Nightmare Creatures and Ocarina of Time, `osLeoDiskInit` initializes the 64DD disk
handle in guest RAM, including the domain timing bytes and the cleared
transfer record. It links the handle into the PI table under the SDK interrupt
mask and returns its guest address. The native PI service reads the device
handle directly and has no separate timing-register writes.
GoldenEye's earlier `osLeoDiskInit` preserves the byte at handle offset 9
and the word at offset 16. Its first 52 bytes initialize the handle before
the stack frame is allocated.

The signatures preserve the SDK variant's
handle selection or timing cache. Nightmare Creatures' absolute jumps must
also reach the recorded offsets inside the matched body.

The checked plain PI word routines in 1080° and Nightmare Creatures use the
linked `osRomBase` and take the device offset and data or output pointer in
`a0..a1`. Donald Duck and Rayman 2 skip the development-board GIO interrupt
request and return zero. The wrapper fingerprint also checks the linked PI
access and release routines.

The checked `__osViInit` routines initialize two 48-byte guest contexts, set the
retrace counts and latch black output through the linked `__osViSwapContext`.
Their bindings supply the linked TV selector and each mode address. In 1080°
the loader relocates those operands when it places the boot module. Newer SDKs use
a KSEG0 framebuffer at startup. Older versions leave it at zero and set
`osViClock` according to the TV standard. GoldenEye uses its linked NTSC flag
to select between two modes. Conker uses the three-way IPL TV type selection.
Super Mario 64 saves the IPL TV type and selects NTSC for type 1 and MPAL
for every other value.

Each checked `osCreateViManager` runs its linked `__osViInit` once before the
first retrace. The binding verifies the initializer and its context swap in the
calling section. The native `osCreateScheduler` calls the same manager, so
either entry point can create the guest contexts. GoldenEye's `osViRepeatLine`
sets or clears bit 6 of the pending context under the SDK interrupt mask.
At retrace, a set bit selects the framebuffer base and a zero vertical scale.
Ocarina of Time and Majora's Mask use `osViExtendVStart` to set the signed
scanline adjustment that their linked VI context swap applies at retrace.
1080° binds both scale setters against the relocated boot module. Conker
binds its VI feature setter against the
interrupt helpers in the boot section.

The checked `__osViSwapContext` bindings require all three address translation
calls to resolve to `osVirtualToPhysical`. At a swap the native VI service
selects the mode's current field, applies scaling, black, repeat-line and fade,
and publishes the scanout settings. It also rotates the guest pointers and
copies the full 48-byte context. Some variants read an additional linked
vertical-start adjustment. On the first explicit swap, an empty guest mode
inherits the settings already supplied to the native manager. Subsequent VI
setters update the pending guest context. Enabling the dither filter clears
the antialias mode bits. Disabling it clears the filter bit and restores the
mode's antialias bits. While VI output is black, the
renderer can leave a placeholder framebuffer unresolved. Interlaced retraces
advance the scanout field. The checked `osViGetCurrentLine` in 1080° scales
elapsed guest ticks within the native field period to the active mode's
half-line range. A read can observe a field rollover between scheduler polls.
`osViGetCurrentField` samples the low bit of the same value. The 1080° wait
at `0x800de668` polls until half-line 480. [SDK function reference](https://ultra64.ca/files/documentation/online-manuals/man/n64man/os/osViGetCurrentLine.html)

The checked `osAfterPreNMI` wrappers pass zero to `__osSpSetPc`. Both the
wrapper and its JAL destination must match their full ROM fingerprints in the
same section. The native service checks for SP completion and returns −1 while
SP is running. The next compiled RSP bootstrap starts at offset zero.
The checked SDK interrupt-mask routines use the same mechanism to locate
`__OSGlobalIntMask` and filter the CPU and RCP masks.

The checked `osDpSetNextBuffer` bodies translate the command pointer in
`a0` and use the low word of the aligned 64-bit byte count in `a3`.
The shared renderer reads consecutive physical RDRAM from the aligned DPC
start to the aligned end. A full sync posts a DP event after writeback.
The ordered `jal_callees` in each submission signature require checked
bodies for the busy query and both address translations in the same mapped
section. This excludes identical Turok ROM bytes mapped at a guest address
where the JAL instructions reach different targets.
`__osDpDeviceBusy` tests command-fetch DMA (mask `0x100`), and
`__osSpDeviceBusy` tests SP DMA and I/O (mask `0x1c`). Native transfers
finish fetching before the CPU can poll, so both return zero even when a
draw or its completion event is still pending.

Unrecognized routines follow ordinary discovery and run as translated code
when their instructions and device accesses are supported.
Native EEPROM probes, status queries and eight-byte transfers use the SI access,
DMA and receive functions linked by each SDK. The packet builders use the guest
PIF buffer recovered from the matching body. The shared Joybus device reports
capacity and busy state, reads eight-byte blocks and persists writes.
The native bulk routines call the checked single-block function until they cover
the byte count or encounter an error. SDK revisions that wait between blocks
use their linked timer, message queue and message. Older revisions calculate
the interval from the guest `osClockRate` on each successful transfer.

A profile can disable automatic native recognition for comparison against
original guest code.

```toml
[native_hooks]
enabled = false
```

With recognition disabled, explicit profile hooks still apply. A full game
boot may depend on shared services. A bounded comparison can exercise the
individual ROM routine with its required guest state and device services.

Discovery retains existing function names and adds the recognized symbol as an
alias when needed. Complete CPU inventories are checked against the original
ROM, then known library spans are classified as native services in the effective
inventory. This does not require changes to each game's stored code inventory.

The shared OS handlers are grouped by service in [runtime/os](../runtime/os).
Their declarations are grouped the same way in [recomp_os.h](../include/recomp_os.h).
The [memory and string handlers](../runtime/os/memory.c) use guest addresses and the
word-swapped RDRAM layout, preserve each verified routine's return behavior,
and support unaligned bytes, zero-length operations and overlapping `bcopy`.
Aligned blocks use host memory operations. Custom pagers keep separate reads
and writes so faults or evictions cannot invalidate a saved host pointer.

Generated fixed-address calls and explicitly listed indirect targets call verified
native handlers directly when the guest address has a unique registry entry.
They retain loaded-section checks and the optional `prepare_call` callback,
without searching the address registry. Return-address updates, delay slots and
call-site tracking keep their existing behavior. Dynamic indirect calls and
addresses shared by multiple sections still use `recomp_lookup`.


Controller transfers can opt into a completion delay through
`RecompIOConfig.si_transfer_ticks`. Nightmare Creatures uses this to prevent its
continuous high-priority input thread from starving ordinary game logic; zero
allows completion at the next SI register access or scheduler poll. Both reads and queries snapshot
input when started and publish results and the SI event after the configured
counter deadline.

`osContReset` is a synchronous native service. It waits for any pending read or
query to finish without consuming that transfer's SI event, then fills the
configured channels' `OSContStatus` records from current controller and Pak
state. A disconnected channel receives the no-response error and retains its
other fields, matching the SDK decoder. Reset consumes its own completion
notifications internally, so it leaves no additional SI message for the caller.
Hexen US's complete `0x80058050..0x80058148` body is recognized by the catalog.

The native `__osSiDeviceBusy` and `__osSiRawStartDma` handlers use the same
SI registers as translated CPU loads and stores. The DMA call returns −1
when the bus is busy. On an idle bus it translates the guest buffer address,
stages it in SI_DRAM_ADDR, and starts a PIF read for direction zero or a write
for a nonzero direction. SI transfers the 64-byte packet and releases the bus at completion,
including when its interrupt is masked or waiting for delivery. The checked
EEPROM and voice routines call their linked DMA entry. The EEPROM block
signatures check every linked call, including repeated status polls and DMA
completions. SDK variants with an absolute
jump inside the function also check that it lands at the expected offset
before discovery registers an entry at that location.

CPU word accesses also reach the 64-byte PIF RAM. The first end-of-boot command
clears its control byte. Formatting a Joybus packet selects the channel offsets
used by subsequent DMA reads for controller input, Controller Pak and EEPROM.
A CPU word read can inspect the response without repeating a device command.
[PIF firmware model](https://github.com/GenericHeroGuy/pif-sm5-rom/blob/main/cmodel.c) ·
[SI register implementation in ares](https://github.com/ares-emulator/ares/blob/master/ares/n64/si/io.cpp).

Run the ROM-free regression check:

```sh
cmake -S . -B build/host -DRECOMP_GAME=none
cmake --build build/host --target recomp_check_si
build/host/bin/recomp_check_si
```

Optional arguments are paths to isolated EEPROM and Controller Pak images;
the test writes a block in each file.

## Original-preserving function wrappers

For optional game adapters that must retain translated code, declare a top-level
`function_wrappers` array in the game's complete `profile.toml`:

```toml
function_wrappers = [
  {section = ".game", vram = 0x80001000, size = 0x40, sha256 = "FULL_BODY_SHA256", handler = "game_input_hook"},
]
```

The section, entry, size and full body fingerprint must match discovered code.
A wrapper cannot overlap a native replacement or an unsupported boundary.
The generator retains the original `recomp_s...` body and emits a separate thunk
for both direct calls and registry dispatch. The handler has signature
`void handler(Runtime *, MipsContext *, RecompFunction original)`. Call the supplied
`original` pointer to execute the body without re-entering the same wrapper;
looking up its guest entry again would invoke the wrapper recursively. Calls made
by the original body still follow normal dispatch and wrapper rules.

Wrapped functions retain `ready` coverage; `coverage.json` lists wrappers separately.
This is distinct from replacing an entire function. See GoldenEye's `input.c`
for a scoped adapter.

`include/mouse_input.h` provides a game-independent motion buffer. Host input
submissions accumulate deltas while replacing held movement state. One selected
guest update consumes the deltas; later updates retain held movement only.
Inactive submissions and explicit clearing flush both. Host access occurs while
guest execution is parked; this is not a concurrent producer/consumer queue.
`recomp_renderer_mouse_mode` opts into the SDL mouse/keyboard mapping and capture
policy; each game supplies its own verified gameplay gate and angle adapter.

## Importing and organizing SDK symbols

The identification signatures come from
[n64sym](https://github.com/shygoo/n64sym), pinned to commit
`ccf4600f3389f1a84bde23339225cf372fdf7712`. The database stores the source URL,
commit and SHA-256, as well as each signature's source ID. Its MIT license is
preserved in [licenses/n64sym.txt](../licenses/n64sym.txt).

The importer validates and merges records, deduplicates variants, sorts symbols
and variants, and rebuilds the forward/reverse library reference indexes. It
preserves native handlers, complete SHA-256 fingerprints and original ROM notes.
Writes are atomic and repeated imports leave identical output untouched.

```sh
# Download the pinned signatures and license, then merge them into the database.
.venv/bin/python tools/merge_symbol_database.py --download

# Or import an already downloaded copy, checked against the pinned source hash.
.venv/bin/python tools/merge_symbol_database.py --n64sym /path/to/signatures.json

# Reorganize after editing native signatures; no network access is needed.
.venv/bin/python tools/merge_symbol_database.py

# Validate the database's canonical organization without writing files.
.venv/bin/python tools/merge_symbol_database.py --check
```

Updating upstream requires both `--revision FULL_COMMIT` and `--sha256 HASH`.
The default never follows a moving branch. A changed upstream license also
requires its verified `--license-sha256`. The one-time `--native-catalog PATH`
option migrates the former TOML catalog, including its preceding ROM comments.

`sdk_signatures` store the body size, prefix/body CRC32 and named relocation
references (`hi16`, `lo16`, `targ26`). These are identification evidence, **not
native replacement authorization**; the importer never creates handlers or
SHA-256 fingerprints from CRCs. Imported names are not automatically added to
ROM discovery or used to seed code. Native replacement still requires review
and an independently verified complete body.

`callers` and `callees` are unions of named `targ26` jump/call references across
SDK variants. They include tail jumps and unresolved library-local labels; an
entry with no signatures exists only as a reference target. These indexes do
not establish which variant a game uses or provide its game-specific callers.
Use `tools/analyze.py callbacks` against matching ROM metadata for that evidence.
Data/address references remain in each signature and do not become call edges.

## Identifying ROM routines and reviewing handler gaps

Run the SDK scanner against metadata from the build being investigated:

```sh
.venv/bin/python tools/analyze.py sdk-symbols --game hexen-us \
  --metadata build/hexen-us-debug/generated/hexen-us/symbols.json \
  --output build/hexen-us-debug/sdk-symbols
```

The output directory must be new. It contains `report.txt`, `report.json`, and a
section-qualified `symbols.map`. Reports include the analysis-image identity,
metadata/database/profile hashes, signature provenance, matching variants, body
hashes, callers, decoded SDK call targets, and native-handler coverage. Reports
remain private build data. The scanner never changes names, discovery roots,
profiles, native bindings, or generated sources. A missing handler is a review
item; ordinary recompiled library code may already work correctly.

`--game` prepares compressed/paged code through the registered game adapter and
verifies it against `symbols.json`. `--rom PATH` instead requires that exact
prepared image; it does not assume raw cartridge offsets are decoded offsets.
With `--rom` alone, a metadata native boundary has `binding_unknown` because its
game profile/custom handler selection is unavailable.

The default `--scope entries` examines discovered function entries. Use
`--scope sections` to also scan word-aligned positions throughout selected mapped
sections, including unvisited SDK helpers hidden behind replaced callers. Those
sections can contain data: `unowned` and `owned_interior` matches remain
candidates, not new function roots. Use `--section ID_OR_NAME` to select an
overlay. Equal addresses in multiple sections retain separate records and make
cross-section call targets ambiguous.

For the original Hexen failure, inspect the three relevant symbols explicitly:

```sh
.venv/bin/python tools/analyze.py sdk-symbols --game hexen-us \
  --metadata build/hexen-us-debug/generated/hexen-us/symbols.json \
  --scope sections --symbol osContReset --symbol __osSiRawStartDma \
  --symbol __osSiDeviceBusy --output build/hexen-us-debug/sdk-reset
```

SDK CRCs are computed after clearing only the operands listed by each variant's
relocations, as described by the pinned n64sym data. Both prefix and complete
body CRCs must match, and the entire body must fit inside its mapped section.
A changed non-relocated instruction or delay slot rejects the match. Confidence
labels describe evidence rather than numeric probabilities:

| Confidence | Evidence |
| --- | --- |
| `verified_native_sha256` | Matches an independently measured complete native signature. |
| `corroborated_crc_candidate` | Prefix/body CRCs match and at least one expected SDK target matches a uniquely identified target in the selected scan. |
| `crc_candidate` | Prefix/body CRCs match without that corroboration. |
| `ambiguous_crc` | Multiple SDK names match the same address in one section; all candidates are retained. |

The symbol map excludes ambiguous names and retains confidence labels. It is a
diagnostic map, not an input to translation. `--symbol NAME` is repeatable and
limits matching; limiting symbols can remove corroborating target evidence.

| Native status | Meaning |
| --- | --- |
| `native_replacement` | Supplied metadata selects a native boundary and its current profile/database handler has a source definition. |
| `variant_unbound` | A registered handler has a source definition, but this address has no selected matching native replacement. Review the variant or disabled-hook policy. |
| `no_registered_handler` | The database has no registered native handler for this symbol. |
| `handler_definition_missing` | A registered/selected handler lacks a definition in shared runtime or the selected game sources. |
| `binding_unknown` | Metadata records a native boundary, but `--rom` supplies no game profile to establish its handler. |

Definition checks are source-level evidence, not proof of successful linking.
`--missing-only` hides selected native replacements in the text report; JSON and
the map retain the complete result. A handler registered under another symbol
can still supply equivalent behavior, so inspect the implementation before
adding a duplicate handler.

Caller evidence distinguishes owned direct instructions and checked indirect
targets from SDK-inferred references in matched bodies. Calls inside replaced
native bodies describe the original ROM, not the native execution path. The
bounded hardware scan recognizes adjacent constant-address memory accesses and
reports the instruction and address; absence of that evidence does not prove
that a function avoids hardware. Review the actual caller boundary before
deciding whether a low-level helper needs its own handler.
