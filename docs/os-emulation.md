# OS emulation and native calls

N64 games include statically linked **libultra** routines for threads, message
queues, timers and hardware access. Compiling their MIPS instructions for the
host preserves instruction semantics; their expected environment still needs
an implementation. Linux does not supply N64 exception handlers, CPU control
registers, interrupt sources, memory-mapped devices or RSP/RDP processors.
The shared runtime implements the OS and device behavior that the translated
game uses, including blocking, completion messages and guest-visible state.

This is **high-level emulation** at verified OS/library boundaries. A recognized
guest function is bound to a native C handler such as `recomp_os_recv_mesg`.
The handler receives `Runtime *` and `MipsContext *`, reads arguments from the
guest registers and stack, accesses guest RAM through checked helpers, and
writes results back using the MIPS calling convention. Guest addresses and
libultra structures remain meaningful to the original game code.

## What runs natively

The exact replacements depend on the selected ROM and profile. The shared
services cover these groups:

| Service | Example replaced calls | Native behavior |
| --- | --- | --- |
| OS initialization and addressing | `osInitialize`, `osGetMemSize`, `osVirtualToPhysical` | Initialize supported OS state, expose configured guest RAM and resolve guest addresses through native mappings. |
| Threads, queues and events | `osCreateThread`, `osStartThread`, `osSetThreadPri`, `osSendMesg`, `osRecvMesg`, `osSetEventMesg` | Manage guest thread state, priorities, message rings, blocking and wakeups. |
| Clocks, timers and interrupts | `osGetCount`, `osGetTime`, `osSetTimer`, `__osDisableInt`, `__osRestoreInt` | Maintain N64 counter ticks, timer deadlines, event delivery and interrupt-critical sections. |
| Cartridge transfers | `osPiStartDma`, `osEPiStartDma`, `osPiRawReadIo` | Copy verified ROM data into guest RAM, service supported cartridge/save accesses and deliver completion messages. |
| Video | `osCreateViManager`, `osViSetMode`, `osViSwapBuffer` | Maintain VI configuration, framebuffer swaps and retrace events used by the game and native renderer. |
| RSP tasks and audio output | `osSpTaskLoad`, `osSpTaskStartGo`, `osAiSetFrequency`, `osAiSetNextBuffer`, `osAiGetLength` | Validate task descriptors, dispatch graphics/audio work, model the AI DMA FIFO and publish supported completion events. |
| Controllers and saves | `osContStartReadData`, `osContGetReadData`, `osPfsInitPak`, `osPfsIsPlug`, `__osContRamRead`, `__osContRamWrite`, `osEepromRead`, `osEepromWrite`, `osEepromLongRead`, `osEepromLongWrite` | Expose native input through guest controller structures and SI events; persist configured EEPROM and Controller Pak devices. SRAM uses the cartridge-transfer service. |
| Cache maintenance | `osWritebackDCache`, `osInvalDCache`, `osInvalICache` | Use `recomp_os_skip` because the CPU and backends share coherent memory. |
| Common memory/string routines | `memcpy`, `memset`, `bcopy`, `bzero`, `bcmp`, `strlen`, `strchr` | Operate on guest addresses while preserving byte order, return values and each routine's overlap behavior. |

The checked `osCreateScheduler` in Nightmare Creatures initializes the SDK
queues, registers retrace and task events, and starts the original scheduler
worker through the game's thread-start hook. The scheduler's client-list calls
in Nightmare Creatures and Duke Nukem 64 preserve the SDK interrupt-mask calls.

Direct CPU reads through the cartridge aliases at `0x90000000` and
`0xb0000000` read big-endian bytes from the attached ROM image. The shared
memory path checks the entire read against the image size. These reads need
no PI register state. With an external ROM, the backing bytes come from the
verified file. Embedded builds use the packaged image, which can omit CPU code.

The native PI, SI and AI calls translate the initial CPU buffer address once.
The transfer then advances through physical RDRAM, even if the next CPU
virtual page has different backing. AI retains that physical address while a
buffer waits in its FIFO. The SP task loader likewise retains both the guest
descriptor for game-specific recognition and a descriptor with physical
pointers for the compiled RSP program. A later TLB change cannot redirect
these transfers.

