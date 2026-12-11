# GoldenEye 007 US

Original startup, menus and playable Dam. CPU inventory is partial and remaining unsupported functions fail explicitly. Full-game progression remains unverified.

From the project root, import the pinned ROM using
`tools/import_rom.py --profile games/goldeneye-us/profile.toml --rom /path/to/rom`.

```sh
python3 tools/build.py goldeneye-us --release
./build/goldeneye-us-release/bin/goldeneye-us

python3 tools/build.py goldeneye-us --debug
./build/goldeneye-us-debug/bin/goldeneye-us --help
```

`main.c` contains the shared entry point and lifecycle for Debug and Release.
Headers, adapters, `generate.py`, `profile.toml`, inventories and maintained
replay inputs live beside it. Generated code stays under the selected build
directory; private ROMs and saves stay in `local/`.

`profile.toml` contains the checked `discovery.jump_tables`. `generate.py` resolves
them from the fingerprinted, decompressed startup data before discovery checks
their transfer instructions and code targets.

Guest fibers use the profile's entry-based diagnostic names: `n64-main`, `n64-idle`,
`n64-scheduler`, `n64-sound` and `n64-fault`. `n64-sound` runs translated
sound code; native DSP synthesis runs synchronously on the main stack. See
[CPU profiling](../../docs/profiling.md) for thread counters and function samples.

After the first graphics task, the common frame loop services VI/AI deadlines and worker
completions between presentations through `recomp_game_pace`. The shared
scheduler parks the priority-zero thread when it reaches the empty branch
at `0x7000071c`. During cartridge boot the ROM sets its stack
to `0x803ab410`. The shared IPL runner hands control to thread 3 when the ROM
first calls `osStartThread` at `0x700006d4`.

See [build/run options](../../README.md), [debugging](../../docs/debugging.md),
and [support status](../../docs/status.md).

Press F12 for the shared [GameShark menu](../../docs/cheats.md) in Debug or Release.

## Audio

