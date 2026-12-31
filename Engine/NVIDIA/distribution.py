#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""What of NVIDIA's driver an app may carry, and in which state (Docs/NVIDIA_DRIVER.md).

NVIDIA's licence allows redistribution of the Linux driver when its binary files are not
modified and every recipient gets the licence. So an engine payload has:
  - NVIDIA's libraries, firmware, profiles and DLSS core exactly as published (source.json);
  - NVIDIA's licence beside them, and the notices of the open modules, glibc and libdrm;
  - no proprietary kernel module: it links NVIDIA's object files with Ready's patches.

usage: distribution.py [--prepare] ENGINE    (ENGINE: Contents/Resources/Engine of an app)
"""
import argparse, hashlib, json, shutil
from pathlib import Path

HERE = Path(__file__).resolve().parent
LICENSES = HERE.parents[1] / 'LICENSES'
DRIVER, NGX, PROFILE = 'linux/nvidia', 'windows/ngx', 'linux-gpu-profile.conf'
STUBS = ('libdl.so.2', 'libpthread.so.0', 'librt.so.1')  # glibc, named by NVIDIA's libraries
OTHERS = {f'lib/{name}' for name in (*STUBS, 'libdrm.so.2', 'libdrm-LICENSE', 'glibc-LICENSE')}


def digest(path):
    result = hashlib.sha256()
    with path.open('rb') as stream:
        for block in iter(lambda: stream.read(1 << 20), b''):
            result.update(block)
    return result.hexdigest()


def notices(engine):
    """Destination: source. NVIDIA's own licence is repeated where only its DLLs are."""
    driver = engine / DRIVER
    return {engine / NGX / 'LICENSE': driver / 'LICENSE',
            driver / 'modules/LICENSE': LICENSES / 'third-party/nvidia/open-gpu-kernel-modules-COPYING.txt',
            driver / 'lib/glibc-LICENSE': LICENSES / 'LGPL-2.1.txt'}


def prepare(engine):
    """Leave out what may not be passed on and add the notices. Files are replaced, never written
    through: a payload shares its files with the build by hard links."""
    engine = Path(engine)
    for module in (engine / DRIVER / 'modules').glob('*-prop.ko'):
        module.unlink()
    profile = engine / PROFILE
    text = profile.read_text()
    kept = ''.join(line for line in text.splitlines(True) if not line.startswith('nvidia.proprietary.'))
    if kept != text:
        profile.unlink()
        profile.write_text(kept)
    for target, source in notices(engine).items():
        if target.parent.is_dir():
            target.unlink(missing_ok=True)
            shutil.copyfile(source, target)


def problems(engine):
    engine = Path(engine)
    lock, driver, found = json.loads((HERE / 'source.json').read_text()), engine / DRIVER, []
    pins = {driver / name: value for name, value in lock['shipped'].items()}
    pins.update({engine / NGX / name: value for name, value in lock['ngx']['files'].items()})
    for path, value in pins.items():
        if path.is_symlink() or not path.is_file():
            found.append(f'missing: {path.relative_to(engine)}')
        elif digest(path) != value:
            found.append(f'not as NVIDIA published it: {path.relative_to(engine)}')
    for folder in ('lib', 'firmware', 'share'):
        for path in (driver / folder).rglob('*'):
            if path.is_file() and not path.is_symlink() and path not in pins and str(path.relative_to(driver)) not in OTHERS:
                found.append(f'not in source.json: {path.relative_to(engine)}')
    found += [f'may not be passed on: {path.relative_to(engine)}' for path in (driver / 'modules').glob('*-prop.ko')]
    if (engine / PROFILE).is_file() and 'nvidia.proprietary.' in (engine / PROFILE).read_text():
        found.append(f'{PROFILE} names the proprietary modules')
    for target, source in notices(engine).items():
        if source.is_file() and (not target.is_file() or target.read_bytes() != source.read_bytes()):
            found.append(f'missing notice: {target.relative_to(engine)}')
    return found


def check(engine):
    found = problems(engine)
    if found:
        raise ValueError('NVIDIA driver files: ' + '; '.join(found))


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('engine', type=Path)
    parser.add_argument('--prepare', action='store_true', help='first remove and add what the licences ask for')
    args = parser.parse_args()
    if args.prepare:
        prepare(args.engine)
    found = problems(args.engine)
    print('\n'.join(found) or 'NVIDIA driver files: unmodified, with their licences')
    return bool(found)


if __name__ == '__main__':
    raise SystemExit(main())
