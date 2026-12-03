#!/usr/bin/env python3
"""Bundle dependencies from the build userspace and enforce its glibc ceiling."""

import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess
import tarfile


# Core ABI libraries also serve the host's dynamically loaded graphics drivers.
# Keep its C++ runtime and window-system libraries: older bundled copies can
# prevent a newer Mesa driver from loading.
SYSTEM_LIBRARY = re.compile(
    r"^(?:ld-linux.*|lib(?:c|m|pthread|dl|rt|resolv|util|anl|stdc\+\+|gcc_s)\.so.*|"
    r"lib(?:GL.*|EGL.*|GLES.*|OpenGL|GLX.*|vulkan|drm.*|gbm|"
    r"wayland-.*|xcb.*|X.*|xkbcommon.*)\.so.*)$"
)
GLIBC_VERSION = re.compile(r"\bGLIBC_(\d+(?:\.\d+)+)\b")
CXX_VERSION = re.compile(r"\bGLIBCXX_(\d+(?:\.\d+)+)\b")
ROOT = Path(__file__).resolve().parents[2]
LAUNCH_DEFAULTS = {
    "banjo-kazooie-us": {"RECOMP_BANJO_MOUSE": "0"},
    "doom64-us": {"RECOMP_DOOM64_MOUSE": "0"},
    "mm-us": {"RECOMP_MM_MOUSE": "0"},
    "sm64-us": {"RECOMP_SM64_MOUSE": "0"},
    "turok2-us": {"RECOMP_TUROK_MOUSE": "0"},
    "turok3-us": {"RECOMP_TUROK_MOUSE": "0"},
    "oot-us-v12": {"RECOMP_OOT_MOUSE": "0", "RECOMP_OOT_GAMEPAD_CAMERA": "1", "RECOMP_RT64_FILL_SCREEN": "1"},
    "goldeneye-us": {"RECOMP_GOLDENEYE_MOUSE": "0", "RECOMP_GOLDENEYE_GAMEPAD": "1", "RECOMP_RT64_FULLSCREEN": "1"},
    "duke-us": {"RECOMP_DUKE_MOUSE": "0", "RECOMP_DUKE_GAMEPAD": "1"},
    "turok-us-v12": {"RECOMP_TUROK_MOUSE": "0", "RECOMP_TUROK_GAMEPAD": "1"},
    "quake-us": {"RECOMP_QUAKE_MOUSE": "0", "RECOMP_QUAKE_GAMEPAD": "1"},
    "quake2-us": {"RECOMP_QUAKE2_MOUSE": "0", "RECOMP_QUAKE2_GAMEPAD": "1"},
    "rayman2-us": {"RECOMP_RAYMAN2_MOUSE": "0"},
    "hexen-us": {"RECOMP_HEXEN_MOUSE": "0"},
    "nightmare-us": {"RECOMP_NIGHTMARE_MOUSE": "0"},
}


def output(*args):
    return subprocess.check_output(args, text=True, env={**os.environ, "LC_ALL": "C"})


def glibc_requirement(path):
    versions = GLIBC_VERSION.findall(output("readelf", "--version-info", str(path)))
    return max((tuple(map(int, version.split("."))) for version in versions), default=(0,))


