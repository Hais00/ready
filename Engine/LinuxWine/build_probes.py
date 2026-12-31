#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Build trusted offline fixtures outside the app and outside the source tree."""

import argparse
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile

from build_resident import HERE, build_vulkan_library, thunk_header


def build_vulkan(work, args):
    sdk = args.vulkan.resolve(strict=True)
    build_vulkan_library(work, args.zig, sdk)
    flags = ['-I', HERE / 'bridge', '-I', work, '-isystem', sdk / 'include', '-O2', '-Wall', '-Wextra',
             '-Werror', '-Wno-missing-field-initializers']
    subprocess.run([args.zig, 'cc', '-target', 'x86_64-linux-gnu.2.36', *flags, HERE / 'tests/mapping_lifetime.c',
                    work / 'libvulkan.so.1', '-o', work / 'mapping-lifetime'], check=True)
    write_triangle_header(work)
    build_windows_vulkan(work, args, flags)


def write_triangle_header(work, *, local=False):
    with (work / 'ReadyTriangle.h').open('w') as header:
        for stage in ('vert', 'frag'):
            source = HERE / f'tests/triangle.{stage}'
            spirv = work / (stage + '.spv')
            flags = ['-DREADY_LOCAL_RENDER=1'] if local else []
            subprocess.run(['glslangValidator', *flags, '-V', str(source), '-o', spirv], check=True)
            subprocess.run(['spirv-val', '--target-env', 'vulkan1.0', spirv], check=True)
            words = ','.join(hex(value) for value, in struct.iter_unpack('<I', spirv.read_bytes()))
            header.write(f'static const uint32_t {stage}[] = {{{words}}};\n')


