# Harbor Run 64

An NTSC homebrew cartridge set in the Liberty City map from the 1997 GTA 24-bit DOS demo. Walk past pedestrians and high-rises, ride a five-stop bus or take the marked car six blocks south to complete the delivery. The standalone HarborRun64 project builds the ROM from the demo. The desktop executable consumes that ROM.

## Build and play

Start with `build/harbor-run-64.z64` from a separate HarborRun64 checkout. The verified image is 4,194,304 bytes with SHA-1 `42d0cd9107575253d7a74223b680fcdb864a2598`.

If upgrading an existing installation, move the previous `local/harbor-run-64.z64` aside first. The importer preserves any file already there.

```sh
.venv/bin/python tools/import_rom.py --profile games/harbor-run-64/profile.toml --rom ../HarborRun64/build/harbor-run-64.z64
.venv/bin/python tools/build.py harbor-run-64 --release --without-rt64 --without-parallel-rdp
./build/harbor-run-64-release/bin/harbor-run-64
```

Use the stick or arrow keys to walk and steer. A runs on foot or accelerates in the car. B (keyboard X) enters or leaves the marked car. At a blue bus sign, press B when the bus is waiting to board. Press B while riding to get off at the current or next stop. The first stop is East Avenue, northeast of the player on the east pavement. Z brakes or reverses the car. Start (keyboard S) pauses, resumes or replays a finished job.

## Cartridge and runtime

The profile maps resident MIPS code at `0x80000400` using the cartridge link map. The initial load size comes from the IPL3 header. The city simulation, building renderer, Joybus controller polling and vehicle physics execute from translated MIPS. The renderer caches original wall textures from a separate bank at ROM offset `0x300000`. Two whole-function fingerprints bind the CP0 Status write and the VI/AI handoff. The latter submits the cartridge's 640×480 RGBA16 buffer and 400 stereo sample frames to the shared runtime. The game and synthetic thread fit in 4 MiB RDRAM. The cartridge selects point sampling for its CPU-drawn image.

Linux Debug replayed the delivery through frame 180 and recorded 72,000 stereo PCM frames at 24,004 Hz. Debug and Release also replayed boarding at East Avenue, requesting North Stop while moving and returning to the pavement at North Stop. After building with `--debug`, these commands replay both trips.

```sh
./build/harbor-run-64-debug/bin/harbor-run-64 --frames 180 --input games/harbor-run-64/delivery.txt --capture-every 30 --wav build/harbor-run-64-debug/delivery.wav
./build/harbor-run-64-debug/bin/harbor-run-64 --frames 720 --input games/harbor-run-64/bus.txt --capture-every 60
```

The cartridge uses the original demo artwork, map heights, lane directions and vehicle data. The delivery objective, bus service, traffic and pedestrian behavior were written for the cartridge. [Original demo](https://classicdosgames.com/game/Grand_Theft_Auto.html) · [OpenGTA reconstruction](https://github.com/emdzej/opengta)