The checked `__osProbeTLB` returns the physical address of a valid page in
the current address space. Global mappings match every ASID. A miss or an
invalid half returns `-1`. `osVirtualToPhysical` also handles direct aliases
and can resolve addresses through a port's pager. The standard `osMapTLB`
takes an ASID or `-1` for a global mapping. The SN64 version in Shadow Man,
Turok 2 and Turok 3 takes the EntryLo global, valid and dirty bits instead.
CPU stores check the dirty bit. DMA translates its starting address and then
uses the physical bus.
Conker and Perfect Dark share a range invalidator that visits slots from the
high index down through the low index and preserves the active EntryHi.
The SDK invalidation loop that starts at index 30 preserves slot 31 for RDB.
[Nintendo R4300 definitions](https://ultra64.ca/files/documentation/online-manuals/man-v5-2/allman52/header/R4300.htm)

Conker and GoldenEye run their original instructions to reserve two wired
TLB slots and clear the Context page-table base. Translated word transfers
also support EntryHi, including ASID changes. On a GoldenEye page refill the
runtime records the faulting virtual page in Context and EntryHi and selects
an unwired slot. Replacement advances once per native refill.
[VR4300 Wired register](https://n64dev.org/p/U10504EJ7V0UMJ1.pdf#page=150)
[VR4300 Context register](https://n64dev.org/p/U10504EJ7V0UMJ1.pdf#page=163)

Resident Evil 2 and The World Is Not Enough run the same translated cache
allocation loop. Each iteration resolves one 16-byte RAM line, including
the iteration in which the loop exits. The original instructions compute
the address returned in `v0`. The coherent RAM backend needs no cache fill.
[VR4300 cache operations, pp. 404–405](https://n64dev.org/p/U10504EJ7V0UMJ1.pdf#page=404)

The SDK development-port mapper `osMapTLBRdb` uses `recomp_os_skip`.
Guest TLB queries still read the mappings installed by the game.
`__osGetTLBHi` returns the selected slot's virtual tag and ASID, including the
SDK's `0x80000000` tag after invalidation. Its indexed read also makes that
ASID current, so subsequent probes and cached RAM accesses use it.

Ocarina of Time’s two checked regional 64DD manager entries return
`LEO_ERROR_DEVICE_COMMUNICATION_FAILURE` (`0x29`) when the drive probe finds
no device. When the linked `__leoActive` flag is clear, the checked
readiness, read/write, disk-ID, spindle, queue-clear and address-conversion
routines return `-1` before touching their output buffers or posting a command.
[64DD SDK error codes](https://ultra64.ca/files/documentation/online-manuals/man-v5-1/64ddman/dd10/10-02.htm)

The checked disk reset routines use the native scheduler to cancel queued
commands, post reset messages, and wait for reset-clear replies. The native disk
command dispatcher uses the SDK's queue lock and preserves its rejection and
completion messages. The ASIC reset uses the checked PI word-write service.
The checked interrupt registration stores the SDK's handler and stack in its
guest table under the native interrupt mask.

Ordinary game logic, including movement, physics, AI and command-list
construction, remains compiled from the ROM. GLES runs the recompiled graphics microcode.
Audio tasks run the recompiled synthesis microcode. AI forwards the resulting PCM to SDL. Game-specific adapters handle custom startup, paging,
graphics extensions and overlay relocation. Device and task coverage remains
specific to each port; see [game support](status.md).

The checked EEPROM variants in GoldenEye, Perfect Dark and Duke Nukem:
Zero Hour use the native SI transfer service. They retain their SDK packet
helpers and completion waits. GoldenEye and Duke Nukem 64 use native hooks
for the SDK’s SI access queue. Duke Nukem 64’s release waits for space when
the queue already holds a token. Zero Hour’s long writes also preserve the
SDK’s per-block timer delay.

The native PI manager initializes the SDK's single-token access queue when
its initialization flag is clear. Programmed I/O and managed DMA share this
queue. The manager dequeues a DMA request before waiting for the token. Once
the bus is available it copies the data, posts completion and returns the
token. A later high-priority request can move ahead of queued requests while
the manager retains the request it already accepted.

## FlashRAM saves

Majora's Mask runs its original save worker against shared libultra handlers
for identification, array reads, status, chip and sector erasure, write-buffer
DMA and page programming. The generator checks each SDK body and its linked
callees against the cartridge.

Array reads use the shared PI queue. Reads crossing a bank consume the
intermediate completions and leave the final message for the caller. A
zero-page read posts one completion without accessing the data buffer.

PI write DMA loads a 128-byte staging buffer. Programming clears bits in the
selected page. An erase restores a 16 KiB sector or the whole 128 KiB chip to
`0xff`. Each completed command updates the save image atomically. A failed
host write leaves the previous image intact and clears the operation's success
bit in the status register.

The device models an MX29L1100 with an 85 ms erase and a 3.5 ms page program
measured on the guest clock. Blocking SDK calls poll using guest timers and
message queues. The Through variants return after issuing the erase and
`osFlashCheckEraseEnd` reports whether it is still busy.
[Chip model and timing reference](https://github.com/ares-emulator/ares/blob/master/ares/n64/cartridge/flash.cpp)

## Controller Pak saves

`RecompIOConfig.pak_mask` selects ports with a 32 KiB Controller Pak;
`pak_paths[4]` supplies an optional raw `.mpk` image for each port. A null path
keeps that Pak in memory. A new disk image receives the standard ID copies,
inode tables and empty 16-note directory, with 123 free 256-byte pages. Existing
images must be exactly 32768 bytes. Writes use a temporary file, `fsync` and
rename; a failed write reports `PFS_ERR_CONTRFAIL` and keeps the previous
in-memory contents. EEPROM and Pak files must have separate paths.

`osPfsInitPak` initializes the guest's 0x68-byte `OSPfs` handle. Controller
initialization, queries and `osPfsIsPlug` report the configured accessories.
The verified `__osContRamRead`, `__osContRamWrite` and `__osPfsGetStatus`
boundaries access the device directly. Checked `osPfsFindFile` and inode
read/write variants use the shared service in Nightmare Creatures,
Carmageddon 64, Donald Duck, Quake II, Rayman 2, Resident Evil 2, Doom 64,
Duke Nukem 64, Quake 64, and Turok. These variants also bind `osPfsNumFiles`
where it is present in the checked SDK family.

Checked `__osBlockSum` variants select the requested bank and add the sums of
eight 32-byte blocks to the caller's 16-bit checksum. The native hook restores
bank zero after the reads, preserves a block read error if the reset also
fails, and leaves any successfully accumulated blocks in the output.

The inode helper verifies the primary checksum and repairs a stale copy when
the SDK's recovery rule permits it. A healthy read with matching copies leaves
the save file untouched. An inode write commits the primary and mirror together.
1080° Snowboarding and Conker also bind the unoptimized inode variant.
Checked `osPfsReadWriteFile` and `osPfsFileState` variants use the native inode
helper in Nightmare Creatures, Carmageddon 64, Donald Duck, Quake II, Rayman 2,
Resident Evil 2, Doom 64, Duke Nukem 64, Quake 64, Turok, Perfect Dark, and
The World Is Not Enough. The Perfect Dark and The World Is Not Enough variants
check accessory status again after a successful query or transfer. The earlier
unoptimized transfer reports an inconsistent filesystem when an empty note has
no valid starting page. `osPfsReadWriteFile` updates the note’s written flag
after all requested data blocks succeed. Nightmare Creatures, Carmageddon 64,
Donald Duck, Quake II, Rayman 2, and Resident Evil 2 also bind `osPfsFreeBlocks`.

Checked `osPfsAllocateFile` and `osPfsDeleteFile` variants edit the Controller
Pak image directly. Allocation uses the first available pages. The earlier SDK
clears them, and the later SDK preserves their contents. Deletion frees the page
chain and clears the note entry. Each operation commits the directory, both
inode copies, and any changed data pages in one save. Both operations are bound
in Nightmare Creatures, Carmageddon 64, Donald Duck, Quake II, Rayman 2,
Perfect Dark, The World Is Not Enough, Duke Nukem: Zero Hour, Doom 64,
Duke Nukem 64, Quake 64, and Turok. Resident Evil 2 binds allocation.
The unoptimized SDK variants also bind the page helpers. They clear each
completed allocation page, checksum pages during release, and preserve the
guest inode updates and output links.

Checked `osPfsChecker` variants rebuild the single-bank directory and both
inode copies in one save. Valid note chains keep their data and orphaned pages
return to the free list. The earlier SDK preserves names on invalidated notes,
and Perfect Dark's variant clears the entire entry. The checker sets the guest
`PFS_CORRUPTED` flag when it removes a note. The bindings cover 1080°
Snowboarding, Conker, Doom 64, Nightmare Creatures, Perfect Dark, Quake 64,
and Quake II. A changed Pak ID goes through the native recovery service before
the checker inspects the directory.

Checked `__osGetId`, `__osCheckPackId`, `__osRepairPackId`, and `osPfsRepairId`
variants use native ID recovery across 15 games. Recovery looks for valid
checksums in backup blocks 3, 4, and 6, in that order, and updates the other
copies in one save. If every copy is damaged, the SDK's rebuild path uses the
guest counter and the known single-bank layout to construct a new ID. It
updates the four copies and the bank probe marker together. The filesystem
handle receives the recovered ID, label, and layout.

Perfect Dark, The World Is Not Enough, and Duke Nukem: Zero Hour also bind
Pak ID checks, inode transfers, note lookup, and free-space queries. Perfect
Dark and The World Is Not Enough bind directory counts and retain the SDK's
accessory status checks. The later inode variants read the current image on
each call and check a backup against its own checksum when the primary fails.
The checked block, bank, and status calls use the native Pak service directly.
This includes the 1080° Snowboarding mount, the accessory bitmask queries in
GoldenEye and Nightmare Creatures, and the free-space queries in Doom 64,
Duke Nukem 64, Quake 64, and Turok. The accessory bitmask respects the
controller polling limit set by `osContSetCh`.

The [SDK file API](https://ultra64.ca/files/documentation/online-manuals/man-v5-2/allman52/n64man/os/osPfsReadWriteFile.htm)
uses 32-byte transfers within allocated notes. Only single-bank Controller
Paks are supported. Initialization can restore a valid backup ID after it
validates the directory and inode copies. An image with no valid ID or with
an inconsistent filesystem returns the corresponding error at mount.

Perfect Dark and The World Is Not Enough probe for a Transfer Pak through the
native accessory service. A probe returns `PFS_ERR_NOPACK` for an empty slot
or `PFS_ERR_DEVICE` for another accessory. Perfect Dark also uses native bank
selection and block transfers, including the SDK's retry when a Pak changes.
Accessing a Game Boy cartridge requires a Transfer Pak device backend.

Port 1 automatically uses a vibration-capable SDL gamepad when the accessory
slot is free. Press F1 to plug or unplug a Rumble Pak, including when playing
with the keyboard. Inserting it temporarily replaces a configured Controller
Pak. Unplugging it restores that Pak and its saves. A newly inserted or
replaced Rumble Pak requires a fresh `osMotorInit`. Both SDK calls and raw SI
motor writes print `rumble!` on start and the elapsed milliseconds on stop
or removal. Debug input replays keep live accessory changes disabled.

Majora's Mask's checked voice setup, gain, dictionary commands, word validation
and recognition results use native hooks. The block transfers and channel reset
use the native SI service, retaining the SDK's access queue, completion
messages, packet cache, CRC checks and retries. The voice probe returns the SDK
device-mismatch error for an ordinary controller and the no-controller error
for an empty port. Speech recognition requires a Voice Recognition Unit backend.
The checked early SDK routines in Shadow Man, Turok 2, and Turok 3 use their
linked per-channel readiness table and leave the motor handle's status zero.
[Nintendo Rumble Pak API](https://ultra64.ca/files/documentation/online-manuals/man/n64man/os/osMotorInit.html)

Duke Nukem 64, Nightmare Creatures, Quake 64 and Shadow Man configure a Pak on
controller port 1. Their Release applications save to
`local/saves/<game-id>.mpk`; `--save FILE` overrides that path. Their Debug
applications use `<ROM-path>.mpk`. Other games keep their existing save-device
configuration. Gameplay save/load acceptance remains to be tested.

## Preserving scheduling and completion behavior

Each guest thread has a stackful fiber, native C stack and `MipsContext`. The
scheduler resumes one fiber at a time on the main owner OS thread and
implements libultra priorities itself. Blocking operations suspend that fiber
with its translated C call stack intact. Generated checkpoints provide safe
preemption boundaries, and disabled guest interrupts suppress checkpoint
yields.

For example, `osRecvMesg(queue, &message, OS_MESG_BLOCK)` parks the caller when
the queue is empty. Another ready guest thread can run. A matching timer,
retrace, device completion or message send can wake the receiver; it resumes
its existing call stack when scheduled. Returning immediately from every OS
call would break this synchronization and change the game's behavior.

The checked `__osSetGlobalIntMask` and `__osResetGlobalIntMask` routines update
the SDK mask in guest RAM inside the native interrupt critical section. Clearing
bits preserves the CPU interrupt-enable bit and the RCP interrupt line, as the
linked SDK bodies do. `osSetIntMask` reads the same SDK mask when its caller
changes the active CPU and RCP masks.

The checked Status readers and writers use the active guest's CPU interrupt
mask and interrupt-enable bit. Status writes accept kernel execution with
CU1 enabled and the port's configured floating-point register layout.
Conker supplies its original boot Status before the SDK runs. The checked
FCR31 routines share the same control and exception handling as translated
floating-point instructions. [NEC VR4300 programmer's manual](https://hack64.net/docs/VR43XX.pdf#page=166)

The checked Count and Compare routines use the native clock. A match posts
`OS_EVENT_COUNTER` when guest interrupts and the counter interrupt mask
allow delivery. Writing Compare clears a pending match. `__osSetTimerIntr`
records Count in the linked SDK timer counter before arming Compare. The
Majora's Mask and The World Is Not Enough variants apply their SDK's
468-tick minimum to short delays. Native `osSetTimer` deadlines use the
monotonic clock independently of Count writes.
[Nintendo SDK event reference](https://ultra64.ca/files/documentation/online-manuals/functions_reference_manual_2.0i/os/osSetEventMesg.html)

The checked Cause read reports pending timer and software interrupts even
while the guest masks delivery. A Cause write replaces the two software
interrupt bits. The scheduler acknowledges each pending bit when it accepts
the corresponding `OS_EVENT_SW1` or `OS_EVENT_SW2` notification.
The cartridge startup has no pending Pre-NMI request.
[VR4300 Cause register](https://datasheets.chipdb.org/NEC/Vr-Series/Vr43xx/U10504EJ7V0UMJ1.pdf#page=171)

The owner executes compiled graphics and audio RSP programs against live RAM
while the guest is parked. A graphics task hands its RDP command buffer to the
GLES render thread before SP completion. The owner publishes framebuffer writes
before DP completion for a full sync. The checked `__osSpSetPc` override polls
SP completion and returns `-1` while a task is active. Once the SP halts, it
accepts the compiled bootstrap at IMEM offset zero, including while DP work is
pending. A different instruction offset raises a runtime error.

The task service retains the SP status bits across graphics, audio and JPEG
programs. The SDK task loader clears the yield, yielded and task-done signals
and enables break interrupts. Each compiled RSP program receives those bits
and publishes its final status when it halts. The shared `__osSpGetStatus`
and `__osSpSetStatus` overrides and direct SP_STATUS word accesses share this
state. Supported writes prepare or start a task, request a yield, halt the SP,
or apply the fault handler’s halt and signal commands. `osSpTaskYielded` reads the yielded
signal and updates the guest task flags only when the yield-request signal is
set. Ocarina of Time and Majora’s Mask read SP_STATUS directly in their fault
displays.

The checked `__osSpRawStartDma` transfers between the retained SP banks and
physical RDRAM on the owner thread. It translates the initial CPU address once
and uses the SP's eight-byte alignment and bank wrapping. It returns `-1` when
the interface is busy. Ports that use this call retain DMEM and IMEM after
compiled tasks. Nightmare Creatures also exposes raw SP word reads and writes
to both banks, the control registers and the PC. A raw IMEM upload preserves
its bytes for readback. Execution requires compiled instructions.
[SGI RSP Programmer's Guide](https://ultra64.ca/files/documentation/silicon-graphics/SGI_Nintendo_64_RSP_Programmers_Guide.pdf#page=143)

The checked SDK debugger hooks in 1080° Snowboarding and Nightmare Creatures
all use `recomp_os_skip`. They include RMON register access, idle, single-step
and resume, the alternate idle-loop entry, RDB initialization and sends, and
the kernel debugger packet handlers. Void calls preserve the guest registers.
For calls with a result, the fingerprint's `skip_return` sets the guest return
value. Register queries return zero, and `__osRdbSend` returns the byte count
from `a1` so SDK send loops can finish. Both games skip the RMON word-send
and flush routines. Nightmare Creatures also skips the data and fault packet
routines. Super Mario 64 skips its kernel debugger packet handler.
The checked CPU watch-register setters also use `recomp_os_skip`. The SDK
WatchLo query reports zero for the disabled watchpoint.
The shared `osSetEventMesg` ignores RDB event registrations 15 through 22.
The scheduler stores the 15 standard event bindings.
[Nintendo SDK RDB buffer API](https://ultra64.ca/files/documentation/online-manuals/man-v5-2/allman52/n64man/os/osInitRdb.htm)

SDL playback runs asynchronously.
AI buffer timing and completion are modeled by the runtime. SDL sound-device
progress does not determine guest AI completion.

## How replacements are selected

[`tools/symbols.json`](../tools/symbols.json) records known SDK/library
bodies. Discovery scans the configured ROM regions, uses instruction prefixes
to find candidates, and requires a **complete-body SHA-256 match** before
binding a shared handler. Explicit game-profile hooks take precedence for
custom behavior. Unrecognized routines follow the normal translation path;
unsupported instructions or device operations fail explicitly.

When a native target is known and uniquely registered, generated code can call
its handler directly while retaining loaded-section validation and the game's
`prepare_call` callback. Guest return-address updates and branch delay slots
retain their MIPS semantics. Dynamic or ambiguous targets use `recomp_lookup`.

See [native hooks](native-hooks.md), [threading](threading.md),
[audio](audio.md) and [the recompilation pipeline](recompilation.md)
for implementation details.