def build_windows_vulkan(work, args, flags):
    subprocess.run([args.mingw / 'bin/x86_64-w64-mingw32-clang', *flags, HERE / 'tests/triangle.c',
                    '-o', work / 'triangle.exe'], check=True)
    subprocess.run([args.mingw / 'bin/x86_64-w64-mingw32-clang', *flags, '-DREADY_PRESENT=1',
                    HERE / 'tests/triangle.c', '-luser32', '-o', work / 'present.exe'], check=True)
    subprocess.run([args.mingw / 'bin/x86_64-w64-mingw32-clang', *flags, '-DREADY_PRESENT=1',
                    '-DREADY_RETURN_WITH_OBJECTS=1', HERE / 'tests/triangle.c', '-luser32',
                    '-o', work / 'recovery.exe'], check=True)
    for name, options in (('direct11', []), ('input11', ['-DREADY_INPUT=1', '-DREADY_INPUT_PACING=1']),
                          ('stream11', ['-DREADY_TEXTURE=1'])):
        subprocess.run([args.mingw / 'bin/x86_64-w64-mingw32-clang', *flags, '-DREADY_DRAW=1', *options,
                        HERE / 'tests/d3d11_probe.c', '-ld3d11', '-ldxgi', '-ldxguid', '-ld3dcompiler_47',
                        '-o', work / f'{name}.exe'], check=True)
    subprocess.run([args.mingw / 'bin/x86_64-w64-mingw32-clang', *flags, HERE / 'tests/win64_launcher.c',
                    '-o', work / 'launcher.exe'], check=True)
    subprocess.run([args.mingw / 'bin/x86_64-w64-mingw32-clang', *flags, '-DREADY_DETACH=1',
                    HERE / 'tests/win64_launcher.c', '-o', work / 'bootstrap.exe'], check=True)
    for name, options in (('direct12', []), ('stream12', ['-DREADY_CONSTANTS=1'])):
        subprocess.run([args.mingw / 'bin/x86_64-w64-mingw32-clang++', *flags, '-std=c++17', *options,
                        '-static', HERE / 'tests/d3d12_probe.cpp', '-ld3d12', '-ldxgi', '-ldxguid', '-ld3dcompiler_47',
                        '-o', work / f'{name}.exe'], check=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for arg in ('mingw', 'zig', 'output'):
        parser.add_argument('--' + arg, required=True, type=Path)
    parser.add_argument('--vulkan', type=Path, help='Engine/Vulkan output for the guest dispatch and draw probe')
    parser.add_argument('--wow64', action='store_true', help='build the Win64 parent and Win32 helper probe')
    args = parser.parse_args()
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output) as temp:
        work = Path(temp)
        thunk_header(work)
        flags = ['-I', HERE / 'bridge', '-I', work, '-O2', '-Wall', '-Wextra', '-Werror',
                 '-Wno-missing-field-initializers', HERE / 'tests/resident_probe.c']
        subprocess.run([args.mingw / 'bin/x86_64-w64-mingw32-clang', *flags, '-o', work / 'transfer.exe'],
                       check=True)
        subprocess.run([args.zig, 'cc', '-target', 'x86_64-linux-gnu.2.36', '-pthread', *flags,
                        '-o', work / 'workers'], check=True)
        subprocess.run([args.zig, 'cc', '-target', 'x86_64-linux-gnu.2.36', '-pthread', *flags[:-1],
                        HERE / 'tests/child_transport.c', '-o', work / 'child-transport'], check=True)
        subprocess.run([args.zig, 'cc', '-target', 'x86_64-linux-gnu.2.36', '-pthread', '-Wall', '-Wextra',
                        '-Werror', '-O2', HERE / 'tests/exit_workers.c', '-o', work / 'exit-workers'], check=True)
        subprocess.run([args.mingw / 'bin/x86_64-w64-mingw32-clang', '-O2', '-Wall', '-Wextra', '-Werror',
                        HERE / 'tests/wine_namespace.c', '-o', work / 'namespace.exe'], check=True)
        subprocess.run([args.zig, 'cc', '-target', 'x86_64-linux-gnu.2.36', '-Wall', '-Wextra', '-Werror',
                        '-O2', HERE / 'tests/open_files.c', '-o', work / 'open-files'], check=True)
        subprocess.run([args.zig, 'cc', '-target', 'x86_64-linux-gnu.2.36', '-Wall', '-Wextra', '-Werror', '-O2',
                        '-ffreestanding', '-fno-stack-protector', '-mno-sse', '-nostdlib', '-static',
                        HERE / 'tests/reused_code.c', '-o', work / 'reused-code'], check=True)
        subprocess.run([args.zig, 'cc', '-target', 'x86_64-linux-gnu.2.36', '-pthread', '-Wall', '-Wextra', '-Werror',
                        '-O2', HERE / 'tests/memory_order.c', '-o', work / 'memory-order'], check=True)
        files = ['transfer.exe', 'workers', 'exit-workers', 'namespace.exe', 'child-transport', 'open-files', 'reused-code',
                 'memory-order']
        if args.wow64:
            for triple, name in (('x86_64', 'parent64.exe'), ('i686', 'helper32.exe')):
                subprocess.run([args.mingw / f'bin/{triple}-w64-mingw32-clang', '-O2', '-Wall', '-Wextra',
                                '-Werror', HERE / 'tests/wow64_process.c', '-o', work / name], check=True)
                files.append(name)
            # Created outside Wine so an ASCII guest cannot silently round-trip
            # a substituted character on both the write and the read.
            unicode_helper = 'helper \u03b1.exe'
            shutil.copyfile(work / 'helper32.exe', work / unicode_helper)
            files.append(unicode_helper)
        if args.vulkan:
            build_vulkan(work, args)
            notice = HERE.parents[1] / 'LICENSES/third-party/vulkan/Vulkan-Headers-MIT.txt'
            shutil.copyfile(notice, work / notice.name)
            files.extend(('libvulkan.so.1', 'mapping-lifetime', 'triangle.exe', 'present.exe', 'recovery.exe', 'launcher.exe',
                          'bootstrap.exe', 'direct11.exe', 'input11.exe', 'direct12.exe', 'stream11.exe',
                          'stream12.exe', notice.name))
        for name in files:
            (work / name).replace(output / name)
    print(output)


if __name__ == '__main__':
    main()
