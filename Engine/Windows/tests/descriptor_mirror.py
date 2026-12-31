#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""vkd3d-proton's descriptor mirror: what the CPU wrote before a submission is what the card reads.

usage: descriptor_mirror.py --tree VKD3D_SOURCE --cross CROSS_FILE --work DIR -- WINE [ARGS...]
The tree is vkd3d-proton with Ready's patches applied (source.json). Runs descriptor_mirror.c under the given
Wine. No GPU is used; with Ready's engine set READY_WINE_GPU=0 and READY_WINE_SCREEN=off.
"""
import argparse, subprocess
from pathlib import Path

HERE = Path(__file__).resolve().parent


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--tree', type=Path, required=True)
    parser.add_argument('--cross', type=Path, required=True)
    parser.add_argument('--work', type=Path, required=True)
    parser.add_argument('wine', nargs='+')
    args = parser.parse_args()
    tree, work = args.tree.resolve(), args.work.resolve()
    if work.exists():
        raise SystemExit(f'{work} exists: name a new directory')
    build = work / 'build'
    # The generated headers and the common helpers come from the library's own build.
    subprocess.run(['meson', 'setup', '--cross-file', str(args.cross), '--buildtype', 'release', '-Denable_tests=false',
                    '-Denable_extras=false', str(build), str(tree)], check=True, stdout=subprocess.DEVNULL)
    subprocess.run(['ninja', '-C', str(build)], check=True, stdout=subprocess.DEVNULL)
    clang = next(line.split("'")[1] for line in args.cross.read_text().splitlines() if line.startswith('c ='))
    include = [build / 'libs/vkd3d/libvkd3d-proton.a.p', build / 'libs/vkd3d', tree / 'libs/vkd3d', tree / 'include/private',
               build / 'include', tree / 'include', tree / 'khronos/Vulkan-Headers/include', tree / 'khronos/SPIRV-Headers/include',
               build / 'libs/vkd3d-common/libvkd3d_common.a.p', build]
    program = work / 'mirror.exe'
    # A copy: next to this script the test would include itself, the library's file has the same name.
    test = work / 'test.c'
    test.write_text((HERE / 'descriptor_mirror.c').read_text())
    subprocess.run([clang, *[f'-I{path}' for path in include], '-std=c11', '-O2', '-D_GNU_SOURCE', '-D_WIN32_WINNT=0x600',
                    '-DVKD3D_NO_TRACE_MESSAGES', '-msse', '-msse2', '-Wno-unused-function', '-static', '-o', str(program), str(test),
                    str(build / 'libs/vkd3d-common/libvkd3d_common.a'), '-lpathcch', '-lversion'], check=True)
    raise SystemExit(subprocess.run([*args.wine, str(program)], stdin=subprocess.DEVNULL, timeout=300).returncode)


if __name__ == '__main__':
    main()
