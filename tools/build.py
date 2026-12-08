#!/usr/bin/env python3
"""Run a game's CMake workflow in a separate tree for each configuration and target."""
import argparse
from contextlib import contextmanager
import errno
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
EMSCRIPTEN_TOOLCHAIN = Path('cmake/Modules/Platform/Emscripten.cmake')


PARALLEL_RDP_URL = 'https://github.com/Themaister/parallel-rdp.git'
PARALLEL_RDP_REV = '1cecd042b2619bc505c12bfdc713808386f2b54d'
PLUGIN_TOOLCHAIN_KEYS = (
    'CMAKE_TOOLCHAIN_FILE', 'CMAKE_C_COMPILER', 'CMAKE_CXX_COMPILER',
    'CMAKE_C_COMPILER_TARGET', 'CMAKE_CXX_COMPILER_TARGET', 'CMAKE_SYSROOT',
    'CMAKE_OSX_ARCHITECTURES', 'CMAKE_OSX_DEPLOYMENT_TARGET',
    'VCPKG_TARGET_TRIPLET', 'VCPKG_INSTALLED_DIR',
)


def cached_settings(build_dir):
    cache = build_dir / 'CMakeCache.txt'
    if not cache.is_file():
        return {}
    settings = {}
    for line in cache.read_text(errors='replace').splitlines():
        declaration, separator, value = line.partition('=')
        name, typed, _ = declaration.partition(':')
        if separator and typed and not line.startswith(('#', '//')):
            settings[name] = value
    return settings


def cached_toolchain(build_dir):
    value = cached_settings(build_dir).get('CMAKE_TOOLCHAIN_FILE')
    return build_dir / value if value else None


@contextmanager
def plugin_build_lock(build_dir):
    # Source checkout and the shared Ninja tree must not be written by two
    # game builds at once. Closing the file also releases the lock after errors.
    build_dir.mkdir(parents=True, exist_ok=True)
    with (build_dir / '.rdp-plugins.lock').open('a+b') as lock:
        if os.name == 'nt':
            import msvcrt
            lock.seek(0)
            while True:
                try:
                    msvcrt.locking(lock.fileno(), msvcrt.LK_NBLCK, 1)
                    break
                except OSError as error:
                    if error.errno != errno.EACCES:
                        raise
                    time.sleep(0.25)
        else:
            import fcntl
            fcntl.flock(lock.fileno(), fcntl.LOCK_EX)
        yield


def run_checked(cmd, *, env):
    subprocess.run(cmd, cwd=ROOT, env=env, check=True)


def parallel_rdp_source(build, override, env):
    if override:
        source = Path(override).expanduser().resolve()
        if not (source / 'Granite' / 'vulkan').is_dir():
            raise ValueError(f'{source} is not a recursive paraLLEl-RDP checkout')
        return source

    source = build / 'deps' / ('parallel-rdp-' + PARALLEL_RDP_REV[:8])
    if not source.exists():
        source.parent.mkdir(parents=True, exist_ok=True)
        print(f'Fetching pinned paraLLEl-RDP {PARALLEL_RDP_REV[:8]}', flush=True)
        # Publish only complete checkouts, so an interrupted fetch can be retried.
        with tempfile.TemporaryDirectory(prefix='parallel-rdp-', dir=source.parent) as scratch:
            checkout = Path(scratch) / 'src'
            run_checked(['git', 'init', '-q', str(checkout)], env=env)
            git = ['git', '-C', str(checkout)]
            run_checked(git + ['remote', 'add', 'origin', PARALLEL_RDP_URL], env=env)
            run_checked(git + ['fetch', '--depth', '1', 'origin', PARALLEL_RDP_REV], env=env)
            run_checked(git + ['checkout', '--detach', 'FETCH_HEAD'], env=env)
            run_checked(git + ['submodule', 'update', '--init', '--recursive', '--depth', '1', '--jobs', '4'], env=env)
            checkout.rename(source)
    if not (source / 'Granite' / 'vulkan').is_dir():
        raise ValueError(f'{source} is incomplete; move it aside and rerun the build')
    return source


