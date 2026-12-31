#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Build FEX's Wine modules from source: libarm64ecfex.dll (x86-64 games, ARM64EC) and
libwow64fex.dll (32-bit x86, WoW64), with the llvm-mingw toolchain that Engine/Wine uses.

usage: build.py --work DIR --mingw DIR --output DIR [--jobs N]
  --mingw   llvm-mingw root (Engine/Wine keeps it in its work directory)
  --output  receives aarch64-windows/{libarm64ecfex,libwow64fex}.dll for Wine's lib/wine, and
            aarch64-unix/{libarm64ecfex,libwow64fex}.so: their Unix libraries for macOS (hardware TSO
            through thread_set_x86_64_compat, see patches/), plus libreadyfexjit1.so for ARM64EC
"""
import argparse, hashlib, json, os, shutil, subprocess
from pathlib import Path

HERE = Path(__file__).resolve().parent
TARGETS = {'arm64ec-w64-mingw32': 'libarm64ecfex.dll', 'aarch64-w64-mingw32': 'libwow64fex.dll'}


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--work', type=Path, required=True)
    parser.add_argument('--mingw', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--jobs', type=int, default=os.cpu_count())
    args = parser.parse_args()
    entry = json.loads((HERE / 'source.json').read_text())['fex']
    work = args.work.resolve()
    tree = work / 'fex'
    if not (tree / '.ready-fetched').exists():
        if tree.exists():
            shutil.rmtree(tree)
        tree.mkdir(parents=True)
        git = ['git', '-C', str(tree)]
        subprocess.run(git + ['init', '--quiet'], check=True)
        subprocess.run(git + ['fetch', '--quiet', '--depth', '1', entry['git'], entry['commit']], check=True)
        subprocess.run(git + ['checkout', '--quiet', 'FETCH_HEAD'], check=True)
        subprocess.run(git + ['submodule', 'update', '--quiet', '--init', '--depth', '1', '--', *entry['submodules']], check=True)
        (tree / '.ready-fetched').write_text('ok\n')
    # Re-apply when a patch changes, even when the file name stays the same.
    stamp = tree / '.ready-patched'
    applied = ''.join(f'{patch} {hashlib.sha256((HERE / patch).read_bytes()).hexdigest()}\n'
                      for patch in entry.get('patches', []))
    if not stamp.exists() or stamp.read_text() != applied:
        subprocess.run(['git', '-C', str(tree), 'checkout', '--quiet', '--', '.'], check=True)
        for patch in entry.get('patches', []):
            subprocess.run(['git', '-C', str(tree), 'apply', str(HERE / patch)], check=True)
        stamp.write_text(applied)
    for subdir, name in [('FEXCore/include/FEXCore/Utils', 'ReadyCodeBuffer.h'),
                         ('Source/Windows/Common', 'ReadyFexJitBridge.inc')]:
        target = tree / subdir / name
        data = (HERE / name).read_bytes()
        if not target.is_file() or target.read_bytes() != data:
            target.write_bytes(data)
    env = dict(os.environ, PATH=f'{args.mingw.resolve() / "bin"}{os.pathsep}{os.environ["PATH"]}')
    destination = args.output.resolve() / 'aarch64-windows'
    destination.mkdir(parents=True, exist_ok=True)
    for triple, dll in TARGETS.items():
        build = work / f'build-{triple.split("-")[0]}'
        if not (build / 'build.ninja').exists():
            subprocess.run(['cmake', '-S', str(tree), '-B', str(build), '-G', 'Ninja', '-DCMAKE_BUILD_TYPE=Release',
                            f'-DCMAKE_TOOLCHAIN_FILE={tree / "Data/CMake/toolchain_mingw.cmake"}', f'-DMINGW_TRIPLE={triple}',
                            '-DENABLE_LTO=False', '-DBUILD_TESTING=False', '-DENABLE_ASSERTIONS=False', '-DENABLE_CCACHE=OFF',
                            '-DTUNE_CPU=none', '-DTUNE_ARCH=generic'],
                           check=True, env=env)
        subprocess.run(['ninja', '-C', str(build), f'-j{args.jobs}', f'Bin/{dll}'], check=True, env=env)
        shutil.copy2(build / 'Bin' / dll, destination / dll)
    # The Unix side of both modules: one macOS library, under each module's name.
    unix = args.output.resolve() / 'aarch64-unix'
    unix.mkdir(parents=True, exist_ok=True)
    source = tree / 'Source/Windows/UnixLib/FEXUnixLib.cpp'
    library = unix / 'libarm64ecfex.so'
    subprocess.run(['xcrun', 'clang++', '-std=c++20', '-O2', '-arch', 'arm64', '-mmacosx-version-min=14.0', '-dynamiclib',
                    '-Wall', '-o', str(library), str(source)], check=True)
    shutil.copy2(library, unix / 'libwow64fex.so')
    # Keep the optional bridge separate from FEX's existing Unix call table.
    subprocess.run(['xcrun', 'clang++', '-std=c++20', '-O2', '-arch', 'arm64', '-mmacosx-version-min=14.0',
                    '-dynamiclib', '-install_name', '@rpath/libreadyfexjit1.so', '-fvisibility=hidden',
                    '-Wall', '-Wextra', '-Werror',
                    '-o', str(unix / 'libreadyfexjit1.so'), str(HERE / 'ReadyFexJitHost.cpp')], check=True)
    print(f'fex: {destination} {unix}')


if __name__ == '__main__':
    main()