def package(game, build):
    cache = (build / "CMakeCache.txt").read_text()
    embedded_rom = bool(re.search(r"^RECOMP_EMBED_ROM:BOOL=(?:ON|TRUE|1|YES|Y)$", cache, re.M | re.I))
    defaults = (build / "generated" / game / "game_defaults.h").read_text()
    paths = dict(re.findall(r'^#define RECOMP_DEFAULT_(ROM|SAVE) "([^"]+)"', defaults, re.M))
    rom = Path(paths["ROM"]).relative_to("/src/local")
    save = Path(paths["SAVE"]).relative_to("/src/local")
    destination = build / "package"
    # Preserve an existing package, including any user-added ROMs or saves.
    if destination.exists():
        raise SystemExit(f"Move {destination} aside before packaging again; it may contain saves.")
    destination.mkdir(parents=True)
    libraries = destination / "lib"
    libraries.mkdir()
    executable = destination / game
    shutil.copy2(build / "bin" / game, executable)
    dependencies = output("ldd", str(executable))
    if "not found" in dependencies:
        raise SystemExit(f"Unresolved build dependencies:\n{dependencies}")
    manifest = []
    for line in dependencies.splitlines():
        match = re.match(r"\s*(\S+) => (/\S+) \(", line)
        if not match:
            continue
        name, source = match.groups()
        if SYSTEM_LIBRARY.fullmatch(name):
            manifest.append(f"system\t{name}\n")
            continue
        shutil.copy2(source, libraries / name)
        manifest.append(f"bundled\t{name}\t{source}\n")

    report = []
    for path in [executable, *sorted(libraries.iterdir())]:
        version = glibc_requirement(path)
        if version > (2, 36):
            raise SystemExit(f"{path.name} needs glibc {version}, newer than the 2.36 target")
        cxx = max((tuple(map(int, item.split("."))) for item in CXX_VERSION.findall(
            output("readelf", "--version-info", str(path)))), default=(0,))
        if cxx > (3, 4, 30):
            raise SystemExit(f"{path.name} needs GLIBCXX {cxx}, newer than the GCC 12 target")
        report.append(f"{path.name}\tGLIBC_{'.'.join(map(str, version))}"
                      f"\tGLIBCXX_{'.'.join(map(str, cxx))}\n")
    (destination / "DEPENDENCIES.txt").write_text("".join(sorted(manifest)))
    (destination / "GLIBC-REQUIREMENTS.txt").write_text("".join(report))
    (destination / "local").mkdir()
    launcher = destination / "launch.sh"
    # Desktop mouse adapters can replace gameplay pad input. Deck launches use
    # native controls, with dedicated camera/aim modes where supported.
    launch_defaults = "".join(
        f'export {name}="${{{name}-{value}}}"\n'
        for name, value in LAUNCH_DEFAULTS.get(game, {}).items()
    )
    rom_argument = "" if embedded_rom else f' --rom "$here/local/{rom}"'
    data_argument = f' --data "$here/local/data/{game}"'
    driver = 'GLES 3.0'
    launcher.write_text(f'''#!/usr/bin/env bash
set -euo pipefail
here=$(cd -- "$(dirname -- "${{BASH_SOURCE[0]}}")" && pwd)
export LD_LIBRARY_PATH="$here/lib${{LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}}"
export SDL_VIDEODRIVER=x11
export RECOMP_LIVE_PATCH_DIR="${{RECOMP_LIVE_PATCH_DIR-off}}"
{launch_defaults}cd -- "$here"
exec "$here/{game}"{rom_argument}{data_argument} \\
    --save "$here/local/{save}" \\
    --crash-dir "$here/local/crashes/{game}" "$@"
''')
    launcher.chmod(0o755)
    shutil.copy2(ROOT / "tools/steamdeck/install-controls.sh", destination)
    (destination / "install-controls.sh").chmod(0o755)
    shutil.copytree(ROOT / "tools/steamdeck/steam-input", destination / "steam-input")
    shutil.copy2(ROOT / "LICENSE", destination)
    shutil.copy2(ROOT / "THIRD_PARTY_NOTICES.md", destination)
    shutil.copytree(ROOT / "licenses", destination / "licenses")
    shutil.copytree(build / "bin/licenses", destination / "licenses", dirs_exist_ok=True)
    # Library copyright files ship with Debian's packages.
    for notice in sorted(Path("/usr/share/doc").glob("*/copyright")):
        target = destination / "library-notices" / notice.parent.name
        target.mkdir(parents=True, exist_ok=True)
        shutil.copy2(notice, target / "copyright")
    controls = (
        "Left stick = movement/menu navigation; right stick = third-person camera.\n"
        "D-pad = C-buttons, including ocarina notes; A/X = N64 A/B.\n"
        "Left trigger = Z; right trigger = R; Menu = Start.\n"
        "RECOMP_OOT_GAMEPAD_CAMERA=0 restores the original N64 gamepad layout.\n"
    ) if game == "oot-us-v12" else (
        "Left stick = movement/strafe; right stick = look/aim.\n"
        "LT = fire; RT/RB = aim; A = change weapon; X = use/reload; Menu = watch.\n"
        "RECOMP_GOLDENEYE_GAMEPAD=0 restores the saved N64 control style.\n"
    ) if game == "goldeneye-us" else (
        "Left stick = proportional walking/strafe; right stick = turn/look.\n"
        "Buttons retain the game's selected N64 bindings; Menu = Start.\n"
        "RECOMP_DUKE_GAMEPAD=0 restores the original N64 stick assignment.\n"
    ) if game == "duke-us" else (
        "Left stick = proportional walk/strafe; right stick = turn/look.\n"
        "D-pad = C-buttons in single-player gameplay. Menus retain the original controls.\n"
        "RECOMP_QUAKE_GAMEPAD=0 restores the original gamepad layout.\n"
    ) if game == "quake-us" else (
        "A/X = N64 A/B; left trigger = Z; right trigger = R; right stick = C-buttons.\n"
        "Menu = Start; D-pad = N64 D-pad.\n"
    )
    (destination / "README.txt").write_text(
        ("Private build: ROM content is embedded. Run ./launch.sh; no external ROM is needed.\n"
         if embedded_rom else f"No ROM is included. Supply your own verified ROM at local/{rom}, then run ./launch.sh.\n") +
        "Keep the entire directory together. local/ holds private saves and caches.\n"
        "Requires x86_64 Linux with glibc 2.36+, GCC 12+ runtime (GLIBCXX_3.4.30),\n"
        f"X11/Xwayland and a {driver} driver.\n"
        "For Steam Deck, add launch.sh as a non-Steam game with compatibility tools disabled.\n"
        "Native analog input: select the Gamepad template in Steam Input.\n"
        "For the v64recomp - N64 template, run ./install-controls.sh and restart Steam.\n"
        "Then select Controller settings > current layout > Templates > v64recomp - N64.\n"
        f"{controls}"
        "See steam-input/README.md for all controls.\n"
        "Keyboard remains available: arrows = stick, A/X/Z = N64 A/B/Z, Escape = exit.\n"
        "The GLIBC-REQUIREMENTS.txt file records every bundled ELF's requirement.\n"
        "CPU profiling: ./launch.sh --profile deck-profile --profile-delay 20 --profile-seconds 30\n"
        "Use a new directory name for each capture. The game keeps running after capture.\n"
        "Read deck-profile/hotspots.txt, thread-hotspots.txt and stacks.folded.\n"
        "Profiling needs no Python, perf installation or sudo; CPU stacks use frame pointers.\n"
        "Existing saves are excluded. Hardware gameplay is not validated by packaging.\n"
    )
    # Verify loader resolution and startup without opening a window or a ROM.
    subprocess.run([str(launcher), "--help"], check=True)
    package_name = f"{game}-steamdeck" + ("-embedded" if embedded_rom else "")
    archive = build / f"{package_name}.tar.gz"
    with tarfile.open(archive, "w:gz") as tar:
        tar.add(destination, arcname=package_name)
    print(f"Steam Deck package: {archive}", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--game", required=True)
    parser.add_argument("--build", type=Path, required=True)
    options = parser.parse_args()
    package(options.game, options.build.resolve())
