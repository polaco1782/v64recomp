# Building for Steam Deck

Build against an older glibc in a container on your x86_64 Linux PC, then copy
the resulting package to the Deck. Compiling on a newer distribution can import
glibc and libstdc++ symbol versions that SteamOS does not provide.

This build uses **Debian 12 (Bookworm), glibc 2.36**, and targets a native SteamOS
desktop/Game Mode launch with glibc **2.36 or newer** and a GCC 12 or newer
C++ runtime (`GLIBCXX_3.4.30`). On the Deck, check glibc with:

```sh
getconf GNU_LIBC_VERSION
```

This is a userspace compatibility target; Deck hardware gameplay and performance
still need testing. It does not change SteamOS or replace its system libraries.

Use `tools/build_steamdeck.sh goldeneye-us 4` to package the GLES3
renderer and compiled graphics RSP in `build/steamdeck/goldeneye-us-gles/`.

## Build on your PC

Use rootless Podman, Docker or Bubblewrap. Bubblewrap may already be installed
as a dependency of desktop software. To install its host dependencies on Fedora:

```sh
sudo dnf install bubblewrap util-linux shadow-utils curl tar coreutils
```

Import your ROM as described in the root
[README](../README.md). For Ocarina of Time, the profile requires US V1.2 and the
normalized file `local/oot.us.v12.z64`. Then run:

```sh
./tools/build_steamdeck.sh oot-us-v12 4
```

The first argument is any supported game ID; the second is the number of build
jobs (default 4). The default game is `oot-us-v12`.
The script automatically selects Podman, Docker, then Bubblewrap, in that order.
Set `CONTAINER_ENGINE=podman`, `docker` or `bwrap` to choose explicitly:

```sh
CONTAINER_ENGINE=bwrap ./tools/build_steamdeck.sh oot-us-v12 4
```

Initial setup needs network access for Debian packages; generation dependencies
are installed from the repository's pinned `requirements.txt` inside Debian.
All three engines use the same dependency setup script and compilation steps.

Bubblewrap needs Linux user namespaces, `unshare --map-auto`, and working
`newuidmap`/`newgidmap` helpers. Your account must have subordinate UID and GID
ranges in `/etc/subuid` and `/etc/subgid` (normally configured when the account
is created). The script runs without sudo. It downloads an official Debian image
layer pinned to a Git revision and SHA-256 digest, verifies it before extraction,
then installs dependencies inside that filesystem. It caches the result under
`build/steamdeck/bwrap/`; subsequent runs reuse it. A lock serializes Bubblewrap
setup/builds, and a change to the shared dependency setup script reruns setup.
Only the Debian filesystem is writable during package installation. During
compilation it is mounted read-only, along with the checkout; the game build directory and private temporary files are writable. Host package
installations and the host environment are excluded from the build.

The script builds the runtime, game and GLES renderer inside Debian 12. It explicitly
selects the container's Python interpreter, avoiding the host `.venv`, and uses
generic x86_64 compiler flags. It keeps game artifacts in
`build/steamdeck/<game>-gles/`. The checkout stays read-only during the container build.
Podman/Docker image builds receive only the Dockerfile and dependency setup
script; ROMs never become image layers.

The results are:

```text
build/steamdeck/oot-us-v12-gles/package/
build/steamdeck/oot-us-v12-gles/oot-us-v12-steamdeck.tar.gz
```

The package bundles the executable's shared dependencies from Debian, including
OpenSSL and SDL2. glibc, libstdc++, libgcc, the graphics driver stack and the
X11/XCB/Wayland libraries come from the Deck. This lets a newer graphics driver
load its matching C++ runtime and window-system libraries.
`GLIBC-REQUIREMENTS.txt` records the highest required glibc and GLIBCXX symbol
versions for each bundled ELF; packaging rejects versions newer than glibc 2.36
or GLIBCXX 3.4.30.
`DEPENDENCIES.txt` records bundled and system dependencies. Packaging also
checks library resolution and runs the launcher's `--help` inside Debian.
This verifies loader/startup compatibility, without exercising graphics or gameplay.

By default the package excludes ROMs, existing saves, texture packs and generated
CPU sources. Supply your own matching ROM separately. If the build explicitly
enables ROM embedding, packaging preserves it and the launcher uses the embedded
content. These private packages
contain the supplied assets; existing saves are still excluded.
Keep the build tree for crash investigation. To package again, move the previous
`package/` directory aside first: the tool refuses to overwrite a directory that
may contain your saves.

