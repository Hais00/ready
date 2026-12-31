#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Build a 4 KiB Linux guest module beside the standalone host."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

from build_child import build_child
from build_host import HERE, CORE_SUBMODULES, build_core, git, stage_network


MODULE = 'libReadyLinuxResident.dylib'
SOURCES = ('bridge/ReadyLinuxResident.h', 'bridge/ReadyLinuxResident.inc', 'bridge/ReadyLinuxRun.inc', 'bridge/ReadyLinuxChild.inc',
           'bridge/ReadyStallLog.h', 'bridge/ReadyStallLog.cpp', 'vulkan/ReadyVkCommands.h')
VULKAN_SOURCES = ('bridge/ReadyLinuxResident.h', 'vulkan/ReadyVkCommands.h', 'vulkan/generate.py', 'vulkan/guest.c')
CUDA_SOURCES = ('bridge/ReadyLinuxResident.h', 'bridge/ReadyLinuxCuda.h', 'cuda/guest.c')


def digest(path):
    with path.open('rb') as data:
        return hashlib.file_digest(data, 'sha256').hexdigest()


def thunk_header(directory):
    values = ','.join(map(hex, hashlib.sha256(b'ready-linux-resident:v2').digest()))
    (directory / 'ReadyResidentThunk.h').write_text(
        f'#define READY_RESIDENT_HASH {values}\n#define READY_RESIDENT_ASM "{values}"\n')


def build_vulkan_library(output, zig, sdk):
    from vulkan.generate import generate
    with tempfile.TemporaryDirectory(prefix='.ready-guest-vk-', dir=output) as temp:
        work = Path(temp)
        thunk_header(work)
        generate(sdk, work / 'ReadyVkGuest.inc')
        library = work / 'libvulkan.so.1'
        subprocess.run([zig, 'cc', '-target', 'x86_64-linux-gnu.2.36', '-I', HERE / 'bridge', '-I', work,
                        '-isystem', sdk / 'include', '-O2', '-Wall', '-Wextra', '-Werror',
                        '-Wno-missing-field-initializers', '-shared', '-fPIC', '-Wl,-soname,libvulkan.so.1',
                        HERE / 'vulkan/guest.c', '-o', library], check=True)
        manifest = {'abi': 2, 'target': 'x86_64-linux', 'sha256': digest(library),
                    'sources': {name: digest(HERE / name) for name in VULKAN_SOURCES}}
        (work / 'vulkan.json').write_text(json.dumps(manifest, indent=2) + '\n')
        library.replace(output / library.name)
        (work / 'vulkan.json').replace(output / 'vulkan.json')
        # The CUDA driver API beside it, for the same processes (cuda/guest.c).
        cuda = work / 'libcuda.so.1'
        subprocess.run([zig, 'cc', '-target', 'x86_64-linux-gnu.2.36', '-I', HERE / 'bridge', '-I', work, '-O2', '-Wall', '-Wextra',
                        '-Werror', '-Wno-unused-parameter', '-shared', '-fPIC', '-Wl,-soname,libcuda.so.1',
                        HERE / 'cuda/guest.c', '-o', cuda], check=True)
        manifest = {'abi': 1, 'target': 'x86_64-linux', 'sha256': digest(cuda),
                    'sources': {name: digest(HERE / name) for name in CUDA_SOURCES}}
        (work / 'cuda.json').write_text(json.dumps(manifest, indent=2) + '\n')
        cuda.replace(output / cuda.name)
        (work / 'cuda.json').replace(output / 'cuda.json')


def stage(tree, target, recipe):
    def exclude(folder, names):
        if Path(folder) == tree / 'fex/External':
            return {name for name in names if name not in CORE_SUBMODULES and
                    (Path(folder) / name / '.git').is_file()}
        return {'.git', 'build', 'build.configure.log', '__pycache__'}

    for folder in ('fex', 'fexdarwin', 'lkd'):
        shutil.copytree(tree / folder, target / folder, symlinks=True, ignore=exclude)
    for filename, expected in recipe['patches'].items():
        patch = HERE / 'patches' / filename
        if digest(patch) != expected:
            raise SystemExit(f'Unexpected patch digest for {filename}')
        subprocess.run(['git', 'apply', '--no-index', patch], cwd=target, check=True)
    stage_network(target / 'lkd', json.loads((HERE / 'source.json').read_text())['host'])
    host = target / 'fexdarwin'
    for name in SOURCES:
        shutil.copyfile(HERE / name, host / 'src' / Path(name).name)
    thunk_header(host / 'src')
    cmake = host / 'CMakeLists.txt'
    program = cmake.read_text()
    if program.count('add_executable(fexdarwin-run') != 1:
        raise SystemExit('unexpected pinned CMake target')
    cmake.write_text(program.replace('add_executable(fexdarwin-run', 'add_library(fexdarwin-run SHARED') + '''
target_sources(fexdarwin-run PRIVATE src/ReadyStallLog.cpp)
target_include_directories(fexdarwin-run PRIVATE src)
target_compile_definitions(fexdarwin-run PRIVATE READY_LINUX_RESIDENT=1)
target_link_options(fexdarwin-run PRIVATE -Wl,-exported_symbol,_ready_linux_guest_v2
    -Wl,-exported_symbol,_ready_linux_guest_again_v1
    -Wl,-exported_symbol,_ready_linux_child_snapshot_v1
    -Wl,-exported_symbol,_ready_linux_child_alive_v1
    -Wl,-exported_symbol,_ready_linux_alias_v1
    -Wl,-exported_symbol,_ready_linux_mapping_guard_v1
    -Wl,-exported_symbol,_ready_linux_display_window_v1
    -Wl,-exported_symbol,_ready_linux_guest_reserve_v2 -Wl,-exported_symbol,_ready_linux_guest_release_v2)
set_target_properties(fexdarwin-run PROPERTIES OUTPUT_NAME ReadyLinuxResident)
''')


