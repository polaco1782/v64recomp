# Duke Nukem 64 US

Earlier RT64 builds reached the original menus and first level with ABI1 audio and live input. Full-game progression remains unverified.

Single-player WASD/mouse controls are enabled by default. See the
[controller guide](controller.md) for bindings, settings, ROM evidence and
validation. `RECOMP_DUKE_MOUSE=0` restores the ordinary controller path.
The Deck launcher also enables `RECOMP_DUKE_GAMEPAD=1` for progressive left-stick
walking/strafe and right-stick look, preserving native menus and saved bindings.

From the project root, import the pinned ROM using
`tools/import_rom.py --profile games/duke-us/profile.toml --rom /path/to/rom`.

```sh
python3 tools/build.py duke-us --release
./build/duke-us-release/bin/duke-us

python3 tools/build.py duke-us --debug
./build/duke-us-debug/bin/duke-us --help
```

## Frame rate

During single-player first-person gameplay, Duke draws once per video retrace
by default. The simulation still advances every two retraces. Duke's view
routine blends the camera between simulation ticks. Menus,
the overhead map, scripted cameras and split-screen keep their original cadence.
Use `--native-fps` for the original draw rate throughout. The `--60fps`
and `--native-fps` options override the `RECOMP_DUKE_FPS` environment setting.

Duke enables compiler optimization in Debug. On the 4× GLES3 rooftop replay,
this raised host presentations from 51.6 to 59.7 per second. Configure with
`-DRECOMP_OPTIMIZE_DEBUG=OFF` for unoptimized source stepping.

To compare the two modes in Debug, run each with a fresh Controller Pak and
`--input games/duke-us/first-level.txt --frames 2160`. The replay enters
Hollywood Holocaust and turns the camera on the rooftop. Run to 2520
presentations to also fire the pistol in three bursts.

