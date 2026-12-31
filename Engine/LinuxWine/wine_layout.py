#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Validate the Linux Wine build receipt and its actual Windows module layout."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import struct

from build_tls import CLIENT_RECEIPT, verify as verify_tls, verify_client

HERE = Path(__file__).resolve().parent
WOW64 = ('i386', 'x86_64')
MACHINES = {'i386': (0x14c, 0x10b), 'x86_64': (0x8664, 0x20b)}
PREFIX_GRAPHICS = Path('share/ready/graphics.exe')


# Follow the x86-64 Unix package layout shared by Voile and its derivatives.
# Both CLI names use the same authentic Wine ELF and the same prefix.
UNIX = Path('lib/wine/x86_64-unix')
ELF_FILES = (UNIX / 'wine', UNIX / 'wine64-preloader')
LINKS = {
    Path('bin/wine'): '../lib/wine/x86_64-unix/wine',
    Path('bin/wine64'): '../lib/wine/x86_64-unix/wine64',
    UNIX / 'wine64': 'wine',
    UNIX / 'wine-preloader': 'wine64-preloader',
}


def loader_hashes(wine):
    hashes = {}
    for rel in ELF_FILES:
        binary = wine / rel
        if not binary.is_file() or binary.resolve() != binary or not os.access(binary, os.X_OK):
            raise ValueError(f'Invalid Wine executable {rel}')
        with binary.open('rb') as handle:
            header = handle.read(64)
            if (len(header) != 64 or header[:7] != b'\x7fELF\x02\x01\x01' or
                    struct.unpack_from('<H', header, 18)[0] != 62):
                raise ValueError(f'Expected an x86-64 Linux ELF executable at {rel}')
            handle.seek(0)
            hashes[rel.as_posix()] = hashlib.file_digest(handle, 'sha256').hexdigest()
    for rel, target in LINKS.items():
        link = wine / rel
        if (link.parent.resolve() != link.parent or not link.is_symlink() or
                os.readlink(link) != target or not link.resolve(strict=True).is_relative_to(wine)):
            raise ValueError(f'Invalid relative Wine loader link {rel}')
    return hashes


def install_loaders(wine):
    # A fresh make install-lib tree has exactly one Unix architecture.
    unix = wine / UNIX
    preloader = unix / 'wine-preloader'
    if (preloader.is_symlink() or not preloader.is_file() or
            any(os.path.lexists(unix / name) for name in ('wine64', 'wine64-preloader')) or
            os.path.lexists(wine / 'bin/wine64')):
        raise ValueError('Unexpected Wine loader layout in staging')
    preloader.rename(unix / 'wine64-preloader')
    (wine / 'bin/wine').unlink(missing_ok=True)
    for rel, target in LINKS.items():
        (wine / rel).symlink_to(target)
    return loader_hashes(wine)


def verify_pe(wine, arch, name):
    verify_image(wine / 'lib/wine' / f'{arch}-windows' / name, arch)


def verify_image(module, arch, *, executable=False):
    name = module.name
    if not module.is_file() or module.resolve(strict=True) != module:
        raise ValueError(f'Missing or linked {arch} Wine module {name}')
    with module.open('rb') as binary:
        header = binary.read(64)
        if len(header) != 64 or header[:2] != b'MZ':
            raise ValueError(f'No DOS header for {name}')
        offset, = struct.unpack_from('<I', header, 60)
        if not 64 <= offset <= 1024 * 1024:
            raise ValueError(f'Invalid PE offset for {name}')
        binary.seek(offset)
        pe = binary.read(26)
    if len(pe) != 26 or pe[:4] != b'PE\0\0' or struct.unpack_from('<H18xH', pe, 4) != MACHINES[arch]:
        raise ValueError(f'Wrong PE architecture for {arch} Wine module {name}')
    if executable and struct.unpack_from('<H', pe, 22)[0] & 0x2002 != 0x0002:
        raise ValueError(f'Expected an executable PE image for {name}')


def prefix_graphics_receipt(wine):
    path = wine / PREFIX_GRAPHICS
    verify_image(path, 'x86_64', executable=True)
    return {'version': 1, 'sha256': hashlib.sha256(path.read_bytes()).hexdigest(),
            'sourceSHA256': hashlib.sha256((HERE / 'prefix_graphics.c').read_bytes()).hexdigest()}


