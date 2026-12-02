# The Legend of Zelda: Majora's Mask (US)

Import the 32 MiB NTSC-U cartridge with game ID `NZSE` and SHA-1 `d6133ace5afaa0882cf214cf88daba39e266c078`. The desktop build uses an 8 MiB Expansion Pak configuration.

```sh
tools/import_rom.py --profile games/mm-us/profile.toml --rom "/path/to/Majora's Mask.z64"
tools/build.py mm-us --release --gles
./build/mm-us-release/bin/mm-us
```

For input replay, frame captures and audio recording, build with `--debug` and run `./build/mm-us-debug/bin/mm-us --help`. Flash saves use `local/saves/mm-us.flash` by default.

To exercise file creation with a fresh save, run the Debug replay from the repository root. Choose an unused save filename.

```sh
./build/mm-us-debug/bin/mm-us --frames 3200 --input games/mm-us/new-file.txt --save build/mm-us-debug/new-file.flash
```

The game loads its main executable and overlays from its DMA table at ROM offset `0x1a500`. Generation checks the decompressed main executable and 617 overlays against their SHA-256 fingerprints. At runtime the original loader performs DMA, Yaz0 decompression and MIPS relocations. The host checks each image before enabling its compiled functions. The entry inventory uses the NTSC-U ELF function starts from [Zelda64RecompSyms](https://github.com/Zelda64Recomp/Zelda64RecompSyms/tree/5815f864c3bc75a582ca9c73496ab455264fdde9), checked against the supplied cartridge. Its symbol file uses the name `mm.us.rev1` for this image.

The compiled graphics RSP executes the game's F3DZEX and S2DEX programs. The audio backend checks the MM NEAD audio program, and JPEG tasks run the ROM’s recompiled decoder. Desktop validation covered the title, file creation and reload, opening cutscene, movement in the first forest, and pause and resume.

## GLES2 renderer

Build and run the desktop Debug configuration:

```sh
python3 tools/build.py mm-us --debug --gles
./build/mm-us-debug/bin/mm-us
```

The ROM profile verifies the original RSP boot program, the F3DZEX2 task text
and data, and the F3DZEX2 and S2DEX2 instruction images used for IMEM loads.
The images come from the pinned ROM and its decompressed `.code`, not from
a separate microcode download. The original boot and the cartridge's
observed restart jump are fingerprinted separately. The JPEG task executes either bootstrap and the ROM’s recompiled JPEG microcode.
Replaying the 75 Ocarina of Time exterior tasks with Majora’s Mask’s program
and descriptor addresses matched cxd4 across all of RDRAM after each task.
Desktop controls and native audio are unchanged.

Native GLES Debug ran the 3,200-frame new-file replay through the title, name
entry, file selection and opening story. Creating a file on a fresh FlashRAM
image exercised five sector erases and 640 page programs through the shared
PI service. A second process reopened the named slot and reached the opening
story with the same 128 KiB save image byte for byte. Release completed a
600-frame startup run. Both browser configurations rendered the title sequence
in Chromium.

## Desktop controls

For widescreen, resize the GLES window to 16:9 and press **F7** in the ordinary
third-person camera. Press F7 again for 4:3. Window ratios above 4:3 through
21:9 show more of the world horizontally at the current vertical zoom. Menus,
dialogue and scripted cameras use 4:3. The HUD shares the expanded framebuffer
and can look wider.

Desktop GLES Debug and Release replays toggled between 4:3 and 16:9 in South
Clock Town. Release also rendered the same scene at 21:9 and returned to 4:3
when the window exceeded that limit. File select and the opening story used 4:3.

WASD moves Link with the N64 analog stick. Hold Shift to walk slowly. Move the mouse to orbit the ordinary third-person camera. Use the left mouse button for the sword, the right mouse button for Z-targeting, Ctrl for the shield, and E or Space for the A action. Q, R and F activate the left, down and right C buttons respectively. Shift+F activates C-Up.

Tab presses Start. In menus, use the arrow keys to move, Enter to confirm and E to go back. Escape releases the mouse and F4 recaptures it. Set `RECOMP_MM_MOUSE=0` for the original desktop keyboard mapping, or adjust `RECOMP_MOUSE_SENSITIVITY` in degrees per mouse count (default `0.08`). A connected controller keeps the original N64 controls.

Keypad + and − change the ordinary gameplay camera’s horizontal field of view in one-degree steps. The minimum restores the original projection, about 75.2° horizontally at 4:3 with a 60° vertical lens. The maximum is 140°. Scripted cameras and menus use their authored views.

The orbit uses the cartridge’s camera collision test to keep the eye on the player’s side of walls. The ordinary world view supplies both the rendered projection and the projection diagonals that MM uses for actor culling. A stationary forest test widened the horizontal view from 75.2° to 109.2° and restored it in Debug and Release.
