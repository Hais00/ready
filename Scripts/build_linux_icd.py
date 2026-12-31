#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Cross-build the Linux AArch64 SwiftShader CPU reference, with no display protocol."""
import argparse
import json
import os
from pathlib import Path
import shlex
import sys

from build_cpu_icd import REVISION, ORIGIN
from test_multiprocess import digest, offline, write_json

LIBRARY = 'libvk_swiftshader.so'
DISPLAYS = (('Xcb', 'KHR'), ('Xlib', 'KHR'), ('Wayland', 'KHR'), ('DirectFB', 'EXT'))


def verify(work):
    library = work / 'build' / LIBRARY
    expected = json.loads((work / 'linux-icd.json').read_text())
    if expected != dict(arch='aarch64-linux-gnu.2.36', revision=REVISION, project=ORIGIN,
                        sha256=digest(library), build=digest(Path(__file__)), wsi=False):
        raise ValueError('Linux CPU ICD provenance mismatch')
    with library.open('rb') as f:
        header = f.read(20)
    if header[:6] != b'\x7fELF\x02\x01' or header[16:20] != b'\x03\0\xb7\0':
        raise ValueError('Expected an AArch64 ELF shared object')
    return library


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--source', type=Path, required=True)
    parser.add_argument('--zig', type=Path, required=True)
    parser.add_argument('--work', type=Path, required=True)
    parser.add_argument('--llvm', type=Path, default=Path('/opt/homebrew/opt/llvm@19/bin'))
    parser.add_argument('--jobs', type=int, default=4)
    args = parser.parse_args()
    work = args.work.resolve()
    source = args.source.resolve(strict=True)
    zig = args.zig.resolve(strict=True)
    if sys.platform != 'darwin' or os.uname().machine != 'arm64' or work.is_relative_to('/Users') or \
            work.is_relative_to(source) or args.jobs < 1:
        parser.error('Use Apple Silicon and private external scratch outside the source checkout')
    work.mkdir(mode=0o700)
    env = dict(HOME=str(work), GIT_NO_LAZY_FETCH='1', GIT_OPTIONAL_LOCKS='0',
               ZIG_LOCAL_CACHE_DIR=str(work / 'cache'), ZIG_GLOBAL_CACHE_DIR=str(work / 'global'))

    def run(*command):
        return offline(work, command, timeout=3600, extra=env).stdout.strip()

    def pristine():
        if run('git', '-C', source, 'rev-parse', 'HEAD') != REVISION or \
                run('git', '-C', source, 'status', '--porcelain', '--untracked-files=all'):
            raise ValueError('Pristine pinned SwiftShader source required')
    pristine()
    if run(zig, 'version') != '0.16.0':
        raise ValueError('Use the Zig toolchain pinned for Linux Wine')
    for exe, language in (('cc', 'cc'), ('cxx', 'c++')):
        path = work / exe
        cmd = shlex.join([str(zig), language, '-target', 'aarch64-linux-gnu.2.36',
                          '-ffixed-x18', '-mno-outline-atomics'])
        path.write_text('#!/bin/sh\nexec ' + cmd + ' "$@"\n')
        path.chmod(0o700)
    toolchain = work / 'cross.cmake'
    settings = {'SYSTEM_NAME': 'Linux', 'SYSTEM_PROCESSOR': 'aarch64',
                'C_COMPILER': work / 'cc', 'CXX_COMPILER': work / 'cxx', 'ASM_COMPILER': work / 'cc',
                'AR': args.llvm / 'llvm-ar', 'RANLIB': args.llvm / 'llvm-ranlib', 'STRIP': args.llvm / 'llvm-strip',
                'TRY_COMPILE_TARGET_TYPE': 'STATIC_LIBRARY', 'FIND_ROOT_PATH_MODE_PACKAGE': 'ONLY',
                'FIND_ROOT_PATH_MODE_LIBRARY': 'ONLY', 'FIND_ROOT_PATH_MODE_INCLUDE': 'ONLY'}
    toolchain.write_text(''.join(f'set(CMAKE_{k} {json.dumps(str(v))})\n' for k, v in settings.items()))
    target = work / 'build'
    print('Building Linux arm64 CPU ICD', flush=True)
    run('cmake', '-S', source, '-B', target, '-G', 'Ninja', '-DCMAKE_BUILD_TYPE=Release',
        f'-DCMAKE_TOOLCHAIN_FILE={toolchain}', '-DCMAKE_POLICY_VERSION_MINIMUM=3.5',
        '-DSWIFTSHADER_BUILD_WSI_XCB=OFF', '-DSWIFTSHADER_BUILD_WSI_WAYLAND=OFF',
        '-DSWIFTSHADER_BUILD_TESTS=OFF', '-DSWIFTSHADER_BUILD_BENCHMARKS=OFF',
        '-DSWIFTSHADER_WARNINGS_AS_ERRORS=OFF', '-DCMAKE_CXX_FLAGS_RELEASE=-O2 -g0 -DNDEBUG',
        '-DCMAKE_C_FLAGS_RELEASE=-O2 -g0 -DNDEBUG')
    # LLD checks every symbol in the Linux export list. Drop only the eight
    # entries of the disabled window backends in a private linker script.
    script = source / 'src/Vulkan/vk_swiftshader.lds'
    removed = {f'vkCreate{n}Surface{ext};' for n, ext in DISPLAYS}
    removed.update(f'vkGetPhysicalDevice{n}PresentationSupport{ext};' for n, ext in DISPLAYS)
    original = script.read_text().splitlines(True)
    if sorted(x.strip() for x in original if x.strip() in removed) != sorted(removed):
        raise ValueError('Unrecognized export map')
    private = work / 'headless.lds'
    private.write_text(''.join(x for x in original if x.strip() not in removed))
    ninja = target / 'build.ninja'
    contents = ninja.read_text()
    old = '-Wl,--version-script=' + str(script)
    if contents.count(old) != 1:
        raise ValueError('Unexpected version script in build.ninja')
    ninja.write_text(contents.replace(old, '-Wl,--version-script=' + str(private)))
    run('cmake', '--build', target, '--target', 'vk_swiftshader', '--parallel', str(args.jobs))
    pristine()
    write_json(work / 'linux-icd.json', dict(project=ORIGIN, revision=REVISION, arch='aarch64-linux-gnu.2.36',
               sha256=digest(target / LIBRARY), build=digest(Path(__file__)), wsi=False))
    verify(work)
    print('ok Linux AArch64 software ICD and receipt', flush=True)


if __name__ == '__main__':
    main()
