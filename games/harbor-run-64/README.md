# Harbor Run 64

An NTSC homebrew cartridge set in the Liberty City map from the 1997 GTA 24-bit DOS demo. Walk to the marked car, enter it, drive six blocks south and exit at the drop. The standalone HarborRun64 project builds the ROM from the demo. The desktop executable consumes that ROM.

## Build and play

Start with `build/harbor-run-64.z64` from a separate HarborRun64 checkout. The verified image is 2,097,152 bytes with SHA-1 `19869855f69750ead410934c32dafd26cf9df549`.

```sh
.venv/bin/python tools/import_rom.py --profile games/harbor-run-64/profile.toml --rom ../HarborRun64/build/harbor-run-64.z64
.venv/bin/python tools/build.py harbor-run-64 --release --without-rt64 --without-parallel-rdp
./build/harbor-run-64-release/bin/harbor-run-64
```

Use the stick or arrow keys to walk and steer. A runs on foot or accelerates in the car. B (keyboard X) enters or leaves the car. Z brakes or reverses. Start (keyboard S) pauses, resumes or replays a finished job.

## Cartridge and runtime

The profile maps the resident MIPS code at `0x80000400` using the cartridge link map. The initial load size comes from the IPL3 header. Ten functions translate directly, including the game loop, Joybus controller polling, drawing, mixing and three vehicle physics routines adapted from OpenGTA. Two whole-function fingerprints bind the CP0 Status write and the VI/AI handoff. The latter submits the cartridge's 320×240 RGBA16 buffer and 400 stereo sample frames to the shared runtime. The synthetic guest thread and stack fit above the cartridge's buffers in 4 MiB RDRAM.

Linux Debug replayed the delivery through frame 180 and recorded 72,000 stereo PCM frames at 24,004 Hz. A 300-frame Linux Release desktop replay reached **Delivery Complete** with keyboard input. After building with `--debug`, this command repeats the deterministic replay.

```sh
./build/harbor-run-64-debug/bin/harbor-run-64 --frames 180 --input games/harbor-run-64/delivery.txt --capture-every 30 --wav build/harbor-run-64-debug/delivery.wav
```

The cartridge includes one original delivery objective. The original DOS missions, city traffic and police are outside this build. [Original demo](https://classicdosgames.com/game/Grand_Theft_Auto.html) · [OpenGTA reconstruction](https://github.com/emdzej/opengta)
