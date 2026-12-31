#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Verify Linux DLL selection across fresh Wine loaders, with no store, game or GPU."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import tempfile

from test_host import HERE, OFFLINE_PROFILE
from test_owner import check_endpoints
from wine_layout import prefix_graphics_receipt


def image_id(path):
    with path.open('rb') as binary:
        binary.seek(60)
        binary.seek(struct.unpack('<I', binary.read(4))[0])
        pe = binary.read(84)
    if pe[:4] != b'PE\0\0':
        raise ValueError(f'Invalid PE image: {path.name}')
    return tuple(struct.unpack_from('<I', pe, offset)[0] for offset in (80, 28, 8))


def check(contents, runtime, receipt, mingw, backend, work):
    home, tests, scratch = (work / name for name in ('home', 'tests', 'scratch'))
    for path in (home, tests, scratch):
        path.mkdir(mode=0o700)
    wine = runtime / 'wine'
    archs = {64: 'x86_64'}
    if 'i386' in receipt['windowsArchitectures']:
        archs[32] = 'i686'
    for bits, target in archs.items():
        subprocess.run([mingw / f'bin/{target}-w64-mingw32-clang', '-O2', '-Wall', '-Wextra', '-Werror',
                        HERE / 'tests/graphics_load.c', '-o', tests / f'load{bits}.exe'], check=True)
    host = contents / 'Helpers/ReadyLinuxGuestHost'
    supervisor = contents / 'Resources/ReadySupport/Build/ReadySessionHost'
    env = dict(PATH='/usr/bin:/bin', HOME=str(home), TMPDIR=str(scratch) + '/', FEXDARWIN_LKD='1',
               FEXDARWIN_ROOT=str(runtime / 'rootfs'), FEXDARWIN_ROOT_RO='1',
               FEXDARWIN_BIND=f'/home={home};/opt/wine={wine}:ro;/game={tests}:ro')
    command = ['/usr/bin/sandbox-exec', '-p', OFFLINE_PROFILE, supervisor,
               '--linux-guest-host-sha256', receipt['hostSHA256'], '--', host]
    for flag in ('PATH=/opt/wine/bin:/usr/bin:/bin', 'HOME=/home', 'USER=user', 'LOGNAME=user',
                 'LC_CTYPE=C.UTF-8', 'WINEPREFIX=/home/prefix', 'WINE_HOST_PAGE_SIZE=16384',
                 'WINEDEBUG=-all', 'WINEDLLOVERRIDES=mscoree,mshtml=d;winemenubuilder.exe=d'):
        command.extend(['--env', flag])

    def run(script, *args):
        with (work / 'lease').open('a+b') as lease:
            proc = subprocess.run([*command, '/bin/sh', '-ec', script, 'test', *args], env=env, cwd=scratch,
                                  stdin=lease, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                  text=True, errors='replace', timeout=360)
        check_endpoints(scratch)
        if proc.returncode:
            raise RuntimeError(f'Wine fixture failed ({proc.returncode}): {proc.stdout[-1200:]}')
        return proc.stdout

    # Let Wine create the prefix. Never write a registry file from the host.
    run('wine /opt/wine/share/ready/graphics.exe "$1"; wineserver -w', backend)
    system = home / 'prefix/drive_c/windows/system32'
    if system.resolve(strict=True) != system:
        raise ValueError('Unsafe test prefix')
    names = ['dxgi', 'd3d11']
    if backend == 'vulkan':
        names.extend(['d3d8', 'd3d9', 'd3d10core', 'd3d12', 'd3d12core'])
    images = {}
    for name in names:
        dll = name + '.dll'
        if backend == 'vulkan':
            provider = 'vkd3d-proton' if name.startswith('d3d12') else 'dxvk'
            source = contents / 'Resources/Engine/windows' / provider / 'x64' / dll
        else:
            source = runtime / 'windows' / dll
        if (system / dll).is_symlink():
            raise ValueError('Linked test DLL')
        shutil.copyfile(source, system / dll)
        images[64, dll] = image_id(source)
        # Wine 12 ships a builtin D3D8 for i386 only. The x64 native
        # image is still required and is checked in both loader passes.
        builtin64 = wine / 'lib/wine/x86_64-windows' / dll
        if (dll != 'd3d8.dll' or builtin64.exists()) and images[64, dll] == image_id(builtin64):
            raise ValueError(f'Cannot distinguish {dll} from builtin')
        if 32 in archs:
            builtin = wine / 'lib/wine/i386-windows' / dll
            if backend == 'vulkan':
                wow = system.with_name('syswow64')
                if wow.resolve(strict=True) != wow or (wow / dll).is_symlink():
                    raise ValueError('Unsafe WoW64 test DLL')
                source = contents / 'Resources/Engine/windows' / provider / 'x32' / dll
                shutil.copyfile(source, wow / dll)
                images[32, dll] = image_id(source)
                if images[32, dll] == image_id(builtin):
                    raise ValueError(f'Cannot distinguish 32-bit {dll} from builtin')
            else:
                images[32, dll] = image_id(builtin)

    # Each invocation runs a fresh loader. The second pass has no override
    # environment at all. The SDK and authentication paths are never used.
    log = run(r'''
        order=$1 bits=$2
        shift 2
        export WINEDLLOVERRIDES="$order=n,b;mscoree=b;mshtml=d;winemenubuilder.exe=d"
        for mode in inherited fresh; do
            echo "MODE $mode"
            for arch in $bits; do wine "/game/load$arch.exe" "$@"; done
            unset WINEDLLOVERRIDES
        done
        wineserver -w
    ''', ','.join(names), ' '.join(map(str, archs)), *(name + '.dll' for name in names))
    for mode in ('inherited', 'fresh'):
        block = log.split('MODE ' + mode + '\n', 1)[1].split('MODE ', 1)[0]
        matches = re.findall(r'READY_GRAPHICS_LOAD arch=(\d+) dll=(\S+) image=(\d+) code=(\d+) timestamp=(\d+)', block)
        actual = {(int(bits), name): tuple(map(int, values)) for bits, name, *values in matches}
        if actual != images or len(matches) != len(images):
            raise ValueError(f'Unexpected {backend} {mode} DLLs: {actual!r}, expected {images!r}')
        print(f'{backend} {mode}: {len(images)} loaded PE images verified', flush=True)

    log = run(r'''
        key='HKCU\Software\Wine\DllOverrides'
        wine reg add "$key" /v dxgi /t REG_SZ /d builtin /f
        wine /opt/wine/share/ready/graphics.exe "$1"
        wine reg query "$key"
        wine reg query 'HKCU\Software\Wine\Drivers' /v Graphics
        wineserver -w
    ''', backend)
    for name, value in [('Graphics', 'obelisk'), ('dxgi', 'builtin'), ('d3d11', 'native,builtin')]:
        if not re.search(rf'\b{name}\s+REG_SZ\s+{value}\s', log):
            raise ValueError(f'Unexpected registry setting: {name}')
    if backend == 'apple' and re.search(r'\bd3d12\s+REG_SZ\s+native,builtin', log):
        raise ValueError('Apple prefix received Vulkan overrides')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('app', 'mingw', 'work'):
        parser.add_argument('--' + name, required=True, type=lambda s: Path(s).resolve(strict=True))
    args = parser.parse_args()
    os.umask(0o077)
    subprocess.run(['codesign', '--verify', '--deep', '--strict', args.app], check=True)
    contents = args.app / 'Contents'
    runtime = contents / 'Resources/ReadySupport/LinuxWine'
    receipt = json.loads((runtime / 'runtime.json').read_text())
    if (receipt['prefixGraphics'] != prefix_graphics_receipt(runtime / 'wine') or
            receipt['hostSHA256'] != hashlib.sha256((contents / 'Helpers/ReadyLinuxGuestHost').read_bytes()).hexdigest()):
        raise ValueError('Invalid packaged Linux Wine profile')
    if any(set(str(path)) & set(';=:') for path in (runtime, args.work)):
        parser.error('Unrepresentable guest path')
    for backend in ('apple', 'vulkan'):
        with tempfile.TemporaryDirectory(prefix='gfx-', dir=args.work) as directory:
            check(contents, runtime, receipt, args.mingw, backend, Path(directory))


if __name__ == '__main__':
    main()