Both renderers run the recompiled GoldenEye RSP audio program in Debug and Release.
[GoldenEye audio validation](../../docs/audio.md#goldeneye-us-compiled-audio)

### Audio DMA cache recovery

The warning snapshots `warning-24048-60663945707700.json` and
`warning-24048-60664262225600.json` show all 64 sample DMA buffers in use and
`g_DmaState.firstFree == NULL`. Their frame counters are 13748 and 13751;
17 and 15 buffers respectively still belong to the frame two generations older.
The original `amDmaCallback` at `0x70002424` returns an unrelated buffer on a
cache miss when the free list is empty. Both failing ADPCM commands consume
that buffer at byte offset 1, interpreting sample payload as a predictor.
The ROM copies themselves match the buffers' recorded cartridge addresses.

`audio_dma.c` wraps the fingerprinted original callback in both configurations.
On a full-cache miss it returns the oldest buffer at least two frames old to
the free list, then lets the translated callback perform its normal ROM DMA.
Cache hits and current/previous-frame buffers remain intact. The original
cleanup at `0x70002610` sweeps before incrementing the frame counter, explaining
the retained older generation; `amMain` at `0x70001f7c` waits for the preceding
task's completion. These paths were checked against the generated code and
the [GoldenEye audio-manager reference](https://github.com/n64decomp/007/blob/master/src/audi.c).
This recovery does not expand the pool: exhaustion entirely within the protected
generations still follows the original fallback.

The Release executable rebuilt successfully on 2026-10-30. In-game validation
is left to the user at their request; further testing was waived.

## Combat AI

Shared guard combat uses the native selector in `ai.c`, enabled by default in
Debug and Release. At roughly four to twenty metres, armed guards use their
weapon-specific walking and firing animation while moving across Bond's view.
Their hips turn into the stride while their torso tracks Bond. A guard commits to
one direction for about 0.7 to 1.6 seconds, brakes into a reversal, and can
close the distance or back off as it circles. Walls and other characters
constrain each stride. At point-blank range guards can plant their feet to
shoot. Distant guards can advance under fire.

On first sight or after losing contact for over a second, a guard takes
roughly 0.15 to 0.35 seconds to react before choosing an attack. The original
weapon raise and firing cadence follow. The spotting roll still uses the
reduced difficulty-adjusted penalty and the game's vision cone, fog and
line-of-sight checks.

A guard with one-third health or less finishes its hit reaction and seeks
cover after a bullet hit or near miss. It checks the far side of solid props
and nearby floor around walls, then sprints to a reachable spot where the
obstacle shields the centre and both shoulders of a kneeling guard. It holds
fire during the sprint and while kneeling. It
checks again if Bond flanks it or the cover is destroyed.

When Bond is within three metres of a destructible crate, oil drum, gas tank
or loose explosive, a guard in firing range can aim at the prop. It chooses the
nearest eligible prop it can see. Shots use the game's weapon and collision
routines, so a crate can take several hits to explode. Moving away from the
prop or destroying it ends the guard's attack on it.

Ordinary stationary guards now wander along the map's connected navigation
points at walking speed. They start after a one-to-three-second pause and rest
for two to five seconds between walks, choosing another direction each time.
This includes the shared idle-animation list when it returns to ordinary guard
behavior. A bounded search of up to 64 connected waypoints chooses destinations
three to fifteen metres away, searching beyond nearby points instead of repeatedly
selecting the closest point. Failed destinations are retried after one second.
The original pathfinding handles routes, doors and collision. Roaming guards
check for Bond while walking; sight, nearby fire, injury and sound investigation
take priority, including during shared idle behavior. A guard that makes less
than twenty centimetres of progress in three seconds abandons that route and
tries another destination; walks also have a thirty-second limit. Existing
patrols and mission-owned movement keep their assigned routes.

Idle ordinary guards have a separate sneeze timer: the first opportunity is
after four to eight simulation seconds, followed by ten to fifteen seconds
between opportunities. Busy animations delay the sneeze until they finish.
Guards can also sneeze while waiting at an investigated sound's destination.
The original idle-animation selections remain available.

Guard bullets can damage other guards. A surviving ordinary guard that takes
bullet damage from another guard finishes its injury reaction, then targets the
shooter instead of Bond. It can pursue the shooter, returning to normal behavior
when the shooter dies, leaves the shared guard behavior or stays out of sight
for ten seconds. Mission-owned and invincible actors keep their original AI.

Weapon noise now uses an eight-metre base range plus 2.5 times the original
weapon radius. The base hearing range is fourteen metres for bullet impacts and
small impact effects and forty-five metres for explosions. Each guard's hearing
scales these ranges. Ordinary guards, including the shared deaf-guard list,
interrupt idle activity and investigate the sound's position and navigation tile. Moving Bond afterward does not move
that destination. On arrival, guards wait at the sound location until they see
Bond, hear another sound or the ten-second memory expires. The replacement owns
this investigation instead of letting the original hearing scripts redirect it
to Bond. Silence generates no alert; footstep sounds remain unchanged.

Shared pursuit follows the last seen or heard position for up to ten simulation
seconds, using the game's sprint mode and collision/navigation checks. It keeps
an active route and limits replanning to twice per second. Guards can reacquire
Bond while investigating instead of finishing the entire route first. The
persistent combat list uses the same decisions, removing its random stop/start
loop. Decisions run at most twenty times per simulation second, independently of
rendering FPS.

Ordinary scientists start attacking when Bond is visible within six metres.
Unarmed scientists use the original shared TT33 routine to turn, draw a pistol
and fire; armed scientists enter the shared combat selector immediately. The
reaction latches so approaching and retreating cannot repeatedly restart the
draw animation. Dr. Doak stays friendly and keeps his decoder interaction.
Scientists still count toward the game's civilian-casualty objectives.

Other mission scripts, vehicles and characters observed with invincibility
retain their translated behavior. Menus, cutscenes, watch, tank gameplay and
multiplayer also retain the original AI. Set `RECOMP_GOLDENEYE_AI=0` before
launching to use the original AI throughout, including for comparisons.

The wrappers cover `ai` (`0x7f035484`), `ailistFindById` (`0x7f035398`), the
weapon-noise scan (`0x7f022eec`), prop impacts (`0x7f06441c`), explosion creation
(`0x7f09c250`), the legacy hearing alert (`0x7f029c00`), target resolution
(`0x7f032c78`), guard firing (`0x7f02d734`) and bullet damage (`0x7f02727c`).
The speed-rating wrapper (`0x7f023bc0`) adjusts only the guard spotting call
at `0x7f029fd4`. Strafing uses the armed walk initializer (`0x7f02587c`).
The model movement call at `0x7f01fd64` redirects the stride before the
game checks character collision and updates the floor, model and rooms.
Cover uses the original line test, floor lookup, volume test and sprint routing.
The list lookup catches an attack-list transition inside the interpreter,
preserves its caller's return list and resumes it after the native decision.
The firing wrapper cancels retaliation bursts whose guard target becomes invalid.
It also rechecks an explosive target's identity, condition and distance to
Bond. The scenery selection uses 34 model names from the US cartridge. Loose
explosive items use the same weapon IDs as the game's bullet-detonation branch.
For a target without ordinary collision geometry, the firing guard aims at
the centre of its model bounds. The bullet tests those bounds alongside
walls, doors and other props, so an obstruction can still take the hit.
The checked weapon-scan alert call is suppressed for adapted guards: its original
body copies Bond's current coordinates into the shared last-position fields.
Mission actors retain that original alert. Sound investigation uses its own
coordinates and restores them before requesting a route.
Sneezes use the original animation helper (`0x7f033700`) with animation ID,
frames, sound flags and interpolation read from the ROM-checked idle script.
Its six o32 arguments use a private outgoing stack area. Bullet retaliation is
attributed only at the checked guard-fire damage call, after actual health damage.
Guard targets retain their prop, model and character identity so reused slots cannot inherit
a grudge.
Wandering uses the checked nearest-waypoint helper (`0x7f027cd4`), pad distance
(`0x7f032e48`) and walking helper (`0x7f02abb4`). The connected-neighbour search
(`0x7f033834`) and tile-waypoint scan (`0x7f027bf4`) bind the graph pointer,
record size, pad/neighbor fields and negative-pad terminator to the ROM. The
adapter bounds the active table before following indices, searches connected
points without changing character pad presets, and retries other candidates
when the original walking helper rejects a route.
`profile.toml` pins complete function bodies, the self-switch call/delay pair,
structure operands, simulation clock and decompressed script/table bytes.
Generation verifies these and emits `goldeneye_ai_config.h`; reference source
is not a build dependency. Semantic names were traced from the pinned
[interpreter](https://github.com/n64decomp/007/blob/c4356466796c697dfd298010b9bed261f9ed8c6a/src/game/chrai.c),
[shared scripts](https://github.com/n64decomp/007/blob/c4356466796c697dfd298010b9bed261f9ed8c6a/src/game/chraidata.c),
[actions](https://github.com/n64decomp/007/blob/c4356466796c697dfd298010b9bed261f9ed8c6a/src/game/chraction.c)
and [explosions](https://github.com/n64decomp/007/blob/c4356466796c697dfd298010b9bed261f9ed8c6a/src/game/explosion.c),
then checked against the supplied ROM SHA-1
`a963ea5308a4dda41354bca7751446248302a099`.
The scientist body IDs are checked against the native body/model table; the
shared draw script is checked against global list 16. Doak's Facility identity
and initial script come from the pinned
[Facility setup](https://github.com/n64decomp/007/blob/c4356466796c697dfd298010b9bed261f9ed8c6a/assets/obseg/setup/UsetuparkZ.c).

Earlier sanitizer checks covered hearing ranges, register preservation,
self-noise suppression, target resolution and burst cancellation. Sound
investigation, scientist reactions, sneezes, friendly-fire retaliation and
wandering still need gameplay confirmation, as do combat balance and mission
progression.

A rendered Dam replay showed a guard firing from its armed walking pose as
it moved sideways. In controlled encounters, a guard at 25% health sprinted
and knelt behind a wall and a wooden crate. The game's bullet-line test
confirmed each obstruction.

In earlier controlled Dam encounters, guards shot a wooden crate 1.6 metres
from Bond until it exploded and detonated a remote mine two metres from him
with one bullet. In both cases the guard dropped the target after the explosion.

## Mouse and keyboard

Single-player on-foot gameplay uses mouse-look and WASD by default. Mouse motion
changes view angles directly; WASD uses the game's original movement and collision.
The adapter temporarily uses control style 1.2 inside input processing and restores
the selected style afterwards. Settings and saves retain the selected control style.

| Control | Action |
| --- | --- |
| Mouse / WASD | Look / move and strafe |
| Left / right mouse | Fire / original aim mode |
| Mouse in the mission menus | Move the target cursor |
| Left / right mouse in menus | Confirm / back |
| Scroll up / down | Previous / next weapon |
| E or R / Q | Use or reload / change weapon |
| Tab | Start / watch menu |
| Arrows / Enter | Menu direction / confirm |
| Esc / F4 | Toggle mouse capture / recapture after release or focus loss |
| F10 | Quit |

Mouse capture stays active in the front-end menus so mouse movement controls the
original target cursor. Arrows and gamepads remain available alongside the mouse.
Esc releases the mouse; F4 recaptures it. Capture releases during watch transitions
and when the window loses focus. Tank, multiplayer, death and scripted-camera
states fall back to the original controller path. Release mouse capture to use
the dual-stick gamepad controls below. Original aiming restrictions still apply.

Set `RECOMP_GOLDENEYE_MOUSE=0` to disable mouse controls and retain the shared
keyboard mapping. `RECOMP_GOLDENEYE_GAMEPAD=0` also restores legacy stick mapping.
`RECOMP_MOUSE_SENSITIVITY` sets degrees per mouse count (default `0.08`, range
`0.001..10`); `RECOMP_MOUSE_INVERT_Y=1` inverts vertical movement. These environment
settings apply at launch in Debug and Release.

### Input implementation and validation

`input.c` adapts `bondviewProcessInput` at `0x7F081974`, scoped to its call from
`MoveBond` with return PC `0x7F084788`. It consumes mouse motion once per eligible
guest update and rebuilds orientation with the original angle helper before
movement. Wheel detents are queued and mapped to the original A / A+Z weapon
cycling actions. The shared transport and original-preserving wrappers are
described in [native hooks](../../docs/native-hooks.md).

The front-end cursor adapter wraps `frontUpdateControlStickPosition` at
`0x7F009B84`. In the title/menu stage it consumes mouse motion once, moving the
original cursor by half a menu pixel per mouse count before the original routine
adds keyboard/gamepad movement and clamps it to the viewport. Menu movement is
independent of gameplay look sensitivity and pitch inversion. The wrapper's full
body fingerprint and cursor globals (`0x8002A908`, `0x8002A90C`) are verified during
generation. Left/right clicks use the original confirm/back button paths.

`input_analysis.py` is a required generation dependency. It verifies function
fingerprints, call sites, player offsets and state globals declared in
`profile.toml`, and writes `input-hooks.json` into the selected build directory.
The semantic reference is [n64decomp/007](https://github.com/n64decomp/007/tree/c4356466796c697dfd298010b9bed261f9ed8c6a),
checked against this profile's exact ROM rather than assuming retail addresses.

Windows validation on 2026-10-30 included Debug/Release builds and a rendered Dam
replay with 510 adapted updates. It verified angular displacement, movement,
angle limits, control-style restoration and watch/death fallback. Mouse movement
was also confirmed through user playtesting. The later recapture and wheel
changes were built in both configurations; gameplay testing was left to the user.
Tank, multiplayer and full-game progression remain unverified.

The menu mouse change was confirmed working through user playtesting on
2026-11-02. Debug and Release builds passed; a bounded Debug desktop smoke run
also rendered startup and exited successfully.

Debug reads optional mouse replay input from `RECOMP_GOLDENEYE_MOUSE_REPLAY`.
Each row contains `eligible_update dx dy move_x move_y active`. Update indices
must increase.
The standalone investigation checks, fixtures and scratch output were removed
after recording their findings here.

## Field of view

Use keypad `+` / `-` to adjust FOV live, one horizontal degree per keydown;
holding a key repeats. The range is the exact original view (60 degrees
vertically, about 75.2 horizontally at 4:3) through 140 degrees. The original
view is the default each launch. Lowering to the minimum restores the original
FOV path. No FOV environment variable is read. The current angle is printed to
the console when it changes.

This works in Debug and Release independently of mouse capture. Native weapon
zoom retains its optical magnification ratio. The override applies to active
single-player gameplay; menus, watch, death, locked controls, scripted cameras
and multiplayer retain original behavior. F7 widescreen is independent of FOV.

The original `viSetFovY` body remains translated and updates VI projection and
player camera scaling together. Full bodies, caller/delay pairs, player offsets
and the native 60-degree literal are checked against the ROM by `generate.py`
and `input_analysis.py`; generation emits `fov-hooks.json` and `input-hooks.json`.
See the [investigation guide](../../docs/field-of-view.md).

The setter is at `0x70004544`, scoped to viewport, zoom and level-render returns
`0x7f086fcc`, `0x7f07e730` and `0x7f0be510`. Native player FOV/zoom fields remain
unchanged, preventing compounding across updates. The
[pinned camera reference](https://github.com/n64decomp/007/blob/c4356466796c697dfd298010b9bed261f9ed8c6a/src/game/bondview.c)
guided identification; all runtime addresses and operands were checked against
this ROM independently.

Earlier FOV versions passed ROM/translation checks and the user's gameplay test.
Linux Debug/Release builds also passed on 2026-11-03. Full-range keypad adjustment
and broader aiming/zoom transitions remain unverified.

## Dual-stick gamepad and widescreen

Single-player on-foot controls use the left stick for movement/strafe and the
right stick for horizontal/vertical look. LT fires; RT or RB aims; A changes
weapons, X uses/reloads and Start opens the watch. Menus retain native navigation.
Steam Deck packages enable these controls and disable mouse capture by default.
On PC, release mouse capture with Escape before using the gamepad. Set
`RECOMP_GOLDENEYE_GAMEPAD=0` to use the saved native controller style instead.

The adapter temporarily selects native 2.2 Galore (index 5) inside the verified
`MoveBond` input call, routing primary axes to look and the checked secondary
`joyGetStickX/Y` reads to movement. The original functions still execute once.
Primary R becomes secondary Z for native aiming. The selected control style is
restored after the call, without changing the save or exposing another player.
Watch, death, tank, scripted cameras and multiplayer retain the native path;
controller/mouse replays do not inherit physical gamepad look.

GoldenEye's backgrounds are CPU-projected RDP triangles. F7 uses
the native player/VI aspect setters (`0x7f09b224`, `0x70004590`) at the four
ROM-checked viewport call sites. Both CPU visibility/scale and GPU projection
receive the same native aspect, scaled for the window and the watch's existing
4:3/16:9 choice. Native top/bottom letterboxing and zoom are retained. GLES presents the completed anamorphic framebuffer at the accepted aspect.
Menus, watch and excluded cameras retain original presentation. The HUD follows
the native framebuffer layout, so it stretches horizontally in wide gameplay.
The Steam Deck RT64 launcher opens at the panel's 1280×800 resolution and
enables 16:10 gameplay. F7 switches back to 4:3.

ROM fingerprints, call/delay words and field operands pass generation checks.
Linux Debug/Release and the Debian 12 Steam Deck build pass. A live Dam virtual
gamepad test verified right-stick turning/pitch without movement and left-stick
strafing/walking without turning, with control-style restoration. Widescreen
screenshots at 16:10 and 16:9 show background coverage at both edges, and F7
reset/watch return were exercised. Broader level/portal transitions,
weapon zoom and physical Deck control acceptance remain to be tested.

## Performance investigation

GoldenEye's main loop checks elapsed time and the number of unfinished graphics
tasks at each retrace. In an eight-second Jungle firefight on desktop GLES
Release, it skipped 180 refresh decisions. At 147 of those, the clock allowed a
new update but two graphics tasks were still outstanding. A completed display
list waited a median 15.4 ms for the RSP to start it.

In the default 60 FPS gameplay mode, submitting a graphics task wakes the ROM's
scheduler to drain its command queue between retraces. The cartridge already
sends its graphics client every retrace and its audio client every other retrace.
GoldenEye computes elapsed 60 Hz ticks from the guest Count register and uses
them for movement and the mission timer. The title screen, watch transitions
and paused simulation use the cartridge scheduler. Use `--native-fps` to select
cartridge scheduling throughout, or `--60fps` to request the gameplay wake.

For the Debug Dam replay, use a fresh EEPROM with
`--input games/goldeneye-us/dam.txt --frames 2030 --save PATH`. The route starts
a mission, moves Bond, fires the starting pistol and opens and closes the watch.
The optimized Debug build is the default for this game. Configure with
`-DRECOMP_OPTIMIZE_DEBUG=OFF` for ordinary source stepping.

The Windows replay below used optimized Debug game code, 1× resolution and
complete one-second timing windows within Dam mission ticks 300–749. Each swap
is a guest `osViSwapBuffer` request. The title can already approach 60 swaps/s
with cartridge scheduling in lighter scenes.

| Renderer | Cartridge swaps/s | 60 FPS mode swaps/s |
| --- | ---: | ---: |
| RT64 Release plugin, first run | 55.7 | 59.9 |
| RT64 Release plugin, repeat | 58.2 | 57.6 |
| GLES3 Debug plugin | 27.5 | 25.6 |

The RT64 results varied between runs. GLES3 remained below 30 in that part of Dam. Both modes advanced the mission
clock at about 60 ticks/s on each renderer. The held PP7 trigger produced a
30-tick interval during steady fire. In a separate controlled RT64 run with a
loaded KF7, both modes fired all 30 rounds with a median interval of three
mission ticks. GoldenEye counts gameplay updates for automatic fire, so the
original firing rate can vary when a scene misses retraces.

In the ROM, `__scMain` waits on the interrupt queue.
Only its retrace handler drains the command queue, before it notifies the
graphics producer. SP and DP completions can start tasks already on the
scheduler's lists. The `osRecvMesg` override handles the extra wake at the
interrupt-queue receive in `__scMain`. Keeping the wake on the priority-30
scheduler ensures it records the active SP/DP tasks after starting the SP and
before handling another completion. The scheduler chooses the next task using
its original audio priority and SP/DP availability checks. The two-task limit and completion
messages still protect the game's display-list buffers. The shared RSP vector
operations and GLES texture block loads also take less CPU time.

The following measurements used an earlier renderer build with the
`--interpolate` option. Current GoldenEye builds use the game's own draw cadence.

With the same route, controls and `--ssao --ssr --interpolate`, the median
display-list wait fell to 0.9 ms. GoldenEye accepted 472 updates in eight
seconds (59.0/s), up from 299 (37.4/s), with eight refreshes blocked by the
queue. These counts come from the guest's update decision. Guard actions can
vary between runs.

On Runway, the exterior exceeded the GLES renderer's former 128-tile cache.
With HQ2x and `--ssao --ssr --interpolate`, five seconds of outdoor play
made 44,601 native tile requests. Replaying those exact requests against the
larger cache reduced misses from 24,146 to 282. Each hit reuses the uploaded
texture and mipmaps.

In separate desktop Release captures of the exterior, HQ2x and its corner
calculation fell from 38.7% to 0.9% of CPU samples. The renderer averaged
26.5 presentations per second before the change and 60.0 after it. These
windows used different camera paths and include repeated or interpolated
presentations.

A confirmed 25-second slow-Dam capture on 2026-11-03 measured 45.7% of one
logical CPU in `n64-main` and 37.8% in the owner, with about 19,000 voluntary
switches/second on each. GPU busy samples averaged 38.2%, with median 8% and
brief 100% spikes. The workload is serialized between guest and owner, so low
average utilization does not establish spare execution time. The earlier
33.9% total-CPU capture had an unconfirmed scene and is not the comparison.

`runtime.checkpoint_interval = 512` batches ordinary guest backedges instead of
using the shared default 64. Explicit polling-loop yields and priority
preemption retain their immediate paths; the VI clock and 60 Hz presentation
deadline stay unchanged. This reduces repeated context serialization and
device polling in GoldenEye's CPU render/visibility work.

Equivalent desktop Release title-sequence runs at seconds 25..40 measured
CPU consumption of 0.193 versus 0.149 logical cores (about 23% lower), and
6,538 versus 1,055 scheduler dispatches/second (about 84% fewer). Display
callbacks remained about 60/second. These are callback/CPU measurements, not
unique game-frame or compositor FPS. Debug/Release and Deck builds pass;
the user still observed drops below 40 FPS on Deck after this change.

A second confirmed 25-second Dam capture measured 46.7% of one logical CPU in
`n64-main`, 26.8% in the owner, and roughly 4,500/5,100 voluntary switches/second
respectively. GPU busy averaged 28.4% (median 5%). The Deck's gamescope FPS limit,
dynamic refresh and reported display refresh were all 60. The two captures did
not lock the camera to identical coordinates, so they establish reduced
scheduler overhead and a remaining bottleneck, not a gameplay FPS gain.

In the second CPU sample, `mips_fp_binary` accounted for 17.63% of user CPU
samples directly. The background portal routine at `0x7f0b7f84` accounted for
13.12% including its callees; those costs overlap. The exact-US-address
[background reference](https://github.com/n64decomp/007/blob/c4356466796c697dfd298010b9bed261f9ed8c6a/src/game/bg.c)
identifies portal traversal. The
[collision reference](https://github.com/n64decomp/007/blob/c4356466796c697dfd298010b9bed261f9ed8c6a/src/game/stan.c)
identifies other sampled routines `0x7f0b0e24` (`stanTestLineUnobstructed`) and
`0x7f0b18b8` (`stanTestVolume`). These observations support a CPU geometry and
visibility bottleneck; low aggregate CPU/GPU utilization does not rule it out.
The checked ROM remains the US image declared in `profile.toml`.

With `RECOMP_OPTIMIZE_SIZE=OFF`, Release enables link-time optimization for
GoldenEye and its runtime when the toolchain supports it. Clang also specializes
the binary FP helper at translated call sites, where the operation, format and
register indices are constants. The default size policy keeps FP helpers shared
and uses the common compact CPU compilation settings; see the
[Release size audit](../../docs/code-expansion.md#release-build-policy).
Strict floating-point flags, rounding, exceptions and host-state restoration
remain enabled. Debug and other games retain the ordinary helper. This targets
arithmetic overhead without changing portal visibility or collision behavior.
A temporary differential check matched 1,520,000 arithmetic/conversion/compare
cases and 647,970 traps with Clang 22 and the Debian Clang 14 Deck compiler,
including all rounding modes and MXCSR/x87/errno restoration. A 40-million-call
normal-operand arithmetic microbenchmark with Clang 14 took 1.053 seconds before
and 0.729 seconds after specialization on the desktop CPU. This is not a Deck
FPS measurement; the title sequence changed little. The Deck itself passed
600 frames with its embedded pack and the same 1,520,000-case differential check,
preserving the player's save byte-for-byte. Its single arithmetic benchmark
used 1.459 versus 1.306 seconds of CPU time (about 10% lower). The specialized
build is installed, but the remaining slow Dam view still requires gameplay
comparison.

See [frame timing capture](../../docs/profiling.md#frame-pacing-and-stutter).
