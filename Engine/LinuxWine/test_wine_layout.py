#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Test arch checks against isolated local output without changing the source build."""
import argparse
import json
from pathlib import Path
import tempfile
import shutil

from wine_layout import ELF_FILES, LINKS, PREFIX_GRAPHICS, WOW64, verify_wine


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--root', type=Path, required=True)
    parser.add_argument('--wine', type=Path, required=True)
    args = parser.parse_args()
    base = args.wine.resolve(strict=True)
    receipt = verify_wine(base, args.root, vulkan=True)
    dual = bool(receipt.get('windowsArchitectures'))
    with tempfile.TemporaryDirectory(prefix='win-arch-') as name:
        fixture = Path(name)
        def stage(rel):
            target = fixture / rel
            target.parent.mkdir(exist_ok=True, parents=True)
            shutil.copyfile(base / rel, target)
            return target

        for arch in WOW64 if dual else ('x86_64',):
            for file in ('kernel32.dll', 'rundll32.exe', 'ntdll.dll'):
                stage(f'lib/wine/{arch}-windows/{file}')
        stage('lib/wine/x86_64-windows/wineboot.exe')
        if dual:
            for file in ('wow64.dll', 'wow64cpu.dll', 'wow64win.dll'):
                stage(f'lib/wine/x86_64-windows/{file}')
        tls_modules = ('crypt32.so', 'secur32.so')
        if 'overlay' in receipt:
            stage('LICENSE.SymCrypt')
            for arch in WOW64:
                stage(f'lib/wine/{arch}-windows/bcrypt.dll')
        else:
            tls_modules += ('bcrypt.so',)
        for file in tls_modules:
            stage(f'lib/wine/x86_64-unix/{file}')
        if 'loaderSHA256' in receipt:
            for rel in ELF_FILES:
                target = stage(rel)
                shutil.copymode(base / rel, target)
            for rel, target in LINKS.items():
                link = fixture / rel
                link.parent.mkdir(parents=True, exist_ok=True)
                link.symlink_to(target)
        if 'prefixGraphics' in receipt:
            stage(PREFIX_GRAPHICS)
        manifest = stage('build.json')
        verify_wine(fixture, args.root, vulkan=True)

        def reject():
            try:
                verify_wine(fixture, args.root, vulkan=True)
            except ValueError:
                return
            raise AssertionError('Invalid Wine payload accepted')

        for values in ({'windowsArchitectures': ['i386']}, {'vulkan': False}, {'tlsSHA256': '0' * 64}):
            manifest.write_text(json.dumps({**receipt, **values}))
            reject()
        if 'clientLibrariesSHA256' in receipt:
            manifest.write_text(json.dumps({**receipt, 'clientLibrariesSHA256': '0' * 64}))
            reject()
            manifest.write_text(json.dumps({k: v for k, v in receipt.items() if k != 'clientLibrariesSHA256'}))
            reject()
        stage('build.json')
        if 'prefixGraphics' in receipt:
            tool = fixture / PREFIX_GRAPHICS
            tool.write_bytes(tool.read_bytes() + b'modified')
            reject()
            tool.unlink()
            reject()
            tool.symlink_to(base / PREFIX_GRAPHICS)
            reject()
            tool.unlink()
            stage(PREFIX_GRAPHICS)
            manifest.write_text(json.dumps({k: v for k, v in receipt.items() if k != 'prefixGraphics'}))
            reject()
            stage('build.json')
        if 'loaderSHA256' in receipt:
            alias = fixture / 'bin/wine64'
            alias.unlink()
            alias.symlink_to(base / 'bin/wine64')
            reject()
            alias.unlink()
            alias.symlink_to(LINKS[Path('bin/wine64')])
            manifest.write_text(json.dumps({**receipt, 'loaderSHA256': {}}))
            reject()
            stage('build.json')
        x86 = fixture / 'lib/wine/i386-windows'
        if dual:
            target = x86 / 'ntdll.dll'
            target.unlink()
            reject()
            target.symlink_to(base / 'lib/wine/i386-windows/ntdll.dll')
            reject()
            target.unlink()
            shutil.copyfile(fixture / 'lib/wine/x86_64-windows/ntdll.dll', target)
            reject()
        else:
            x86.mkdir()
            reject()
    print('Wine receipt, TLS binding and PE layout checks passed')


if __name__ == '__main__':
    main()