def build_module(work, revision, jobs):
    subprocess.run([work / 'lkd/build.sh', 'lkd'], cwd=work, check=True,
                   env=dict(os.environ, JOBS=str(jobs), BUILD_TYPE='Release'))
    build_core(work, revision, jobs)
    build = work / 'fexdarwin/build/host'
    subprocess.run(['cmake', '-G', 'Ninja', '-S', work / 'fexdarwin', '-B', build,
                    '-DCMAKE_BUILD_TYPE=Release', '-DFEX_ASSERTIONS=OFF', '-DCMAKE_C_COMPILER=/usr/bin/clang',
                    '-DCMAKE_CXX_COMPILER=/usr/bin/clang++'], check=True)
    subprocess.run(['ninja', '-C', build, '-j', str(jobs)], check=True)
    return build / MODULE


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--work', type=Path, required=True, help='same working directory as build_host.py')
    parser.add_argument('--output', type=Path, required=True, help='directory containing the standalone host')
    parser.add_argument('--vulkan', type=Path, help='Engine/Vulkan output for the resident Linux guest')
    parser.add_argument('--mingw', type=Path, help='llvm-mingw directory for the rendering child (defaults to MINGW)')
    parser.add_argument('--zig', type=Path, help='pinned arm64 Zig executable for Linux x86-64 compilation')
    parser.add_argument('--jobs', type=int, default=4, choices=range(1, 17), metavar='1–16')
    parser.add_argument('--check-pages', action='store_true', help='test adjacent host pages in the staged FEX overlay')
    args = parser.parse_args()
    if args.mingw and not args.vulkan:
        parser.error('--mingw requires --vulkan')
    if bool(args.vulkan) != bool(args.zig):
        parser.error('specify --vulkan and --zig together')
    lock = json.loads((HERE / 'source.json').read_text())
    host = lock['host']
    output = args.output.resolve()
    tree = args.work.resolve() / 'voile-lkd' / host['commit']
    if (git(tree, 'rev-parse', 'HEAD') != host['commit'] or git(tree, 'status', '--porcelain')
            or git(tree / 'fex', 'rev-parse', 'HEAD') != host['fexSubmodule']
            or json.loads((output / 'build.json').read_text()) !=
            {**host, 'sha256': digest(output / 'fexdarwin-run')}):
        parser.error('run build_host.py first with clean pinned sources')
    with tempfile.TemporaryDirectory(prefix='.ready-4k-', dir=args.work.resolve()) as tmp:
        work = Path(tmp)
        stage(tree, work, lock['resident'])
        if args.check_pages:
            check = work / 'resident-pages'
            subprocess.run(['/usr/bin/clang++', '-std=c++20', '-O2', '-I', work / 'fexdarwin/include',
                            '-I', work / 'fex/FEXCore/include', HERE / 'tests/resident_pages.cpp',
                            work / 'fexdarwin/src/CodeValidation.cpp', '-o', check], check=True)
            subprocess.run([check], check=True)
        module = build_module(work, host['fexSubmodule'], args.jobs)
        receipt = {'host': host, 'resident': lock['resident'], 'sha256': digest(module),
                   'sources': {name: digest(HERE / name) for name in SOURCES}}
        with tempfile.TemporaryDirectory(prefix='.ready-module-', dir=output) as temp:
            install = Path(temp)
            shutil.copy2(module, install / MODULE)
            (install / 'resident.json').write_text(json.dumps(receipt, indent=2) + '\n')
            for name in (MODULE, 'resident.json'):
                (install / name).replace(output / name)
    print(output / MODULE)
    if args.vulkan:
        build_vulkan_library(output, args.zig.resolve(strict=True), args.vulkan.resolve(strict=True))
        print(output / 'libvulkan.so.1')
        mingw = args.mingw or os.environ.get('MINGW')
        if mingw:
            build_child(output, args.zig.resolve(strict=True), Path(mingw).resolve(strict=True))
            print(output / 'resident-child.json')
        else:
            print('No --mingw or MINGW. Run build_child.py before packaging for automatic renderer handoff.',
                  file=sys.stderr)


if __name__ == '__main__':
    main()