## Copy and launch

Copy the archive to the Deck using your preferred transfer method. In Desktop
Mode, extract it to a writable folder, for example:

```sh
mkdir -p ~/Games/v64recomp
tar -xzf oot-us-v12-steamdeck.tar.gz -C ~/Games/v64recomp
```

For built-in CPU profiling, from the extracted directory run:

```sh
./launch.sh --profile deck-profile --profile-delay 20 --profile-seconds 30
```

Play the scene during the capture window. The game writes `deck-profile/` after
30 seconds of recording and keeps running. Read `hotspots.txt` for CPU totals
and hot functions, `thread-hotspots.txt` for the functions within each thread,
and `stacks.folded` for caller paths. Each capture needs a new directory name.
No Python, `perf` installation, or sudo is required. See [CPU profiling](profiling.md)
for sampling limits and report formats.

Copy your own imported, normalized ROM to the extracted package before launch:

```text
~/Games/v64recomp/oot-us-v12-steamdeck/local/oot.us.v12.z64
```

An existing OOT save can be copied to `local/oot.us.v12.z64.sram`. Launch with:

```sh
~/Games/v64recomp/oot-us-v12-steamdeck/launch.sh
```

Keep the whole package together, including `lib/`. The launcher uses its own
directory for ROMs, saves, cheat catalogs, textures and crash dumps regardless of
the current working directory. You can append the normal game arguments, such
as `--mute`, `--frames 300` or a different `--rom`/`--save` path.

Add `launch.sh` as a **non-Steam game** in Desktop Mode to launch it from Game
Mode. Leave forced compatibility tools disabled for this native build; Proton
is for Windows executables. This package does not target the older Sniper runtime.
The launcher selects X11/Xwayland. F7 toggles widescreen in games with a native aspect hook.

The shared SDL gamepad backend reads the left stick as **analog input**, with a
12% radial deadzone and continuous travel from gentle movement to full speed.
Keep Steam Input enabled and select its built-in **Gamepad** template for the
basic controls. Mapping the stick to arrow keys removes analog movement.

The package also includes a selectable **v64recomp - N64** Steam Input template.
From the extracted package in Desktop Mode run:

```sh
./install-controls.sh
```

Restart Steam, open the non-Steam game's **Controller settings → current layout
→ Templates**, select **v64recomp - N64**, then **Apply Layout**. The installer
detects native/Flatpak Steam and copies only our VDF into its templates directory.
Use `./install-controls.sh --steam-dir PATH` for a different Steam installation.
It saves a backup when replacing an edited copy of our template; it does not
modify other layouts. No sudo or Python is needed on the Deck. Steam updates
may remove custom templates; rerun the installer if the layout disappears.
Launch the game's shortcut through Steam in Desktop Mode or Game Mode so Steam
activates that layout for the Deck controls. To update a game's existing layout,
rerun the installer, restart Steam and reapply **v64recomp - N64**.

| Deck control | N64 control |
| --- | --- |
| Left stick | Analog stick |
| D-pad | C-buttons in OOT, GoldenEye, Duke, Quake 64, Quake II and Turok gameplay; N64 D-pad in other games |
| A / X | A / B |
| B / Y | C-down / C-left |
| Left trigger | Z (OOT targeting) |
| Right trigger / bumper | R (OOT shield) |
| Left bumper | L |
| Menu | Start |
| Right stick | Camera in OOT; look in GoldenEye, Duke, Quake 64, Quake II and Turok; C-buttons in other games |
| Right trackpad directions | C-buttons |
| Right stick click | C-up |
| L4 / R4 | C-up / C-down |
| L5 / tap R5 | C-left / C-right |
| Hold R5 for 0.75 seconds | Plug or unplug the Rumble Pak on port 1 |
| Hold View for 1.5 seconds | Exit normally |

Games that support the Rumble Pak drive both Deck haptics through Steam Input.
Port 1 automatically uses rumble when the accessory slot is free. If the game
starts with a Controller Pak, hold R5 to swap in the Rumble Pak. Hold it again
to restore the Controller Pak.