The extra gameplay view reuses the last draw's random seed for world
sprites and weapon flashes, then restores the simulation's seed. The
surveillance camera timer and the player's muzzle-light fade advance once
per drawn simulation tick. The cartridge routines are
[displayrooms](https://github.com/NBlood/Duke64-RE/blob/7ec429c4ba37245da5a5671a019e911b22ff318c/src/display1.c)
and [the weapon drawer](https://github.com/NBlood/Duke64-RE/blob/7ec429c4ba37245da5a5671a019e911b22ff318c/src/display2.c).

In a GLES3 rooftop firing comparison, both modes spent 24 pistol rounds and
produced the same light fade on game ticks. All 326 extra views preserved
the simulation's random seed and muzzle brightness, including 42 views
that consumed random values while drawing.

## DukeMatch bots

With one local player, **Number of DukeBots** offers **2**, **4**, or **8**
computer opponents. The highest setting puts nine players in the arena.
Extra players reuse the four original DukeMatch sprite palettes.
If a map has fewer starts than players, the game looks for free space near its
existing starts and checks the placement against the map walls. The results
screen shows kills, deaths and wins for every participant.

DukeBots search the reachable map for weapons, ammo for their current gun,
health and armor. A bot with a starting pistol values a shotgun or chaingun
more highly than a spare weapon. A badly hurt bot can head for health while
keeping its aim on an opponent. A well-equipped bot gives chase. If it loses
sight of its target, it checks for another visible opponent.

Bots seek steroids and jetpacks when they have none. They use steroids while
running on the ground. With fuel, a bot can fly over a ledge beyond jumping
height or hover during a firefight in a tall room. It descends before
switching the jetpack off. Debug builds log each inventory command with
the `[dukebot]` prefix.

Bots plan a route through connected sectors and transporters, with intermediate
waypoints around corners and islands. They use doors, jump ledges and duck under
low openings with the game's normal controls. When a bot stops getting closer
to its waypoint, it temporarily skips that crossing or pickup and tries another
route. If the opponent and supplies are unreachable, it explores rooms it has
visited least recently.

Between fights, bots can take a detour to a wall switch, a sprite button or an
undiscovered secret. They face the control and press Use. Linked switches get
a cooldown so a second bot does not immediately undo the first one's action.
Keycard panels require the matching card. Bots open hidden doors along their
route and earn secret credit by entering the room. Only human players can
activate a level-exit button.

Bots sometimes crouch while moving. A healthy bot with ammunition can also
stop on dry ground and camp crouched for a few seconds. It leaves early when
it spots an opponent or takes damage. The Debug console distinguishes camping
from a navigation stall and reports switch presses and discovered secrets.

Bots line up their pistol, alternate pistol, shotgun and chaingun shots before
firing in bursts. Higher skill settings keep the trigger down longer. The game
handles pickups, weapon changes, damage and respawns. Bot deaths appear at
the top of the screen, including kills by another bot. The numbers match
the player slots on the scoreboard.

Debug builds print `[dukebot]` lines to the console during DukeMatch. Each line
identifies the bot. Decision reports show its goal, movement or combat command,
and current equipment. A separate message marks the waypoint where a bot got stuck.

The US ROM profile verifies the CPU command builder at `0x800b5724`, the
`findotherplayer` call, the `cansee` and `clipmove` probes, and the inventory and
map data used by the planner.
[Duke64-RE bot reference](https://github.com/NBlood/Duke64-RE/blob/7ec429c4ba37245da5a5671a019e911b22ff318c/src/dukebot.c)

In a one-bot Piracy replay, the bot visited 31 sectors in its first 1,700
updates, up from seven with the previous AI. It collected armor and a first-aid
kit. In a three-bot Castle Dukenstein replay, two bots picked up and fired
shotguns and the third picked up and fired a chaingun. A Hollywood Holocaust
replay confirmed a button changed state. In a separate run with two bot spawns
placed outside closed secret doors, the game credited both discoveries.

## Screen borders

Single-player gameplay uses the full 320×240 frame. The cartridge clipped
22 pixels from each side and 16 from the top and bottom. Removing that clip
reveals more of the scene at the original camera angle. The game draws the
sky tile across all 320 pixels so turning past a building or fence reveals
sky at either edge. First-person weapons meet the bottom edge, and the
health and ammo panels sit in the lower corners.
The main-menu backdrop also fills the frame. Split-screen keeps its original layout.

## Level music

Desktop builds play the corresponding Duke Nukem 3D track on a loop during each
level. On first use Duke downloads the MP3 in the background and caches it as
`local/data/duke-us/music/NN.mp3`, where `NN` is the album track number.
Cached tracks work offline. If a download fails, the level continues with
cartridge audio. Set `RECOMP_DUKE_MUSIC=0` to disable the added music.
`--mute` also disables downloads. A custom `--data` directory carries its own
`music/` cache.

The mix includes the cartridge sound effects. The game uses the PC track for
each matching map, shares the source map's track across split boss levels, and
assigns album tracks to Duke64's exclusive multiplayer maps.
[Duke Nukem 3D soundtrack](https://downloads.khinsider.com/game-soundtracks/album/duke-nukem-3d) ·
[Duke Nukem 3D map and song list](https://infosuite.duke4.net/index.php?page=references_sound_list)

The decoder is the CC0 C library [minimp3 at revision 48e3a08](https://github.com/lieff/minimp3/tree/48e3a085f0e1a99446b34614e1e7f17f09dc2e82).

## Field of view

Use keypad `+` / `-` to adjust the single-player world-camera FOV live,
one horizontal degree per keydown; holding a key repeats. The minimum is the
exact original view (60 degrees vertically, about 75.2 horizontally at 4:3),
and the maximum is 140 degrees. Each launch starts at the original FOV. Lowering
to the minimum restores the original projection and visibility window. No FOV
environment variable is read. Changes print the current value to the console.

This works in Debug and Release independently of mouse capture. Multiplayer,
orthographic HUD/menu calls retain native behavior.

The verified `guPerspectiveF` wrapper updates both CPU float and GPU fixed
projection paths. World billboards receive the same focal-length ratio as the
projection, with anchors and HUD/weapon scaling preserved. The initial sector
window widens by `max(0, horizontal/2 + 1 - 35)` degrees on each side, retaining
native pitch overscan and recursive portal clipping. ROM bodies, operands and
call scope remain checked by generation; see the
[repeatable investigation guide](../../docs/field-of-view.md).

The world setup is at `0x80063bb8`; the original `guPerspectiveF` is at
`0x800c3130`. Its fixed-matrix path checks the saved parent return address so
unrelated SDK callers remain unchanged. The `scansector` wrapper at `0x8005962c`
widens only the first call from `drawrooms_`. The originals retain matrix
normalization, recursive portal clipping, visited lists and sorting.

Earlier FOV/input versions passed Debug/Release checks and the user's gameplay
test, including corrected billboard sizes at 110 degrees. The keypad/140-degree
extension has not been rebuilt or tested in game. Tilted views, portal traversal
and combined F7 expansion require gameplay acceptance.

`main.c` contains the shared entry point and lifecycle for Debug and Release.
Headers, adapters, `generate.py`, `profile.toml`, inventories and maintained
replay inputs live beside it. Generated code stays under the selected build
directory; private ROMs and saves stay in `local/`.

See [build/run options](../../README.md), [debugging](../../docs/debugging.md),
and [support status](../../docs/status.md).
