#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Sign a staged Ready bundle inside out and seal the final store inventory."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess


# The renderer in a title's own process (Sources/ReadyLauncher/Play/NativeInProcess.swift): the renderer,
# the client library for a program with the present macOS ABI, and the translator of the Linux drivers.
# Titles of other makers load the first two, so they need a signature even in an ad hoc copy.
IN_PROCESS = ('Frameworks/ReadyNativeLocal.dylib', 'Frameworks/ReadyModernGPUClient.dylib', 'Helpers/ready-elf-aot')


def sign_in_process(contents, codesign):
    there = [name for name in IN_PROCESS if (contents / name).is_symlink() or (contents / name).exists()]
    if not there:
        return
    if len(there) != len(IN_PROCESS) or any((contents / name).is_symlink() or not (contents / name).is_file() for name in there):
        raise ValueError('Incomplete in-process renderer: ' + ', '.join(sorted(set(IN_PROCESS) - set(there)) or there))
    for name in IN_PROCESS:
        subprocess.run([*codesign, contents / name], check=True)
        subprocess.run(['/usr/bin/codesign', '--verify', '--strict', contents / name], check=True)


def sign(app, identity, resident):
    contents = app / 'Contents'
    support = contents / 'Resources/ReadySupport'
    tools = support / 'StoreTools'
    if not (tools / 'runtime.json').is_file():
        raise ValueError('Missing store runtime')
    codesign = ['/usr/bin/codesign', '--force', '--sign', identity, '--timestamp=none']
    entries = {}
    for path in sorted(tools.rglob('*')):
        relative = path.relative_to(tools).as_posix()
        if path.is_symlink():
            if not path.resolve(strict=True).is_relative_to(tools.resolve(strict=True)):
                raise ValueError('External link in ' + relative)
            entries[relative] = {'target': str(path.readlink())}
        elif path.is_file() and relative != 'files.json':
            with path.open('rb') as f:
                magic = f.read(4)
            if magic in (b'\xcf\xfa\xed\xfe', b'\xca\xfe\xba\xbe', b'\xca\xfe\xba\xbf'):
                subprocess.run([*codesign, path], check=True)
            entries[relative] = {'sha256': hashlib.sha256(path.read_bytes()).hexdigest()}
    (tools / 'files.json').write_text(json.dumps(entries, indent=2, sort_keys=True) + '\n')
    if resident:
        subprocess.run([*codesign, contents / 'Frameworks/libReadyLauncherUI.dylib'], check=True)
    sign_in_process(contents, codesign)
    ready_steam_framework = contents / 'Frameworks/ReadySteam.framework'
    if ready_steam_framework.exists():
        subprocess.run([*codesign, ready_steam_framework / 'Versions/A/ReadySteam'], check=True)
        subprocess.run([*codesign, ready_steam_framework], check=True)
    for name in ('ReadyEpic', 'ReadyXbox'):
        framework = contents / f'Frameworks/{name}.framework'
        if framework.exists():
            subprocess.run([*codesign, framework / 'Versions/A' / name], check=True)
            subprocess.run([*codesign, framework], check=True)
    invites = contents / 'MacOS/ReadyEpicInvites'
    if invites.is_file():
        subprocess.run([*codesign, contents / 'Frameworks/libEOSSDK-Mac-Shipping.dylib'], check=True)
        subprocess.run([*codesign, '--identifier', 'app.ready.epic.invites', invites], check=True)
    ready_steam_host = support / 'ReadySteamHost'
    if ready_steam_host.is_file():
        subprocess.run([*codesign, ready_steam_host], check=True)
    for name in ('ReadyWebVideo', 'ReadyWebRaster', 'ReadyWebGL', 'ReadyWebGPU', 'ReadyNativeGPU'):
        helper = contents / 'MacOS' / name
        if helper.is_file():
            subprocess.run([*codesign, helper], check=True)
    recorder = contents / 'MacOS/ReadyRecorder'
    if recorder.is_file():
        subprocess.run([*codesign, recorder], check=True)
    subprocess.run([*codesign, '--identifier', 'app.ready.sensors', contents / 'MacOS/ReadySensorsHelper'], check=True)
    preserve = ['--preserve-metadata=entitlements,identifier'] if resident else []
    subprocess.run([*codesign, *preserve, app], check=True)
    subprocess.run(['/usr/bin/codesign', '--verify', '--deep', '--strict', app], check=True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('app', type=Path)
    parser.add_argument('--identity', required=True)
    args = parser.parse_args()
    sign(args.app, args.identity, (args.app / 'Contents/MacOS/ReadyEngine').is_file())