def verify_wine(wine, root, *, vulkan=False):
    wine = wine.resolve(strict=True)
    spec = json.loads((HERE / 'source.json').read_text())
    receipt = wine / 'build.json'
    if receipt.is_symlink() or not receipt.is_file():
        raise ValueError('Missing Linux Wine receipt')
    installed = json.loads(receipt.read_text())
    preview = spec.get('winePreview', {}).get('wine')
    source = preview if preview and installed.get('commit') == preview['commit'] else spec['wine']
    if source is preview:
        required = {'loaderSHA256', 'prefixGraphics', 'clientLibrariesSHA256'}
        if (installed.get('windowsArchitectures') != list(WOW64) or installed.get('vulkan') is not True
                or not required.issubset(installed)):
            raise ValueError('Incomplete Linux Wine preview receipt')
    expected = {**source, 'target': 'x86_64-linux', 'tlsSHA256': verify_tls(root)}
    if 'clientLibrariesSHA256' in installed:
        expected['clientLibrariesSHA256'] = verify_client(root)
    elif os.path.lexists(root / CLIENT_RECEIPT):
        raise ValueError('Linux client libraries not bound to this Wine receipt')
    if vulkan or installed.get('vulkan') is True:
        expected['vulkan'] = True
    if 'loaderSHA256' in installed:
        expected['loaderSHA256'] = loader_hashes(wine)
    elif any(os.path.lexists(wine / p) for p in (UNIX / 'wine64', UNIX / 'wine64-preloader', 'bin/wine64')):
        raise ValueError('Unexpected Wine loader entries without a receipt')
    if 'prefixGraphics' in installed:
        expected['prefixGraphics'] = prefix_graphics_receipt(wine)
    elif os.path.lexists(wine / PREFIX_GRAPHICS):
        raise ValueError('Unexpected Linux prefix tool without a receipt')
    # The original x86-64-only build did not carry an architecture list.
    dual = 'windowsArchitectures' in installed
    if dual:
        expected['windowsArchitectures'] = list(WOW64)
    if installed != expected or ('vulkan' in expected and installed.get('vulkan') is not True):
        raise ValueError('Linux Wine receipt differs from the pinned build')
    x86 = wine / 'lib/wine/i386-windows'
    if not dual and (x86.exists() or x86.is_symlink()):
        raise ValueError('Undeclared i386 Wine modules')
    for arch in WOW64 if dual else ('x86_64',):
        for module in ('ntdll.dll', 'kernel32.dll', 'rundll32.exe'):
            verify_pe(wine, arch, module)
    verify_pe(wine, 'x86_64', 'wineboot.exe')
    if dual:
        for module in ('wow64.dll', 'wow64cpu.dll', 'wow64win.dll'):
            verify_pe(wine, 'x86_64', module)
    tls_modules = ('secur32.so', 'crypt32.so')
    if source is preview:
        # Wine 12 implements BCrypt in the PE with the bundled SymCrypt library.
        for arch in WOW64:
            verify_pe(wine, arch, 'bcrypt.dll')
        notice = wine / 'LICENSE.SymCrypt'
        if (not notice.is_file() or notice.resolve() != notice or
                hashlib.sha256(notice.read_bytes()).hexdigest() != spec['winePreview']['symcryptLicenseSHA256']):
            raise ValueError('Missing or changed SymCrypt license')
    else:
        tls_modules += ('bcrypt.so',)
    for name in tls_modules:
        module = wine / 'lib/wine/x86_64-unix' / name
        if module.resolve(strict=True) != module or b'libgnutls.so.30' not in module.read_bytes():
            raise ValueError(f'Missing Wine TLS implementation in {name}')
    return installed


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--root', type=Path, required=True)
    parser.add_argument('--wine', type=Path, required=True)
    parser.add_argument('--vulkan', action='store_true')
    args = parser.parse_args()
    print(json.dumps(verify_wine(args.wine, args.root, vulkan=args.vulkan), sort_keys=True))
