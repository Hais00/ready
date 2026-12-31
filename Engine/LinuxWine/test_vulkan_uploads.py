#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Test native Vulkan with SwiftShader or Direct3D with Lavapipe, through Linux Wine and FEX."""

import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

from build_resident import MODULE, SOURCES, VULKAN_SOURCES, digest
from test_host import HERE, OFFLINE_PROFILE
from test_owner import build_fixture, check_endpoints
from wine_layout import WOW64, verify_image, verify_wine


DIRECT = HERE.parent / 'Host/DirectVulkan'
FLAGS = ['-std=c++17', '-O1', '-Wall', '-Wextra', '-Werror', '-Wno-missing-field-initializers']


def prepare_runtime(runtime, work):
    root = (runtime / 'rootfs').resolve(strict=True)
    wine = runtime / 'wine'
    host = runtime / 'host'
    if verify_wine(wine, root, vulkan=True).get('windowsArchitectures') != list(WOW64):
        raise ValueError('Both Windows architectures are required. Build Linux Wine with --wow64.')
    lock = json.loads((HERE / 'source.json').read_text())
    graphics = work / 'graphics'
    graphics.mkdir()
    for name, manifest, sources, metadata, destination in (
        (MODULE, 'resident.json', SOURCES, {key: lock[key] for key in ('host', 'resident')}, work),
        ('libvulkan.so.1', 'vulkan.json', VULKAN_SOURCES, {'abi': 2, 'target': 'x86_64-linux'}, graphics),
    ):
        if any((host / path).is_symlink() for path in (name, manifest)):
            raise ValueError(f'Linked Linux Wine input: {name}')
        target = destination / name
        shutil.copyfile(host / name, target)
        expected = dict(metadata, sha256=digest(target), sources={path: digest(HERE / path) for path in sources})
        if json.loads((host / manifest).read_text()) != expected:
            raise ValueError(f'Linux Wine receipt or sources differ for {name}')
        target.chmod(0o500)
    return root, wine


def build_owner(args, work):
    objects = []
    for source in (HERE / 'vulkan/ReadyLinuxVulkan.cpp', DIRECT / 'ReadyVulkanUploads.cpp',
                   HERE / 'tests/vulkan_upload_owner.cpp'):
        obj = work / (source.stem + '.o')
        subprocess.run(['/usr/bin/clang++', '-arch', 'arm64', '-mmacosx-version-min=26.5', *FLAGS,
                        '-Wno-unused-parameter', '-I', args.vulkan / 'include', '-c', source, '-o', obj], check=True)
        objects.append(obj)
    # The fixture builder links ReadyWindowsHost.c and applies the same
    # provisioning checks, entitlements and signature as the owner tests.
    return build_fixture(work, args.profile, fixture=objects[-1], flags=(*objects[:-1], '-lc++'))


def build_probe(args, bits, case, game):
    target = 'i686' if bits == 32 else 'x86_64'
    arch = 'i386' if bits == 32 else target
    tests = HERE.parent / 'Windows/tests'
    link, flags = [], []
    if case == 'uploads':
        source = DIRECT / 'tests/vulkan-uploads.cpp'
    elif case == 'timeline':
        source = HERE / 'tests/vulkan_timeline.cpp'
    elif case in ('d3d8', 'd3d9'):
        source = tests / 'dxvk_dynamic9.cpp'
        if case == 'd3d8':
            flags.append('-DTEST_D3D8')
        link = ['-luser32']
    elif case in ('d3d11', 'pressure11'):
        source = tests / 'dxvk_dynamic.cpp'
        link = ['-ld3d11', '-ld3dcompiler_47', '-ldxguid']
    elif case in ('d3d12', 'ranges'):
        source = tests / ('upload_staging.cpp' if case == 'd3d12' else 'upload_ranges.cpp')
        if case == 'ranges':
            flags = ['-I', args.vkd3d_tree / 'tests/shaders/descriptors/headers']
        link = ['-ld3d12', '-ldxguid']
    else:
        raise ValueError(f'Unknown test {case}')
    program = game / 'probe.exe'
    subprocess.run([args.mingw / 'bin' / f'{target}-w64-mingw32-clang++', *FLAGS, '-static',
                    '-I', args.vulkan / 'include', *flags, source, *link, '-o', program], check=True)
    verify_image(program, arch, executable=True)
    if args.windows:
        directory = 'x32' if bits == 32 else 'x64'
        for name in ('dxgi', 'd3d8', 'd3d9', 'd3d10core', 'd3d11', 'd3d12', 'd3d12core'):
            provider = 'vkd3d-proton' if name.startswith('d3d12') else 'dxvk'
            library = args.windows / provider / directory / (name + '.dll')
            verify_image(library, arch)
            shutil.copyfile(library, game / library.name)


