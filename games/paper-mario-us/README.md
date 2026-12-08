# Paper Mario (US revision 0)

The opening is playable in Peach's Castle. Create or select a file, follow
Mario and Luigi through Toad Town, and advance Luigi's dialogue in the entrance
hall to take control. Use the arrow keys to move, **A** to jump or confirm, and
**S** for Start. Press **A** beside a guest with a speech bubble to talk.
Battles and progression beyond the entrance hall are unverified.

From the repository root, import the US cartridge dump (40 MiB, normalized
SHA-1 `3837f44cda784b466c9a2d99df70d77c322b97a0`), then build and launch.

```sh
.venv/bin/python tools/import_rom.py --profile games/paper-mario-us/profile.toml --rom "/path/to/Paper Mario.z64"
.venv/bin/python tools/build.py paper-mario-us --release --without-parallel-rdp --without-rt64
build/paper-mario-us-release/bin/paper-mario-us
```

The Debug build can replay the opening with frame-timed controller input
and a separate FlashRAM save.

```sh
.venv/bin/python tools/build.py paper-mario-us --debug --without-parallel-rdp --without-rt64
build/paper-mario-us-debug/bin/paper-mario-us --frames 8280 \
  --save build/paper-mario-us-debug/opening.flash --input games/paper-mario-us/opening.txt \
  --capture-every 60 --wav build/paper-mario-us-debug/opening-gameplay.wav
```

The replay creates a file in an empty first slot or loads the existing opening
file. In the entrance hall it advances Luigi's dialogue, jumps, pauses,
walks right, returns left and presses A. In the fresh-file Debug replay,
this opens a conversation with Toad.

Linux Debug completed 8,280 presentations from an empty save and recorded
stereo PCM at 32,006 Hz. Linux Release completed 8,400 presentations after
reloading an existing save. Desktop captures show Mario moving in both
directions. Both builds used GLES3 and loaded zero live repair modules.

The profile maps IPL3's adjusted entry at `0x80025c00`, the resident game,
and cartridge-DMA overlays. CPU dispatch enables each overlay when its ROM
bytes have arrived in RDRAM. Effects execute through TLB-mapped RDRAM, while
the speech and inspection prompts share one overlay slot. The profile
fingerprints the original PosLight graphics and n_aspMain audio microcodes.
The checked entry inventory
records the ROM bytes and pointer sources for indirect calls.

The US map and callback definitions were consulted at pmret/papermario revision
`222af07f2ce4250c1eb70f751fefe8a8476fae96`. The build uses the local cartridge
and the repository generator. [US segment map](https://github.com/pmret/papermario/blob/222af07f2ce4250c1eb70f751fefe8a8476fae96/ver/us/splat.yaml) · [Game mode callbacks](https://github.com/pmret/papermario/blob/222af07f2ce4250c1eb70f751fefe8a8476fae96/src/game_modes.c)
