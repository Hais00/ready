#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Assemble an ad-hoc resident engine and test deployed Qt with a separate synthetic parent."""
from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import plistlib
import shutil
import subprocess
import sys

from build_ready import require_display_client
from deploy_display_qt import install_offscreen_plugin
from test_library_process import TESTS, invoke
from test_multiprocess import ENGINE, POLICY, digest, write_json


def signed_copy(work, source, destination, expected):
    if digest(source) != expected:
        raise ValueError(f'Unexpected input {source.name}')
    invoke(work, ['codesign', '--verify', '--strict', source])
    shutil.copy2(source, destination)


def verify(work, app):
    contents = app / 'Contents'
    client, plugin = require_display_client(contents)
    for path in (client, plugin, contents / 'MacOS/ReadyEngine', contents / 'PlugIns/platforms/libqcocoa.dylib',
                 contents / 'Frameworks/libReadyResidentDisplay.dylib'):
        invoke(work, ['codesign', '--verify', '--strict', path])
        paths = invoke(work, ['otool', '-L', path]).stdout.splitlines()[1:]
        if any('/opt/homebrew' in item or '/Users/' in item for item in paths):
            raise ValueError(f'External development import in {path.name}')
    invoke(work, ['codesign', '--verify', '--deep', '--strict', app])
    rights = invoke(work, ['codesign', '-d', '--entitlements', '-', '--xml', client]).stdout
    assert not rights.strip() or not plistlib.loads(rights.encode())
    if (contents / 'MacOS/ReadySurfaceProducer').exists() or any(contents.rglob('libvk_swiftshader*')):
        raise ValueError('Lab producers may not be packaged')
    return {'client': digest(client), 'plugin': digest(plugin), 'signed': True}


def isolated_client(work, contents, model_dir):
    # No replacement or re-signing of the finished engine. Assemble a
    # disposable parent with copies of the relocated client and Qt runtime.
    app = work / 'ClientTest.app'
    target = app / 'Contents'
    (target / 'MacOS').mkdir(parents=True)
    (target / 'Resources').mkdir()
    for name in ('Frameworks', 'PlugIns', 'Resources/qml', 'Resources/qt.conf'):
        if (contents / name).exists():
            invoke(work, ['/bin/cp', '-cRp', contents / name, target / name])
    client = target / 'MacOS/ReadyLibraryClient'
    shutil.copy2(contents / 'MacOS/ReadyLibraryClient', client)
    owner = target / 'MacOS/ReadyEngine'
    invoke(work, ['clang++', '-std=c++17', '-O2', '-framework', 'CoreFoundation', '-framework', 'Security',
                  TESTS / 'library_client_metal.cpp', TESTS.parent / 'ReadyLibraryChannel.cpp', '-o', owner])
    (target / 'Info.plist').write_bytes(plistlib.dumps({'CFBundleExecutable': owner.name,
                'CFBundleIdentifier': 'app.ready.synthetic.library', 'CFBundlePackageType': 'APPL',
                'CFBundleVersion': '1', 'LSUIElement': True}))
    invoke(work, ['codesign', '--force', '--sign', '-', '--timestamp=none', app])
    invoke(work, ['codesign', '--verify', '--deep', '--strict', app])
    policy = POLICY + ' (deny file-read* file-write* (subpath "/Users") (subpath "/opt/homebrew"))'
    model_dir.mkdir(mode=0o700)
    result = subprocess.run(['/usr/bin/sandbox-exec', '-p', policy, owner, client,
                    contents / 'Resources/ReadyExternalDisplay/ReadyLibrary.qml', model_dir], cwd=model_dir,
                    env=dict(PATH='/usr/bin:/bin', HOME=str(model_dir), TMPDIR=str(model_dir) + '/'),
                    stdin=subprocess.DEVNULL, capture_output=True, timeout=40, text=True)
    if result.returncode or 'actions=' not in result.stdout:
        raise RuntimeError('Relocated Qt client failed: ' + result.stderr[-700:])
    return {k: int(v) for k, v in (s.split('=') for s in result.stdout.strip().split())}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('engine-build', 'qt', 'modules', 'swift', 'scene', 'work'):
        parser.add_argument('--' + name, type=Path, required=True)
    args = parser.parse_args()
    if sys.platform != 'darwin' or os.uname().machine != 'arm64' or not __debug__:
        parser.error('Native Apple Silicon Python with assertions is required')
    work = args.work.resolve()
    if work.is_relative_to('/Users'):
        parser.error('Choose a new private APFS directory outside /Users')
    work.mkdir(mode=0o700)
    if work.stat().st_mode & 0o077:
        raise ValueError('Private working directory required')
    out, qt, modules, swift, scene = [p.resolve(strict=True) for p in (args.engine_build, args.qt, args.modules,
                                                                      args.swift, args.scene)]
    receipts, front, proof = [json.loads((d / 'results.json').read_text()) for d in (modules, swift, scene)]
    assert not receipts['hardware'] and not receipts['incomplete'] and proof['scene']['resets'] == 1
    inputs = work / 'display'
    assets = inputs / 'ReadyExternalDisplay'
    assets.mkdir(parents=True)
    for name, dst in [('backend/ReadyGPU.dylib', assets), ('libReadyResidentDisplay.dylib', inputs)]:
        signed_copy(work, modules / name, dst / Path(name).name, receipts['receipts'][name]['sha256'])
    for path in (scene / 'scene').iterdir():
        if path.suffix in ('.qml', '.qsb', '.js') and path.is_file() and not path.is_symlink():
            shutil.copyfile(path, assets / path.name)
    signed_copy(work, scene / 'ReadyLibraryClient', inputs / 'ReadyLibraryClient', proof['client'])
    plugin = install_offscreen_plugin(inputs, qt)
    invoke(work, ['codesign', '--verify', '--strict', plugin])
    frontend = 'swift/release/libReadyLauncherUI.dylib'
    signed_copy(work, swift / frontend, work / 'libReadyLauncherUI.dylib', front['receipts'][frontend]['sha256'])
    invoke(work, [sys.executable, '-B', ENGINE / 'Host/build.py', '--backend', modules / 'backend',
                  '--vulkan', out / 'vulkan', '--pyrowave', out / 'pyrowave', '--output', work / 'build',
                  '--resident-ui', work / 'libReadyLauncherUI.dylib', '--resident-display-assets', inputs,
                  '--resident-qt', qt], timeout=600)
    app = work / 'build/ReadyEngine.app'
    report = dict(schema=1, **verify(work, app), adhoc=True, provisioned=False, windows_runtime=False)
    report['relocated'] = isolated_client(work, app / 'Contents', work / 'model')
    verify(work, app)
    write_json(work / 'results.json', report)
    print('ok ad-hoc engine, Qt deployment and isolated Apple Metal client', report['relocated'])


if __name__ == '__main__':
    main()
