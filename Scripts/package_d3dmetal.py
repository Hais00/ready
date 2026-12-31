#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Pack the part of Apple's Game Porting Toolkit that Ready installs, and print what D3DMetalToolkit.swift pins.

Apple's licence (2A(iii), 2C) lets any part of "/redist" be passed on unchanged, with its notices, free of charge and
non-commercially. So the archive is a download of its own and never part of Ready. Every file comes from Apple's
disk image as it is; its two Mach-O pieces must carry Apple's signature.

usage: package_d3dmetal.py Game_Porting_Toolkit_VERSION.dmg [--output FOLDER]
"""
import argparse, hashlib, os, plistlib, shutil, subprocess, sys, tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
NOTICES = ROOT / 'LICENSES/third-party/apple/game-porting-toolkit'
SHARED, FRAMEWORK = 'external/libd3dshared.dylib', 'external/D3DMetal.framework'


def sha256(path):
    with open(path, 'rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def entries(lib):
    """What Ready takes from redist/lib. Every Unix half is a link to libd3dshared, whose state they share; the image's
    other ARM64 file is CrossArchitecture, Apple's x86 translator, which Ready's Wine does not use."""
    yield from (lib / SHARED, *sorted((lib / FRAMEWORK).rglob('*')))
    for link in sorted((lib / 'wine/aarch64-unix').iterdir()):
        library = lib / 'wine/aarch64-windows' / (link.stem + '.dll')
        if link.is_symlink() and link.resolve() == (lib / SHARED).resolve() and library.is_file():
            yield from (link, library)


def installed(lib):
    """Path -> line of the installed folder, as D3DMetalToolkit.digest lists it. nvngx.dll is Apple's DLSS on MetalFX
    under the name that games load, the copy that Apple's own instructions ask for."""
    lines = {}
    for path in entries(lib):
        if path.name.startswith('.'):
            continue  # the Finder's
        if path.is_symlink():
            lines[path.relative_to(lib).as_posix()] = '-> ' + os.readlink(path)
        elif path.is_file():
            lines[path.relative_to(lib).as_posix()] = sha256(path)
    metalfx = lines.get('wine/aarch64-windows/nvngx-on-metalfx.dll')
    if metalfx:
        lines['wine/aarch64-windows/nvngx.dll'] = metalfx
        lines['wine/aarch64-unix/nvngx.so'] = '-> ../../' + SHARED
    return lines


def attach(image, point):
    point.mkdir()
    subprocess.run(['hdiutil', 'attach', '-quiet', '-readonly', '-nobrowse', '-mountpoint', point, image],
                   check=True, stdin=subprocess.DEVNULL)
    return point


def pack(image, output):
    # Not TMPDIR: macOS refuses mount points on some external disks.
    with tempfile.TemporaryDirectory(dir='/private/tmp') as folder:
        folder, mounted = Path(folder), []
        try:
            mounted.append(attach(image, folder / 'image'))
            if not (mounted[-1] / 'redist').is_dir():
                inner = next(mounted[-1].glob('Evaluation*.dmg'), None) or sys.exit('No evaluation environment in this image')
                mounted.append(attach(inner, folder / 'evaluation'))
            top = mounted[-1]
            lib = top / 'redist/lib'
            for notice in NOTICES.iterdir():
                if (top / notice.name).read_bytes() != notice.read_bytes():
                    sys.exit(f'Apple changed {notice.name}: read it, then update {NOTICES}')
            for item in (FRAMEWORK, SHARED):
                subprocess.run(['codesign', '--verify', '--strict', '-R=anchor apple', lib / item], check=True)
            lines = installed(lib)
            contents = hashlib.sha256(''.join(f'{p}\t{lines[p]}\n' for p in sorted(lines)).encode()).hexdigest()
            version = plistlib.loads((lib / FRAMEWORK / 'Resources/Info.plist').read_bytes())['CFBundleShortVersionString']
            stage = folder / 'stage'
            for path in entries(lib):
                target = stage / 'redist/lib' / path.relative_to(lib)
                target.parent.mkdir(parents=True, exist_ok=True)
                if path.is_symlink():
                    target.symlink_to(os.readlink(path))
                elif path.is_file():
                    shutil.copyfile(path, target)
                    shutil.copystat(path, target)
            for notice in NOTICES.iterdir():
                shutil.copyfile(notice, stage / notice.name)
            archive = output / f'd3dmetal-{version}.tar.xz'
            names = sorted(p.relative_to(stage).as_posix() for p in stage.rglob('*') if p.is_symlink() or p.is_file())
            subprocess.run(['tar', '--no-xattrs', '--no-mac-metadata', '--uid', '0', '--gid', '0', '--uname', '', '--gname', '',
                            '--options', 'xz:compression-level=9', '-cJf', archive.resolve(), '-C', stage, *names],
                           check=True, env={**os.environ, 'COPYFILE_DISABLE': '1'})
        finally:
            for point in reversed(mounted):
                subprocess.run(['hdiutil', 'detach', '-quiet', point], check=True)
    print(f'archive  {archive}\nversion  {version}\ncontents {contents}\nsha256   {sha256(archive)}\nsize     {archive.stat().st_size}')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('image', type=Path)
    parser.add_argument('--output', type=Path, default=Path('.'))
    arguments = parser.parse_args()
    pack(arguments.image, arguments.output)