def install_rdp_component(game_dir, source, name, option, target, env):
    cache = cached_settings(game_dir)
    toolchain = [f'-D{key}={cache[key]}' for key in PLUGIN_TOOLCHAIN_KEYS if cache.get(key)]
    key = hashlib.sha256(json.dumps([str(source), toolchain]).encode()).hexdigest()[:12]
    plugins = ROOT / 'build' / 'rdp-plugins' / (key if name == 'parallel-rdp' else f'{name}-{key}')
    plugin_env = dict(env, CMAKE_BUILD_TYPE='Release')
    plugin_env.pop('V64_BUILD_SUFFIX', None)
    plugin_env.pop('DESTDIR', None)
    plugin_env.setdefault('CMAKE_BUILD_PARALLEL_LEVEL', '8')
    if not (plugins / 'build.ninja').is_file():
        run_checked(['cmake', '-S', str(ROOT), '-B', str(plugins), '-G', 'Ninja',
                     '-DCMAKE_BUILD_TYPE=Release', '-DRECOMP_GAME=none', '-DRECOMP_BUILD_GRAPHICS=ON',
                     '-DRECOMP_BUILD_AUDIO=OFF', '-DRECOMP_GLES2_CHEATS=OFF',
                     f'-DRECOMP_BUILD_{option}=ON', f'-DRECOMP_{option}_SOURCE_DIR={source}',
                     *toolchain], env=plugin_env)
    run_checked(['cmake', '--build', str(plugins), '--target', target], env=plugin_env)
    run_checked(['cmake', '--install', str(plugins), '--component', name,
                 '--prefix', str(game_dir / 'bin')], env=plugin_env)


def install_desktop_plugins(game_dir, args, env):
    # GLES is built alongside the game. The other backends use the public ABI;
    # share their independent Release builds across compatible native games.
    build = ROOT / 'build'
    rt64 = None
    if not args.without_rt64:
        rt64 = args.rt64_source or env.get('RECOMP_RT64_SOURCE_DIR')
        if not rt64:
            for candidate in (ROOT / 'third_party' / 'rt64', ROOT.parent / 'rt64-v64'):
                header = candidate / 'src' / 'hle' / 'rt64_application.h'
                if header.is_file() and 'processRecompiledRDP' in header.read_text(errors='replace'):
                    rt64 = candidate
                    break
    if args.without_parallel_rdp and not rt64:
        return
    with plugin_build_lock(build):
        if not args.without_parallel_rdp:
            source = parallel_rdp_source(build, args.parallel_rdp_source or env.get('RECOMP_PARALLEL_RDP_SOURCE_DIR'), env)
            install_rdp_component(game_dir, source, 'parallel-rdp', 'PARALLEL_RDP', 'recomp_rdp_parallel_module', env)
        if rt64:
            install_rdp_component(game_dir, Path(rt64).expanduser().resolve(),
                                  'rt64', 'RT64', 'recomp_rdp_rt64_module', env)


def wasm_toolchain(game, mode, env):
    build = ROOT / 'build'
    selected = build / f'{game}-wasm-{mode.lower()}'
    cached = cached_toolchain(selected)
    if (selected / 'CMakeCache.txt').is_file() and (not cached or cached.name != EMSCRIPTEN_TOOLCHAIN.name):
        raise ValueError(f'{selected} has a CMake cache without an Emscripten toolchain. '
                         'Move that build directory aside to configure a fresh Wasm build.')
    if cached is not None:
        if cached.is_file():
            return cached
        raise ValueError(f'{selected} references a missing toolchain at {cached}. '
                         'Restore that SDK or move the build directory aside to configure a fresh one.')

    candidates = []
    if env.get('CMAKE_TOOLCHAIN_FILE'):
        candidates.append(ROOT / env['CMAKE_TOOLCHAIN_FILE'])
    if env.get('EMSDK'):
        candidates.append(Path(env['EMSDK']) / 'upstream/emscripten' / EMSCRIPTEN_TOOLCHAIN)
    other_mode = 'release' if mode == 'Debug' else 'debug'
    candidates.append(cached_toolchain(build / f'{game}-wasm-{other_mode}'))
    compiler = shutil.which('emcc', path=env.get('PATH'))
    if compiler:
        candidates.append(Path(compiler).resolve().parent / EMSCRIPTEN_TOOLCHAIN)
    for sdk in (build / 'emsdk', ROOT / 'local/emsdk', ROOT / 'emsdk'):
        candidates.append(sdk / 'upstream/emscripten' / EMSCRIPTEN_TOOLCHAIN)
    for path in candidates:
        if path and path.name == EMSCRIPTEN_TOOLCHAIN.name and path.is_file():
            return path

    # Packaged compiler launchers can live outside the Emscripten installation.
    config = shutil.which('em-config', path=env.get('PATH'))
    if config:
        result = subprocess.run([config, 'EMSCRIPTEN_ROOT'], capture_output=True, text=True, env=env)
        if result.returncode == 0 and result.stdout.strip():
            path = Path(result.stdout.strip()) / EMSCRIPTEN_TOOLCHAIN
            if path.is_file():
                return path
    raise ValueError('no Emscripten toolchain found for --wasm. Install the Emscripten SDK '
                     'and source its emsdk_env.sh (emsdk_env.bat on Windows), '
                     'set EMSDK to its directory, or put the installed emcc on PATH.')