GoldenEye, Duke Nukem 64, Quake 64, Quake II and Turok share the same
single-player stick layout. Push the left stick forward to walk, sideways to
strafe, or diagonally to combine them. Travel controls movement speed. The
right stick turns and looks through each game's own camera controls. Quake II
and Turok accept `RECOMP_QUAKE2_GAMEPAD=0` and `RECOMP_TUROK_GAMEPAD=0`,
respectively, to return to their previous controller mappings.

Rayman 2 and Super Mario 64 use the left stick for proportional movement. The
right stick operates their native C-button camera controls.

In Quake 64 single-player gameplay, the left stick walks and strafes with
proportional speed. The right stick turns and looks using Quake’s sensitivity
and invert setting. The left stick also navigates menus. Set
`RECOMP_QUAKE_GAMEPAD=0` to use the original N64 stick assignments.

The custom template sets Steam's stick inner deadzone to zero so the app applies
the deadzone once. C-buttons and triggers use separate press/release thresholds
to avoid flicker near their activation point. Controllers can be connected or
removed while running; keyboard controls remain available, and losing window
focus releases game input. The first recognized gamepad controls port 1.
See the shipped `steam-input/README.md` for layout details and customization.

The OOT package defaults `RECOMP_OOT_GAMEPAD_CAMERA=1` and `RECOMP_OOT_MOUSE=0`.
The left stick moves Link and navigates menus, the right stick orbits the
standard third-person follow camera, and the top-left D-pad supplies all four
C-buttons, including ocarina notes. The right stick has a 12% radial deadzone
and proportional camera speed; it operates independently of mouse capture.
Z-targeting, dialog, pause and special camera modes retain native behavior.
Set `RECOMP_OOT_GAMEPAD_CAMERA=0` before launching to restore the original
gamepad mapping. These settings take effect when the game starts.

Deck launchers disable desktop mouse capture by default for games with a
mouse adapter. This includes Super Mario 64, Rayman 2, Banjo-Kazooie, Doom 64,
Majora’s Mask and all three Turok games. Explicit environment settings override
the launcher defaults. Existing packages need the updated launcher as well as
the game and renderer binaries.

Duke additionally enables `RECOMP_DUKE_GAMEPAD=1`: left-stick travel controls
walking/strafe speed continuously and the right stick turns/looks. Menus and
saved action bindings remain native. Set `RECOMP_DUKE_GAMEPAD=0` to restore its
original N64 stick assignment, where C-buttons supply digital movement.

The VDF format is checked against Steam's installed Deck Gamepad template;
installation follows [EmuDeck's template workflow](https://emudeck.github.io/community-creations/steamos/community-creations/#how-to-download-steam-input-profiles).
The Steam client must still load and apply the layout on the Deck; local tests
of SDL virtual controllers do not establish physical Deck gameplay acceptance.

The first run can spend time compiling shaders. Check actual play,
audio, controls, save persistence and frame pacing on the Deck before treating
the build as accepted.

## Continuous audio gaps

To capture 30 seconds of Release audio timing, run this from the extracted
package directory and let the window close automatically:

```sh
RECOMP_AUDIO_TRACE="$PWD/audio.csv" ./launch.sh --frames 1800 > audio.log 2>&1
```

`audio.log` records the SDL backend, sample rate, device period and final
underrun/reset counts. `audio.csv` records PCM admission times and queue depth,
so sample-production timing can be compared with sound-device consumption.
For a backend comparison, prefix the command with `SDL_AUDIODRIVER=pulseaudio`.
These environment variables affect only that run.

## Why this baseline

[Valve's runtime documentation](https://github.com/ValveSoftware/steam-runtime)
recommends building in an isolated userspace to avoid development-machine library
dependencies. An official Steam Runtime SDK is useful when distributing for a
specific Steam runtime. This repository's bundled DXC shader compiler requires
glibc 2.34, while Sniper is based on glibc 2.31, so it cannot run there unchanged.
Debian 12 provides glibc 2.36, Python 3.11 and OpenSSL 3 together
([Debian release notes](https://www.debian.org/releases/bookworm/amd64/release-notes/ch-whats-new.en.html)).
The packaging audit enforces that baseline across the executable and its bundled
dependencies. A Deck with older glibc needs a different build baseline or a
matching Steam runtime; copying the host's libc into SteamOS is unnecessary.
