# v64recomp

**Your N64 favorites, with room to stretch out.**

v64recomp rebuilds N64 games as native Windows and Linux applications. Bring your
own ROM, build the game, and settle in with a wider view, familiar controls and
a few comforts that weren't around in the cartridge days.

Graphics tasks run the game's own recompiled Reality Signal Processor (RSP)
microcode. The **OpenGL ES 3.0 (GLES3)** backend draws the resulting commands
on desktop. The project also includes a [browser build](docs/webassembly.md)
that uses WebGL 2 and loads the matching ROM on page open.

| Make it yours | What you can do |
| --- | --- |
| **[Widescreen and ultrawide](#a-little-more-room-to-see)** | Expand the view to fit your window with **F7**, or keep the original proportions. |
| **[Texture packs and AI upscaling](#your-favorite-textures-in-one-place)** | Load Rice/GLideN64 PNG ZIPs, pick a texture in the scene, and generate an 8× replacement. |
| **[Adjustable field of view](#controls-that-feel-familiar)** | Find a comfortable view with **keypad + / −**, from the original angle up to **140°** in supported games. |
| **[WASD and mouse](#controls-that-feel-familiar)** | Move, look and aim with familiar PC controls in supported games, including mouse menu navigation in GoldenEye. |
| **[Steam Deck and preset controls](#take-it-to-your-steam-deck)** | Play through a native Linux package with the included **v64recomp - N64** Steam Input layout. |
| **[Low CPU usage](#a-lighter-load-on-your-steam-deck)** | Run the game's recompiled CPU instructions directly on the host. |

[Get started](#build-and-play) · [Games and progress](#games-and-progress) ·
[Controls](#controls-and-data) · [How it works](#technical-information-how-it-works)

![Ocarina of Time's title screen rendered in an ultrawide window by v64recomp and RT64](docs/screenshots/zelda-wide.png)

*Ocarina of Time, captured from an earlier RT64 build.*

This is an active porting project. Some games already reach playable levels;
others are still at their first menus. The [game notes](docs/status.md) explain
what has been tried and what still needs work, so you can choose where to start.

## Make yourself at home

### A little more room to see

Have a wide monitor? Resize the game window and press **F7** to expand the view.
Press it again to return to the game's original aspect ratio. Desktop builds start in a resizable 1280×960 window.

On GLES3, **F7** uses the game's native projection when a verified aspect
hook is available. Other titles keep their original framing rather than
stretching the picture.

### Smoother motion on a 60 Hz display

GLES enables frame interpolation by default. It replays supported Fast3D
and F3DEX display lists, including those in Duke Nukem 64 and Doom 64.
For other eligible geometry, it matches projected triangles between frames.
For a 30 FPS scene, GLES can draw a halfway pose on the first display tick
and the original pose on the second. Gameplay and audio use the game's own
clock. Fast camera turns and scene changes can fall back to native frames.
[Renderer details](docs/armv8-gles2.md#frame-interpolation).

### Your favorite textures, in one place

GLES applies HQ2x to native N64 textures by default. Set `RECOMP_GLES2_HQ2X=0`
to use the original texels. Texture packs take priority in GLES. Software RDP
applies HQ2x once to the completed native framebuffer. Set `RECOMP_SOFTWARE_HQ2X=2`
for a second pass (4× native width and height) or `RECOMP_SOFTWARE_HQ2X=0`
for nearest-neighbor enlargement.

Pass a Rice/GLideN64 PNG ZIP directly to the desktop game. For GoldenEye 007:

```sh
./build/goldeneye-us-release/bin/goldeneye-us --texture-pack ~/Downloads/ge007-hd-v2025.12.30-gliden64-png-hd.zip
```

**F5** switches between original and replacement textures. Press **F8** to pause
and open the texture editor. Visible triangles are outlined in cyan. Hover over
a triangle to turn its outline gold, then click to select its texture in the
gallery. If the triangle uses two distinct textures, **Shift-click** adds the
second to your selection. In the gallery, **Shift-click** thumbnails to add or
remove individual tiles, even across pages. Select a single tile to drop your
own PNG onto it.

![GoldenEye’s Dam with one rock-face triangle outlined in gold and its matching texture selected in the gallery](docs/screenshots/goldeneye-dam-triangle-picker.png)

#### Replace a texture with AI

Click **Improve with AI** for one tile or **Improve each** to send several native
tiles to your `chatgpt_proxy` server one at a time. The proxy runs signed-in Codex.
For adjoining panels or animation frames, select the first tile and Shift-click the
others in sequence, then click **Improve as set**. The AI sees all selected tiles
together. Use **Set layout** to specify adjoining pieces or animation frames.
The AI redraws the artwork in high definition. The editor checks alignment
against the native tiles before installing the generated pixels.
Replacements are **8× the original width and height**.
Each attempt starts from the native tile and asks Codex to preserve the
pattern, palette, lettering, tiling edges, and transparency.

![GoldenEye’s red 4 badge at the same display size, showing the native 32×32 tile, an earlier 4× edit, and the current 8× edit at 256×256](docs/screenshots/goldeneye-badge-native-4x-8x.png)

Add more tiles while Codex works. Close the editor to resume playing while the
queue runs. The game reloads each completed replacement automatically. The
editor writes the result into the ZIP passed
with `--texture-pack`, or creates `<data>/texture-overrides/textures.zip` if
you started without a pack. To undo an edit, select its tile and click
**Remove AI version** to restore the underlying texture. [Texture guide](docs/textures.md).

### Controls that feel familiar

If you're most comfortable with a keyboard and mouse, these games offer
desktop adapters (some opt in). Each one follows the game's own movement
and camera rules; the linked guides cover buttons, sensitivity and controller
fallback.

| Game | Keyboard and mouse | Adjustable FOV |
| --- | --- | --- |
| GoldenEye 007 | [WASD, mouse-look, aiming and menu cursor](games/goldeneye-us/README.md#mouse-and-keyboard) | [Original → 140°](games/goldeneye-us/README.md#field-of-view) |
| Doom 64 | [WASD, mouse look and combat](games/doom64-us/README.md#playing) | [90° → 140°](games/doom64-us/README.md#playing) |
| Quake 64 | [WASD, mouse-look and weapon cycling](games/quake-us/controller.md) | [90° → 140°](games/quake-us/README.md) |
| Quake II | [WASD, mouse-look and weapon cycling](games/quake2-us/controller.md) | [90° → 140°](games/quake2-us/README.md#adjustable-field-of-view) |
| Duke Nukem 64 | [WASD, mouse-look and combat controls](games/duke-us/controller.md) | [Original → 140°](games/duke-us/README.md#field-of-view) |
| Hexen | [WASD, mouse-look, combat and inventory](games/hexen-us/controller.md) | [Original → 140°](games/hexen-us/README.md#field-of-view) |
| Ocarina of Time US V1.2 | [WASD and third-person camera orbit](games/oot-us-v12/controller.md) | [Original → 140°](games/oot-us-v12/README.md#field-of-view) |
| Majora’s Mask | [WASD, actions and third-person mouse orbit](games/mm-us/README.md#desktop-controls) | [75.2° → 140°](games/mm-us/README.md#desktop-controls) |
| Rayman 2 | [WASD and native mouse camera controls](games/rayman2-us/README.md#keyboard-mouse-and-field-of-view) | [Original → 140°](games/rayman2-us/README.md#keyboard-mouse-and-field-of-view) |
| Turok US v1.2 | [WASD, mouse-look, weapons and automap](games/turok-us-v12/controller.md) | [Original → 140°](games/turok-us-v12/controller.md) |
| Turok 2 and Turok 3 | WASD and first-person mouse-look in [Turok 2](games/turok2-us/README.md) and [Turok 3](games/turok3-us/README.md) | Original → 140° |
| Nightmare Creatures | [WASD, mouse steering, dodges and combat](games/nightmare-us/controller.md) | [Original → 140°](games/nightmare-us/README.md#adjustable-field-of-view) |
| Banjo-Kazooie | [WASD, mouse orbit and first-person look](games/banjo-kazooie-us/README.md#desktop-controls) | [Original → 140°](games/banjo-kazooie-us/README.md#desktop-controls) |
| Super Mario 64 | [WASD and free mouse orbit around Mario](games/sm64-us/README.md#desktop-controls) | [Original → 140°](games/sm64-us/README.md#desktop-controls) |
| Perfect Dark | [Opt-in WASD and first-person mouse-look](games/perfectdark-us-v11/README.md#desktop-controls-and-field-of-view) | [Original → 140°](games/perfectdark-us-v11/README.md#desktop-controls-and-field-of-view) |

See the [per-ROM coverage and validation matrix](docs/desktop-coverage.md)
for pad-only mappings, renderer checks and outstanding camera work.

**FOV** means field of view: how much of the world you can see at once. In the
games listed with FOV controls, use **keypad + / −** to change the horizontal
angle one degree at a time, or hold a key to keep adjusting. Each launch starts
at the original view; lowering the setting to its minimum restores that view.
GoldenEye retains its native weapon zoom. These controls work in both builds.

Mouse support is specific to each game and mode. For example, Ocarina of Time's
mouse orbits the normal follow camera; first-person aiming keeps the native
controls. Nightmare Creatures uses horizontal mouse motion to turn the character.
The game guides record these limits and the current testing status, including
FOV changes that still need gameplay validation.

To get your desktop cursor back, press **Escape**. Press it again to resume mouse
capture. **F4** cycles outlines in Doom 64 and recaptures the mouse in other games.
Use **F10** or close the window to quit. Gamepads remain available; release mouse
capture or use the game's documented mouse-disable setting for its original
controller bindings.

### Take it to your Steam Deck

The Deck package runs natively on SteamOS and includes a ready-made controller
layout. After the [initial setup and ROM import](#build-and-play), build it on
an x86_64 Linux PC with:

```sh
./tools/build_steamdeck.sh oot-us-v12 4
```

The [Steam Deck guide](docs/steamdeck.md) walks through the container dependencies,
copying the package and your ROM, and adding `launch.sh` as a non-Steam game.
Keep Steam Input enabled and leave forced compatibility tools disabled.

From the extracted package in Desktop Mode, install the included preset:

```sh
./install-controls.sh
```

Restart Steam, then choose **Controller settings → current layout → Templates →
v64recomp - N64 → Apply Layout**. Launch through Steam so the layout is active.
You can also start with Steam's built-in **Gamepad** template.

The preset keeps analog movement and adds convenient C-button shortcuts on the
right trackpad and rear buttons. In GoldenEye, Duke Nukem 64, Quake 64, Quake II
and Turok, the left stick walks and strafes proportionally and the right stick
turns and looks. In the **Ocarina of Time Deck package**, the
left stick moves Link, the right stick positions the normal follow camera, and
the D-pad handles C-buttons, including ocarina notes. A/X are action/sword, the
left trigger targets, and the right trigger or bumper raises the shield.

See the [complete controller layout](tools/steamdeck/steam-input/README.md) to
make it your own. Hardware gameplay and performance coverage are still being
expanded; the package is not a claim that every port is fully tested on Deck.

### A lighter load on your Steam Deck

The design aims for **very low CPU usage on Steam Deck**. Static recompilation translates
the game's CPU instructions **once, when you build**, into native machine code.
During play, your Deck runs that compiled code directly. The GLES renderer processes graphics on a separate thread.

Together, these help keep CPU work light on a handheld. Actual CPU usage depends
on the game, scene and settings; shader compilation and Debug builds can add
extra work. For a look at your own Release build, the [built-in profiler](docs/profiling.md#built-in-profiler-including-steam-deck)
works on Deck without installing extra tools.

## Build and play

You'll need your own ROM for the exact revision the game profile expects.
The import tool checks it for you, so there's no need to rename files or convert
byte order by hand. ROMs and texture packs aren't included.

Desktop builds use OpenGL ES 3.0 and statically recompiled graphics microcode. Use `--wasm` for a browser build, which runs the same shaders on WebGL 2. [Supported games and build commands](docs/armv8-gles2.md#checked-programs-and-acceptance).

### 1. Get the source and dependencies

Clone the repository:

```sh
git clone https://github.com/polaco1782/v64recomp.git
cd v64recomp
```

| Platform | What to prepare |
| --- | --- |
| **Windows** | Follow [Windows setup](docs/windows.md) for Visual Studio, Python and vcpkg dependencies. Open `v64recomp.sln`, select your game and build Release. |
| **Linux** | Python 3.11+, a C/C++ compiler, CMake 3.25+, Ninja, OpenSSL 3, SDL2, libcurl 7.85+, OpenGL ES 3 development headers and a GLES 3 driver. |
| **Steam Deck** | Follow the [container build guide](docs/steamdeck.md) on your Linux PC. It uses Debian 12 so the package doesn't depend on newer host libraries. |

On Linux, install the Python build dependencies from the checkout root:

```sh
python3 -m venv .venv
.venv/bin/python -m pip install -r requirements.txt
```

### 2. Import your ROM

Here's Super Mario 64 US as an example:

```sh
.venv/bin/python tools/import_rom.py \
  --profile games/sm64-us/profile.toml --rom '/path/to/Super Mario 64.v64'
```

For Ocarina of Time, use the **US V1.2** ROM and its matching profile:

```sh
.venv/bin/python tools/import_rom.py \
  --profile games/oot-us-v12/profile.toml --rom '/path/to/Ocarina of Time.n64'
```

The importer accepts `.z64`, `.v64` and `.n64`, verifies the exact size and SHA-1,
and copies the normalized ROM into ignored `local/`. It rejects a mismatched
revision or a destination containing different bytes. On Windows, use
`.\.venv\Scripts\python.exe` in place of `.venv/bin/python` after setup.

### 3. Build, then play

Use one preset per game and select the build configuration and target with flags.
From the repository root, these commands build Super Mario 64 US:

| Target | Release | Debug |
| --- | --- | --- |
| Desktop (GLES3, software, paraLLEl-RDP) | `python3 tools/build.py sm64-us --release` | `python3 tools/build.py sm64-us --debug` |
| Browser WebAssembly | `python3 tools/build.py sm64-us --release --wasm` | `python3 tools/build.py sm64-us --debug --wasm` |

`python3 tools/build.py sm64-us` defaults to desktop Release. Replace `sm64-us`
with any [game ID](#games-and-progress). The script puts the desktop RDP
plugins next to every game executable; the first build fetches the pinned
Vulkan backend sources. Use `--without-parallel-rdp` for an offline build with GLES and software rendering. The browser build uses only built-in WebGL 2 and finds an installed
Emscripten SDK or reuses one from an existing Wasm configuration.

Run the executable from its build tree, or serve the browser build locally:

```sh
./build/sm64-us-release/bin/sm64-us
./build/sm64-us-debug/bin/sm64-us
python3 tools/serve_web.py --directory build/sm64-us-wasm-release/bin
```

On Windows, use the Visual Studio solution or [VS Code launch entries](docs/windows.md#vs-code).
For command-line builds, the [Windows guide](docs/windows.md) has the matching
PowerShell commands and executable paths.

## Games and progress

These are starting points for exploration, not promises of full-game completion.
Each title links to its own setup and port notes; [support status](docs/status.md)
keeps the detailed validation history and known gaps.

| Game | Game ID | Current milestone |
| --- | --- | --- |
| [Super Mario 64](games/sm64-us/README.md) | `sm64-us` | Castle Grounds gameplay and castle lobby transition. |
| [GoldenEye 007](games/goldeneye-us/README.md) | `goldeneye-us` | Menus and playable Dam. |
| [Ocarina of Time US V1.2](games/oot-us-v12/README.md) | `oot-us-v12` | File selection and new-game opening; broader validation in progress. |
| [Majora’s Mask US](games/mm-us/README.md) | `mm-us` | File creation, FlashRAM reload and playable opening forest in earlier RT64 builds. |
| [Perfect Dark US V1.1](games/perfectdark-us-v11/README.md) | `perfectdark-us-v11` | Carrington Institute and a tested mission transition. |
| [Quake 64](games/quake-us/README.md) | `quake-us` | Original menus and playable first level. |
| [Quake II](games/quake2-us/README.md) | `quake2-us` | Strogg Outpost gameplay; Expansion Pak enabled. |
| [Doom 64 US](games/doom64-us/README.md) | `doom64-us` | Staging Area gameplay, shotgun pickup and Controller Pak creation on GLES. |
| [Duke Nukem 64](games/duke-us/README.md) | `duke-us` | Menus and first-level gameplay. |
| [Hexen](games/hexen-us/README.md) | `hexen-us` | Class selection and first-level fighter gameplay. |
| [Nightmare Creatures](games/nightmare-us/README.md) | `nightmare-us` | Character selection and playable Chelsea. |
| [Harbor Run 64](games/harbor-run-64/README.md) | `harbor-run-64` | Walk among pedestrians, ride the bus or drive a delivery through Liberty City traffic. |
| [Paper Mario (US)](games/paper-mario-us/README.md) | `paper-mario-us` | Creates and reloads a save. Mario can walk and jump in Peach's Castle after the opening journey through Toad Town. |
| [Shadow Man](games/shadowman-us/README.md) | `shadowman-us` | Menus, movement and rendered level progression. |
| [Turok: Dinosaur Hunter US v1.2](games/turok-us-v12/README.md) | `turok-us-v12` | Experimental; first-person gameplay and automap. |
| [Turok 2: Seeds of Evil US 1.0](games/turok2-us/README.md) | `turok2-us` | Port of Adia gameplay with WASD, mouse-look and the native pause menu in earlier RT64 builds. |
| [Turok 3: Shadow of Oblivion US](games/turok3-us/README.md) | `turok3-us` | Playable opening of Chapter 1, The Breach, in earlier RT64 builds with WASD, mouse-look and adjustable FOV. |
| [1080 Snowboarding JU revision 0](games/1080-us/README.md) | `1080-us` | Intro, title and Select Rider; riding unvalidated. |
| [Banjo-Kazooie US revision 0](games/banjo-kazooie-us/README.md) | `banjo-kazooie-us` | Experimental; original startup and callback bring-up in progress. |
| [Resident Evil 2 US revision 1](games/re2-us-v1/README.md) | `re2-us-v1` | Experimental; opening movie and title menu. |
| [Disney's Donald Duck: Goin' Quackers US revision 0](games/donald-duck-us/README.md) | `donald-duck-us` | Desktop GLES reaches Forest Edge with movement, jumping, stereo audio and Controller Pak saves. |
| [Rayman 2](games/rayman2-us/README.md) | `rayman2-us` | Experimental; title and language selection. |
| [Carmageddon 64 US revision 0](games/carmageddon64-us/README.md) | `carmageddon64-us` | Quick Start city race with acceleration, steering and stereo audio on desktop GLES. |
| [Conker's Bad Fur Day](games/conker-us/README.md) | `conker-us` | Experimental; logo intro and audio. |
| [Duke Nukem: Zero Hour](games/duke-zero-hour-us/README.md) | `duke-zero-hour-us` | Copyright/logo screens; gameplay bring-up in progress. |
| [007: The World Is Not Enough](games/twine-us/README.md) | `twine-us` | Experimental; startup and audio bring-up in progress. |

<details>
<summary>ROM filenames and checksums</summary>

Import is the easiest way to check your ROM: it verifies size and SHA-1 against
`games/<game>/profile.toml`. These MD5 values identify the normalized files:

| Filename | MD5 |
| --- | --- |
| `1080.ju.z64` | `fa27089c425dbab99f19245c5c997613` |
| `banjo-kazooie.us.z64` | `b29599651a13f681c9923d69354bf4a3` |
| `donald-duck.us.z64` | `0e0e920ab13ef13508f5a98cc4cd2ff8` |
| `doom64.us.z64` | `b67748b64a2cc7efd2f3ad4504561e0e` |
| `duke-zero-hour.us.z64` | `026789d47db5fe202a76f89797b33ac7` |
| `duke.us.z64` | `c7f1a43764a26da2e43f2a36a5f76e4c` |
| `carmageddon64.us.z64` | `31bb57c1fad0d47dc2353c1950b11886` |
| `conker.us.z64` | `00e2920665f2329b95797a7eaabc2390` |
| `goldeneye.us.z64` | `22ff6c18eb028792ef350554b1e1fa68` |
| `hexen.us.z64` | `eb98f1b8c6898af7417f6882946da9b3` |
| `mm.us.z64` | `2a0a8acb61538235bc1094d297fb6556` |
| `nightmare.us.z64` | `4116cf435db315a2481af8d1e9352feb` |
| `oot.us.v12.z64` | `57a9719ad547c516342e1a15d5c28c3d` |
| `perfectdark.us.v11.z64` | `e03b088b6ac9e0080440efed07c1e40f` |
| `quake2.us.z64` | `cc93c30c633ff461c29b54ceabefd701` |
| `quake.us.z64` | `097605021951024c3ecb2d502c0c2a9f` |
| `rayman2.us.z64` | `03aa4d09fde77eed9b95be68e603d233` |
| `re2.us.rev1.z64` | `1add2c0217662b307cdfd876b35fbf7a` |
| `shadowman.us.z64` | `b457298b87b85bbf950f24867daa9475` |
| `sm64.us.z64` | `20b854b239203baf6c961b850a4a51a2` |
| `turok.us.v12.z64` | `039875b92c0e4fef9797ec1744877b17` |
| `turok3.us.z64` | `1211c556d77b169d81a666a9661e1777` |
| `twine.us.z64` | `9d58996a8aa91263b5cd45c385f45fe4` |

</details>

## Screenshots

A few moments captured from the native builds:

| Super Mario 64 · Castle Grounds | GoldenEye 007 · gameplay |
| --- | --- |
| ![Mario in Castle Grounds](docs/screenshots/super-mario-64.png) | ![GoldenEye 007 in first-person gameplay](docs/screenshots/goldeneye-007.png) |
| **Ocarina of Time · title screen** | **Perfect Dark · Carrington Institute** |
| ![The Legend of Zelda: Ocarina of Time title screen](docs/screenshots/ocarina-of-time.png) | ![Perfect Dark in the Carrington Institute](docs/screenshots/perfect-dark.png) |

## Controls and data

Keep these shortcuts handy while you play:

| Key | What it does |
| --- | --- |
| **F1** or **hold R5 for 0.75 seconds** with the Deck's **v64recomp - N64** layout | Plug or unplug the Rumble Pak on port 1. |
| **F7** | Toggle widescreen expansion (GLES3: only with a game-specific aspect hook, in supported scenes). |
| **F8** | Open the desktop texture editor. |
| **F6** | Cycle through the four-panel overview, four-panel dual-texture inspector, each diagnostic fullscreen, and the final frame. |
| **F5** | Reload texture packs and switch original/replacement textures. |
| **Keypad + / −** | Adjust FOV in the [supported games](#controls-that-feel-familiar). |
| **F12** | Open or close GameShark cheats on desktop. Browser builds also have a **Cheats** button below the canvas. |
| **Escape** | Toggle mouse capture when a mouse adapter is enabled. |
| **F4** | Cycle outlines in Doom 64. Recapture the mouse in other games. |
| **F10 (mouse mode) / close window** | Quit. With the original keyboard mapping, Escape quits. |

The default gamepad mapping uses the left stick for analog movement, the right
stick for C-buttons, A/X for N64 A/B, left trigger for Z, right trigger/bumper for
R, and Menu/Start for Start. The D-pad stays the N64 D-pad. Ocarina of Time's
Deck mode uses right-stick camera control and D-pad C-buttons instead.

Without a game-specific mouse adapter, the shared keyboard mapping is arrows
for the stick, A/X/Z for N64 A/B/Z, S for Start, C/V for L/R, and I/J/K/L for
C-buttons. See the [individual control guides](#controls-that-feel-familiar)
for the WASD layouts.

On desktop, `--rdp software` rasterizes raw RDP geometry on the CPU at twice the
native width and height for display and writes native-resolution results to guest RAM.
`--rdp gles3.so` selects the GLES module and `--rdp parallel-rdp.so`
selects paraLLEl-RDP. An optional build from the patched RT64 fork adds
`--rdp rt64.so`. GLES3 is the default module when no renderer is selected. On
Windows, interactive launches open the renderer picker. See [RDP plugins](docs/rdp-plugins.md)
for build and compatibility details.

ROMs, saves, texture packs and crash dumps stay in ignored `local/`. Editor replacements go in the data directory under `texture-overrides/`. The [cheat menu](docs/cheats.md)
downloads ROM-specific codes from Mupen64Plus and Project64 and caches them for
offline use.

If something goes wrong, controlled failures in both builds save a JSON report
and RAM snapshot to `local/crashes/<game>/`. Keep the executable and generated
sources with the report. Run `.venv/bin/python tools/analyze.py crash REPORT.json`
to inspect it, or use `tools/analyze.py --help` to list the ROM analysis commands. Host faults
outside those checks need a debugger or core dump. See [debugging](docs/debugging.md)
and [live code repair](docs/live-repair.md) for the next steps.

## More build options

<details>
<summary>Build presets and compiler selection</summary>

List game workflows with `cmake --workflow --list-presets`. The flag launcher
runs `cmake --workflow --preset <game>` with a configuration-specific build
directory. Native workflows promote published live functions and review discovery
before building with four compiler jobs. Browser workflows build the ROM-verified
CPU and graphics RSP code directly.

For a custom configuration, pass CMake cache flags directly and build that directory:

```sh
cmake --preset quake2-us -B build/quake2-us-debug -DCMAKE_BUILD_TYPE=Debug
cmake --build build/quake2-us-debug -j 8
```

A plain `cmake --workflow --preset quake2-us` uses
`build/quake2-us` and the project defaults on first configure.

Release builds optimize generated CPU code for size (`-Oz`, falling back to
`-Os`; `/O1 /Os` on MSVC), while the runtime and native adapters retain their
speed optimization. Generated CPU objects avoid LTO, and unused sections can be
discarded. Set `-DRECOMP_OPTIMIZE_SIZE=OFF` to use the previous compiler policy.
Linux Release executables keep their debug information in a compressed matching
`bin/<game>.debug` file. Keep that file for source-level diagnostics; it is not
required to play. Set `-DRECOMP_SEPARATE_DEBUG_INFO=OFF` to retain debug information
inside the executable. MSVC continues to produce PDB files. Native games build
as position-independent executables on Linux, including an explicit PIE link.
See the [size measurements](docs/code-expansion.md#release-build-policy).

CMake prefers Clang (`clang`/`clang++`), falling back to GCC (`gcc`/`g++`) when
the corresponding Clang compiler is unavailable. Explicit `CC`/`CXX`,
`CMAKE_C_COMPILER`/`CMAKE_CXX_COMPILER`, and toolchain selections take precedence.
Existing build directories keep their cached compiler; use a new build directory
to apply the default to a previously configured build.

The equivalent explicit CMake configuration is:

```sh
cmake -S . -B build/quake-release -G Ninja -DRECOMP_GAME=quake-us -DCMAKE_BUILD_TYPE=Release
cmake --build build/quake-release -j 4
cmake --build build/quake-release --target run
```

CMake selects one game per build tree and regenerates CPU sources when the ROM,
profiles, inventories or generator change. Unchanged generation is cached. Missing
ROMs or generation failures stop configuration explicitly. The generation log is
in the build directory. CPU sources are split into smaller files for parallel
compilation. Use `-DRECOMP_GAME=none` to build shared libraries.

</details>

<details>
<summary>Bundle ROM content or compress an executable</summary>

To include the game's ROM content in the executable with verified CPU code
zeroed before embedding:

```sh
cmake --preset sm64-us -B build/sm64-us-release -DCMAKE_BUILD_TYPE=Release -DRECOMP_EMBED_ROM=ON
cmake --build build/sm64-us-release -j 4
./build/sm64-us-release/bin/sm64-us
```

The original ROM is required to build, but embedded builds launch without an
external ROM. `--rom PATH` still loads and verifies an original ROM for comparison.
`-DRECOMP_EMBED_ROM=OFF` restores external-ROM builds (the default).
See [ROM content packaging](docs/rom-packaging.md) for supported layouts,
removal reports and the limits of code stripping.

Install [UPX](https://upx.github.io/) and add `--upx` to a desktop Debug or
Release build to create a compressed copy of the executable.

```sh
python3 tools/build.py sm64-us --release --upx
```

For an existing build tree, run `cmake --build build/sm64-us-release --target pack`.
The `pack` target uses `upx --best --ultra-brute` and checks
the packed file with `upx --test`. It writes `bin/packed/sm64-us` in the build
directory and keeps the original executable. To run the packed copy in place,
pass the renderer plugin path, for example `--rdp ./build/sm64-us-release/bin/gles3.so`
from the repository root on Linux. These maximum compression settings
can take a long time. Packing is optional and works with every game, including
embedded-ROM builds. CMake automatically finds UPX on `PATH` and caches its path
globally for the build tree, preserving an explicitly configured path.
If UPX is outside `PATH`, configure with
`-DRECOMP_UPX_EXECUTABLE=/path/to/upx`.

Pass a texture ZIP at launch with `--texture-pack`.

</details>

## Release and debug

Use **Release** for everyday play and performance measurements. **Debug** adds
the tools for investigating a port. Both keep runtime correctness checks and
shared crash reporting.

<details>
<summary>Debug commands, captures, profiling and project layout</summary>

`games/<game>/main.c` contains one entry point, bootstrap and frame loop for
both builds. Game headers, adapters, generation helpers and maintained replay
inputs live beside it. There are no per-mode source folders or runner wrappers.
Small `#ifdef RECOMP_DEBUG` blocks contain any game-specific diagnostics;
shared replay, capture, audio recording and tracing are provided by the runtime.
See [the game layout and starter pattern](docs/adding-a-rom.md#7-add-the-native-application-and-cmake-integration)
when adding a title.

Release retains correctness checks and shared crash reporting without routine
reports or captures. Debug adds symbols, unoptimized game code, tracing,
and optional captures. GLES3 also supports the F6 diagnostic views in Release. Game code and native adapters use the selected configuration.

For a pause and in-process repair of missing compiled code or checked
indirect targets, see [live code repair](docs/live-repair.md).

For thread CPU usage and sampled function call stacks, see
[CPU profiling](docs/profiling.md). `tools/profile_execution.py` attaches to a
running game and saves thread counters and optional perf reports under
`build/profiles/`.

```sh
python3 tools/build.py quake-us --debug
./build/quake-us-debug/bin/quake-us --frames 300 --capture-every 60
./build/quake-us-debug/bin/quake-us --trace-calls
cmake --build build/quake-us-debug --target report
```

All executables accept `--help`, `--rom FILE`, `--data DIR`, `--save FILE`,
`--crash-dir DIR`, `--frames N` (0 runs until close), and `--mute`.
Debug additionally supports `--input FILE`, `--wav FILE`, `--audio-trace FILE`,
`--capture-every N`, and `--trace-calls`. Per-game availability is listed in
[the debug workflow](docs/debugging.md). For the CMake run target, pass arguments
with `-DRECOMP_RUN_ARGS='--frames;300;--mute'` at configuration.

VS Code's **Debug: <game> (Windows)** and **Release: <game> (Windows)** configurations
build with MSVC and launch the matching `.exe` with the Visual Studio debugger;
see [VS Code on Windows](docs/windows.md#vs-code) for setup and output paths.
The **(Linux)** configurations configure/build the matching Ninja preset and
launch with GDB. Breakpoints work in game adapters, the shared runtime, backends
and generated `cpu-*.c` files. Persistent translation fixes belong in the
generator or checked metadata.

</details>

## Demos and homebrew

There's more here than retail games. Try the Bad Apple!! video demo or the N64
MP3 decoder with a local music file.

<details>
<summary>Build the Bad Apple demo or MP3 player</summary>

### Bad Apple demo

The `bad-apple` target runs krom's N64 Bad Apple!! video demo. **The demo ROM
is not included in this repository or release packages. Building this target
automatically downloads it from the [upstream project](https://github.com/PeterLemon/N64/tree/7085543e4a19d8c539fc9e0a4d2869e788b4ed4b/Video/I8LZRLEVideo),
verifies its pinned size and SHA-256, and caches it in `local/bad-apple.z64`.**
Later builds reuse the verified local file and can run offline. The executable
loads that external ROM; embedding is disabled for this target. The upstream
code license does not establish redistribution permission for the music/video.

After installing the build dependencies above, use the **Bad Apple demo**
VS Code build/launch entries, the Visual Studio `bad-apple` project, or:

```powershell
# Windows
.\tools\build_msvc_project.ps1 -Game bad-apple -Configuration Release
.\build\bin\Release\bad-apple.exe
```

```sh
# Linux
python3 tools/build.py bad-apple --release
./build/bad-apple-release/bin/bad-apple
```

See the [demo notes](games/bad-apple/README.md) for its source, download behavior,
runtime implementation and validation status.

### MP3 player

The `media-player` target runs Media Player V2's recompiled MP3 decoder with
native file selection, pause/resume and restart controls. Building **N64 MP3
Player** automatically downloads the [official V2 homebrew ROM](https://github.com/lewilou22/N64-Media-Player/releases/tag/V2),
verifies its pinned size and SHA-256, and caches it in `local/media-player.z64`.
Later builds reuse the verified cache offline. Drop a local MP3 onto its window
to play it.
See the [player notes](games/media-player/README.md) for setup and decoder scope.

</details>

## Technical information: how it works

The build verifies a game ROM, discovers functions using checked profiles and
inventories, translates MIPS instructions into C11, and compiles the generated
code into a native executable. Game logic runs as compiled host code while the
ROM supplies its original assets and data.

N64 games link Nintendo's OS library, libultra, into the ROM. During the build,
the recompiler identifies verified public calls and internal SDK helpers and
binds their original guest addresses to shared native handlers. For example,
Majora's Mask still runs its own save code. Its FlashRAM calls use the runtime
to erase a sector, transfer a page buffer and program the save chip. The game
receives the completion messages it expects. [OS emulation and native calls](docs/os-emulation.md).

Supported audio tasks run their own compiled RSP programs, and SDL plays the PCM output.

### From a display list to a frame

In graphics high-level emulation (HLE), a host implementation recognizes a
microcode's display-list commands and supplies their behavior. v64recomp
recompiles the RSP program that gives those commands their meaning. This lets
the game's own instructions handle details such as custom vertex formats,
lighting and clipping.

1. **At build time**, the game profile identifies the graphics microcode in
   the verified ROM, including known code overlays. The generator translates
   its RSP instructions into C11 and the host compiler builds them into the game.
2. **When the game submits a graphics task**, the runtime matches the task's
   code and data fingerprints to the profile. By default the compiled RSP reads
   the display list and game data from N64 memory and emits commands for the
   Reality Display Processor (RDP). The optional RT64 renderer can read a
   supported display list directly and use its matrices for frame interpolation.
   Verified tasks outside RT64's decoder coverage use the compiled RSP.
3. **The GLES3 backend draws those RDP commands.** It decodes triangles and
   rectangles, reads textures and palettes from N64 texture memory, and uses
   shaders for the RDP color combiner. A render thread draws into framebuffers
   while the game can continue on the CPU. The video interface selects the
   image for presentation. Desktop GLES3 and browser WebGL 2 share the shaders.

Some programs feed the RDP directly. For example, the Bad Apple demo submits
raw RDP commands to this same backend. Resident Evil 2 also writes its software
video frames into guest RAM, which the renderer can present directly.
See the [RSP execution and GLES3 renderer notes](docs/armv8-gles2.md).

The technical documentation covers each part:

- [Complete process flow](docs/process-flow.md): graphs covering ROM import, generation, compilation, packaging, runtime services, workers and failure investigation.
- [Recompilation pipeline](docs/recompilation.md): ROM mappings, discovery, translation and native execution.
- [Adding a ROM](docs/adding-a-rom.md): step-by-step porting, required tools, missing symbols and crash investigation.
- [ROM diagnostic collection](docs/rom-diagnostics.md): one command to gather verified failure evidence, with a workflow for models tracing callbacks, loads and tasks.
- [MIPS code expansion and native efficiency](docs/code-expansion.md): measured size ratios, a MIPS → C → x86-64 example and compiler optimizations.
- [OS emulation and native calls](docs/os-emulation.md): why OS support is needed, which calls are replaced and how guest behavior is preserved.
- [Native hook recognition](docs/native-hooks.md): ROM fingerprints, game-specific overrides and guarded direct calls.
- [Thread scheduling and task execution](docs/threading.md): priorities, blocking, synchronous task processing and asynchronous rendering/playback.
- [Audio processing](docs/audio.md): native DSP tasks, AI timing and SDL playback.
- [Floating-point semantics](docs/fpu.md): guest rounding, exceptions and host arithmetic.

## Layout

- `games/<game>/`: shared headers, adapters, `generate.py` and `profile.toml`.
- `games/<game>/main.c`: shared Debug/Release application and game lifecycle.
- `games/<game>/*.json`: checked ROM inventories and game-specific metadata.
- `runtime/`, `include/`, `backends/`: shared runtime and rendering/audio services.
- `cmake/`, `CMakePresets.json`: game selection, generation, build and run integration.
- `tools/`: shared ROM import, discovery, translation and crash inspection tools.
- `third_party/`: vendored runtime, UI and texture libraries.
- `local/`: private ROMs, saves, packs, renderer data and crash dumps.
- `build/`: disposable generated sources, binaries and debug output.

See [audio](docs/audio.md), [floating point](docs/fpu.md),
[threading](docs/threading.md), [native hooks](docs/native-hooks.md),
[debugging](docs/debugging.md), and [textures](docs/textures.md).

## Legal and third-party software

v64recomp is licensed under the **GNU General Public License, version 2**
(`GPL-2.0-only`); see [LICENSE](LICENSE). Third-party components retain their
original licenses and notices; see [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

This repository does not include or distribute ROM images or copyrighted game
assets. Users must provide their own ROM files. The project uses free and
open-source software; each third-party component remains subject to its own
license.