def main():
    presets = json.loads((ROOT / 'CMakePresets.json').read_text())
    parser = argparse.ArgumentParser(description=__doc__, epilog='Default: desktop Release with GLES, software and paraLLEl-RDP. Browser builds require Emscripten.')
    parser.add_argument('game', choices=[p['name'] for p in presets['workflowPresets']])
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument('--debug', dest='mode', action='store_const', const='Debug', help='build with diagnostics')
    mode.add_argument('--release', dest='mode', action='store_const', const='Release', help='build the optimized configuration')
    target = parser.add_mutually_exclusive_group()
    target.add_argument('--desktop', '--gles', dest='target', action='store_const', const='desktop',
                        help='build desktop with RDP plugins (--gles is a compatibility alias)')
    target.add_argument('--wasm', dest='target', action='store_const', const='wasm',
                        help='build browser WebAssembly with built-in WebGL 2')
    parser.add_argument('--upx', action='store_true',
                        help='pack a copy of the desktop executable into bin/packed with UPX')
    parallel = parser.add_mutually_exclusive_group()
    parallel.add_argument('--without-parallel-rdp', action='store_true', help='skip the Vulkan plugin (offline build)')
    parallel.add_argument('--parallel-rdp-source', metavar='DIR', help='reuse a recursive paraLLEl-RDP checkout')
    rt64 = parser.add_mutually_exclusive_group()
    rt64.add_argument('--rt64-source', metavar='DIR', help='also build and install RT64 from the patched fork')
    rt64.add_argument('--without-rt64', action='store_true', help='skip RT64 even when a patched checkout is available')
    parser.set_defaults(mode='Release', target='desktop')
    args = parser.parse_args()
    variant = ('wasm-' if args.target == 'wasm' else '') + args.mode.lower()
    game_dir = ROOT / 'build' / f'{args.game}-{variant}'
    env = dict(os.environ, V64_BUILD_SUFFIX='-' + variant, CMAKE_BUILD_TYPE=args.mode)
    if args.target == 'wasm':
        if args.upx:
            parser.error('--upx is only supported for desktop builds')
        if args.rt64_source:
            parser.error('--rt64-source is only supported for desktop builds')
        try:
            toolchain = wasm_toolchain(args.game, args.mode, env)
        except ValueError as error:
            parser.error(str(error))
        env['CMAKE_TOOLCHAIN_FILE'] = str(toolchain.resolve())
    print(f'{args.game} {args.mode} ({args.target}) -> build/{args.game}-{variant}', flush=True)
    try:
        run_checked(['cmake', '--workflow', '--preset', args.game], env=env)
        if args.target == 'desktop':
            try:
                install_desktop_plugins(game_dir, args, env)
            except (OSError, ValueError, subprocess.CalledProcessError) as error:
                print(f'RDP plugin installation failed: {error}\n'
                      'See docs/rdp-plugins.md for source and build options.', file=sys.stderr)
                return 1
        if args.upx:
            run_checked(['cmake', '--build', str(game_dir), '--target', 'pack'], env=env)
    except subprocess.CalledProcessError as error:
        return error.returncode
    except OSError as error:
        parser.error(str(error))
    return 0


if __name__ == '__main__':
    sys.exit(main())
