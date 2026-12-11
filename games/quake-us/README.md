# Quake 64 US

Original menu and playable first level, with movement, turning and shotgun firing previously observed. Full-game stability and saves remain unverified.

From the project root, import the pinned ROM using
`tools/import_rom.py --profile games/quake-us/profile.toml --rom /path/to/rom`.

```sh
python3 tools/build.py quake-us --release
./build/quake-us-release/bin/quake-us

python3 tools/build.py quake-us --debug
./build/quake-us-debug/bin/quake-us --help
```

**60 FPS gameplay** is enabled by default. Quake's scheduler can swap to a
completed framebuffer every vertical retrace during play. The game builds
the full view, including the weapon, for each frame. Use `--native-fps`
to restore the cartridge's two-retrace minimum (30 FPS). Menus and
intermissions keep their original cadence.

The US profile checks the scheduler function at `0x80049040` and its load
at `0x800492f8`. Only the minimum interval comparison uses the shorter
hold. The game loop at `0x8003b420` still measures elapsed seconds from
the 60 Hz retrace counter for movement and simulation. Controller reads
and audio task scheduling also use the original retrace counter.

When a graphics task arrives between retraces, the producer wakes the
game's scheduler if it is waiting on its empty event queue. The scheduler
picks up the next task from its original FIFO when the RSP is available.
This lets scenes that submit several RSP tasks finish within one retrace.

To replay the first-level strafing and walking check in Debug, use
`--rdp gles3.dll --frames 2070 --input games/quake-us/first-level.txt`
with `--save` pointing to a fresh Controller Pak. The shotgun should stay
aligned with the view as the strafe reverses. On Windows, both configurations
use optimized ANGLE. Quake's Debug build also enables CPU and RSP optimization
by default. Configure with `-DRECOMP_OPTIMIZE_DEBUG=OFF` for source stepping.

Default [WASD/mouse controls](controller.md) provide native movement, direct
mouse look, left-click fire, Space/right-click jump and wheel weapon cycling.
In split-screen deathmatch these controls drive player 1 in the top view.
Tab pauses, Escape releases the mouse and F4 recaptures it during play. Menus use
the original controls. Mouse sensitivity and inversion
use the shared settings. The Steam Deck package enables dual-stick controls:
the left stick walks and strafes proportionally, and the right stick turns and
looks. Quake's sensitivity, invert-look setting and button bindings still apply.
Set `RECOMP_QUAKE_GAMEPAD=0` and `RECOMP_QUAKE_MOUSE=0` for the original mapping.

Keypad `+` / `-` adjusts horizontal FOV live from the original **90 degrees** to
**140 degrees**, one degree per keydown with hold-to-repeat. Each launch starts
at the original FOV; lowering to the minimum restores it exactly. No FOV
environment variable is read. CPU clip planes expand with the GPU projection;
native depth and camera transformations remain intact.

## Play the campaign with ZeusBot

Enable ZeusBot to start each single-player level with one companion. Zeus follows
the player, engages visible monsters with a shotgun, and switches to an axe
when the shells run out. After a death, Zeus rejoins near the player when
there is room. The campaign uses the original full-screen view and one controller.

Place the original standard ZeusBot 2.05 archive at `local/zeus205s.zip`.
From the repository root, run

```sh
cmake --preset quake-us -B build/quake-us-release -DCMAKE_BUILD_TYPE=Release -DQUAKE_ZEUS_ARCHIVE:FILEPATH="$PWD/local/zeus205s.zip"
cmake --build build/quake-us-release --target quake-us
RECOMP_QUAKE_ZEUSBOT=1 ./build/quake-us-release/bin/quake-us
```

Choose **Single Player**. Omit the environment variable for a solo campaign.
Zeus and Reaper can be included in the same build. Each runs in its own game mode.

The shared translator verifies the original program and compiles its companion
decisions, animation, targeting, swimming and shooting routines to C. The adapter
connects them to the cartridge's entity allocator, collision, audio and damage
routines. Pickups are left for the human player. The PC mod's HUD, chat, optional
weapons and multiplayer bots are outside the campaign port. Jonathan E. Wright
authored ZeusBot. The original archive and generated bot code stay in the
private build. [Standard release](https://raw.githubusercontent.com/Jason2Brownlee/QuakeBotArchive/main/bin/zeus205s.zip)
and [author's source release and terms](https://raw.githubusercontent.com/Jason2Brownlee/QuakeBotArchive/main/bin/zeus_src.zip).

## Play against ReaperBot

A private build can give the second split-screen deathmatch slot to Steven Polge’s
ReaperBot 0.81. From the repository root, put the intact original archive at
`local/reaprb81.zip` and run:

```sh
cmake --preset quake-us -B build/quake-us-release -DCMAKE_BUILD_TYPE=Release -DQUAKE_REAPER_ARCHIVE:FILEPATH="$PWD/local/reaprb81.zip"
cmake --build build/quake-us-release --target quake-us
RECOMP_QUAKE_REAPERBOT=1 ./build/quake-us-release/bin/quake-us
```

Choose **Multiplayer**, select an arena, and choose **Begin Game**. Player 1
controls the top view and ReaperBot plays in the bottom view. The controller
Pak prompts for both slots can be answered with controller 1.

The build verifies the SHA-256 of `PROGS.DAT` and translates the bot’s QuakeC
bytecode into native C functions in `generated/quake-us/reaper_program.inc` in
the build directory. The adapter supplies live map entities, collision traces
and player commands. The cartridge handles pickups, weapons, damage and frags.
The bot runs at skill 1. The PC console and its bot administration commands
are outside this integration.

Polge’s distribution terms permit redistribution of the complete original
archive and restrict public or commercial derivatives. Keep the generated
source and bot-enabled executable private. [Original release and terms](https://www.gamers.org/pub/idgames2/quakec/bots/reaper/reaprb81.txt)
and [original archive](https://www.gamers.org/pub/idgames2/quakec/bots/reaper/reaprb81.zip).

## Ray-traced reflections

Launch with `--rt-reflections` and look down at the floor in the first level.
Floors and upward-facing slopes reflect the static level, including walls and
ceilings outside the camera view. The CPU traces one bounce per sample at
128×96 using the game's camera, textures and baked lighting. The GLES renderer
checks the floor depth before blending the reflection into the final frame.

This mode covers single-player world geometry. Monsters, pickups and moving
doors are outside the traced scene. The separate `--ssr` option uses visible
screen color and depth.

On the US ROM the world draw at `0x80025a08` reads the model through
`0x8008da00`. The adapter walks its BSP nodes at model offset `0x8c` and the
world submodel face range at `+0x58/+0x5c`. Each face points to its resident
polygon at `+0x24`, texture mapping at `+0x28` and lightmap at `+0x2c`.

## Port notes

The [controller and camera guide](controller.md) records exact ROM addresses,
ABI/field evidence, input timing and visibility behavior. ROM discovery and
translation evidence passed with all originals retained. Linux Debug and Release
checks exercised both sticks through the translated controller dispatcher,
including simultaneous movement and aim, inversion and native button actions.

`main.c` contains the shared entry point and lifecycle for Debug and Release.
Headers, adapters, `generate.py`, `profile.toml`, inventories and maintained
replay inputs live beside it. Generated code stays under the selected build
directory; private ROMs and saves stay in `local/`.

See [build/run options](../../README.md), [debugging](../../docs/debugging.md),
and [support status](../../docs/status.md).