def run_probe(args, work, binary, root, wine, bits, case):
    name = f'{case}-{bits}'
    game = work / name
    game.mkdir()
    build_probe(args, bits, case, game)
    home, ipc = work / f'home{bits}', work / f'ipc-{name}'
    home.mkdir(mode=0o700, exist_ok=True)
    # The WoW64 supervisor starts wineserver before Wine's first prefix setup.
    if bits == 32:
        (home / 'prefix-vulkan').mkdir(mode=0o700, exist_ok=True)
    ipc.mkdir(mode=0o700)
    result = home / 'result.txt'
    result.unlink(missing_ok=True)
    env = dict(PATH='/usr/bin:/bin', HOME=str(work / 'owner'), TMPDIR=str(work),
               MallocNanoZone='0', READY_VK_UPLOAD_TRACE='1', READY_VK_GUEST_RANGES='0' if args.whole_maps else '1')
    offline = OFFLINE_PROFILE + ' (deny ipc-posix-shm ipc-posix-sem)'
    command = [args.timeout_tool, '-k', '10', '600', '/usr/bin/nice', '-n', '8', '/usr/bin/sandbox-exec',
               '-p', offline, binary, work / MODULE, root, wine, home, game, ipc, work / 'graphics', args.software_driver]
    if args.windows:
        env.update(LP_NUM_THREADS='2', MESA_SHADER_CACHE_DISABLE='true', XDG_CACHE_HOME=str(work / 'owner'))
        if case in ('d3d12', 'ranges'):
            command.append('--d3d12')
        else:
            command.append('--d3d-pressure' if case == 'pressure11' else '--d3d')
    elif args.pressure and case == 'uploads':
        command.append('--pressure')
    if bits == 32:
        command.append('--child')
    print(f'Running {name}', flush=True)
    process = subprocess.run(command, cwd=work, env=env, stdout=subprocess.PIPE,
                             stderr=subprocess.STDOUT, text=True, errors='replace')
    print(process.stdout, end='', flush=True)
    check_endpoints(work)
    report = result.read_text(errors='replace') if result.is_file() else ''
    print(report, end='', flush=True)
    markers = {
        'uploads': f'PASS Vulkan native {52119288 if args.pressure else 50546424} bytes',
        'timeline': f'PASS legacy timeline {bits}-bit 12288 bytes',
        'd3d8': 'PASS D3D8 256 tiles',
        'd3d9': 'PASS D3D9 256 tiles',
        'd3d11': 'PASS 17332105 bytes',
        'pressure11': 'PASS 17338377 bytes',
        'd3d12': 'UPLOAD readback passed, 157 submissions',
        'ranges': 'UPLOAD ranges passed, 2126356 bytes checked, 17 signals',
    }
    output = process.stdout if case in ('d3d12', 'ranges') else report
    renderer = 'child' if bits == 32 else 'direct'
    if process.returncode or markers[case] not in output or f'UPLOAD_OWNER renderer={renderer}' not in process.stdout:
        raise RuntimeError(f'{name} failed with status {process.returncode}')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('runtime', 'profile', 'vulkan', 'mingw', 'software-driver'):
        parser.add_argument('--' + name, type=lambda s: Path(s).resolve(strict=True), required=True)
    parser.add_argument('--work', type=Path, help='short parent directory for temporary builds and Wine prefixes')
    parser.add_argument('--pressure', action='store_true', help='include the native six-source or the D3D11 48-buffer stress case')
    parser.add_argument('--whole-maps', action='store_true', help='compare entire staged guest maps on submission')
    parser.add_argument('--windows', type=lambda s: Path(s).resolve(strict=True),
                        help='test DXVK and vkd3d-proton in this Engine/windows directory on Lavapipe')
    parser.add_argument('--vkd3d-tree', type=lambda s: Path(s).resolve(strict=True),
                        help='also compile the range test with the pinned vkd3d-proton checkout')
    args = parser.parse_args()
    args.timeout_tool = shutil.which('gtimeout')
    if not args.timeout_tool:
        parser.error('install GNU coreutils for gtimeout')
    required = 'libvulkan_lvp.dylib' if args.windows else 'libvk_swiftshader.dylib'
    if args.software_driver.name != required:
        parser.error(f'supply the CPU ICD {required}')
    if args.vkd3d_tree and not args.windows:
        parser.error('--vkd3d-tree needs --windows')
    if args.windows and args.whole_maps:
        parser.error('--whole-maps is for native Vulkan only')
    with tempfile.TemporaryDirectory(prefix='vu-', dir=args.work) as temporary:
        work = Path(temporary).resolve()
        # LKD appends the family directory and reserves 14 bytes for a socket
        # name. Keep the whole path private even with a ten-digit PID.
        if len(os.fsencode(work / 'lkdfam.XXXXXX')) + 14 > 104:
            parser.error('choose a shorter --work directory for the private LKD sockets')
        for directory in ('tmp', 'owner'):
            (work / directory).mkdir(mode=0o700)
        os.environ['TMPDIR'] = str(work / 'tmp')
        os.environ['CLANG_MODULE_CACHE_PATH'] = str(work / 'modules')
        root, wine = prepare_runtime(args.runtime, work)
        binary = build_owner(args, work)
        cases = ['d3d8', 'd3d9', 'd3d11', 'd3d12'] if args.windows else ['uploads', 'timeline']
        if args.windows and args.pressure:
            cases.append('pressure11')
        if args.vkd3d_tree:
            cases.append('ranges')
        for bits in (64, 32):
            for case in cases:
                run_probe(args, work, binary, root, wine, bits, case)


if __name__ == '__main__':
    main()
