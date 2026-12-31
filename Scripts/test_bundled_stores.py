#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Exercise the actual store payload offline with no Homebrew, developer Python or user selector."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import tempfile
import zipfile


def check_framework(app, product):
    frameworks = app / 'Contents/Frameworks'
    framework = frameworks / f'{product}.framework'
    install_name = f'@rpath/{product}.framework/Versions/A/{product}'
    frontend = (frameworks / 'libReadyLauncherUI.dylib' if (app / 'Contents/MacOS/ReadyEngine').is_file()
                else app / 'Contents/MacOS/ready')
    linked = subprocess.check_output(['otool', '-L', frontend], text=True)
    links = {line.strip().split(' (', 1)[0] for line in linked.splitlines()[1:]
             if line[:1].isspace() and f'{product}.framework/' in line}
    assert bool(links) == framework.exists()
    if not links:
        return
    assert links == {install_name} and not framework.is_symlink()
    version = framework / 'Versions/A'
    for name in (product, 'Resources/NOTICE', 'Resources/LICENSE', 'Resources/LICENSE.MIT',
                 'Modules/module.modulemap'):
        assert (version / name).is_file()
    dependencies = subprocess.check_output(['otool', '-L', version / product], text=True)
    for line in dependencies.splitlines()[1:]:
        if line[:1].isspace():
            dependency = line.strip().split(' (', 1)[0]
            assert dependency == install_name or dependency.startswith(('/usr/lib/', '/System/Library/'))
    loader_paths = subprocess.check_output(['otool', '-l', frontend], text=True)
    assert 'path @loader_path/../Frameworks ' in loader_paths or 'path @executable_path/../Frameworks ' in loader_paths


def check_steam_framework(app, inventory):
    frameworks = app / 'Contents/Frameworks'
    support = app / 'Contents/Resources/ReadySupport'
    framework = frameworks / 'ReadySteam.framework'
    worker = support / 'Build/ReadySteamWineHost'
    frontend = (frameworks / 'libReadyLauncherUI.dylib' if (app / 'Contents/MacOS/ReadyEngine').is_file()
                else app / 'Contents/MacOS/ready')
    links = {line.strip().split(' (', 1)[0] for line in subprocess.check_output(
        ['otool', '-L', frontend], text=True).splitlines()[1:] if line[:1].isspace() and 'ReadySteam.framework/' in line}
    assert bool(links) == framework.exists()
    if not links:
        assert not (worker / 'native').exists()
        return False
    name = '@rpath/ReadySteam.framework/Versions/A/ReadySteam'
    assert links == {name} and not framework.is_symlink()
    version = framework / 'Versions/A'
    for file in ('ReadySteam', 'Modules/module.modulemap', 'Headers/ReadySteam.h'):
        assert (version / file).is_file()
    assert (support / 'LICENSES/ReadySteam/openssl/LICENSE.txt').is_file()
    for path in (version / 'ReadySteam', support / 'ReadySteamHost'):
        if not path.exists():
            continue
        for line in subprocess.check_output(['otool', '-L', path], text=True).splitlines()[1:]:
            if line[:1].isspace():
                dependency = line.strip().split(' (', 1)[0]
                assert dependency == name or dependency.startswith(('/usr/lib/', '/System/Library/'))
    if (worker / 'native').exists():
        from build_steam_wine_host import native_worker
        image = native_worker(worker, 'x86_64')
        assert image and image.is_file()
        assert (support / 'LICENSES/ReadySteam-Windows-x64/zlib/LICENSE').is_file()
        for file in (image, image.with_name('worker.json')):
            assert any(entry['path'] == file.relative_to(support).as_posix() for entry in inventory['files'])
    return True


def check(app, staged=False):
    app = app.resolve(strict=True)
    support = app / 'Contents/Resources/ReadySupport'
    tools = support / 'StoreTools'
    python = tools / 'venv/bin/python'
    scripts = support / 'StoreBridge'
    manifest = json.loads((support / 'frontend-package.json').read_text())
    assert manifest['bundledStoreTools']
    for product in ('ReadyEpic', 'ReadyXbox'):
        check_framework(app, product)
    has_steam = check_steam_framework(app, manifest)
    for entry in manifest['files']:
        path = support / entry['path']
        assert path.stat().st_size == entry['size'] and hashlib.sha256(path.read_bytes()).hexdigest() == entry['sha256'], path
    if not staged:
        subprocess.run(['codesign', '--verify', '--deep', '--strict', app], check=True)
        inventory = json.loads((tools / 'files.json').read_text())
        actual = {}
        for file in tools.rglob('*'):
            name = file.relative_to(tools).as_posix()
            if file.is_symlink():
                assert file.resolve(strict=True).is_relative_to(tools)
                actual[name] = {'target': str(file.readlink())}
            elif file.is_file() and name != 'files.json':
                actual[name] = {'sha256': hashlib.sha256(file.read_bytes()).hexdigest()}
        assert inventory == actual
    for name in ('SteamBridge','DepotDownloader','dotnet','Windows'):
        assert not (tools / name).exists(), name
    with tempfile.TemporaryDirectory(prefix='Ready offline test ') as folder:
        root = Path(folder).resolve()
        stale = root / 'Components/StoreBridge/selected.json'
        stale.parent.mkdir(parents=True)
        stale.write_text('{"kind":"stale-selector"}')
        env = dict(PATH='/usr/bin:/bin', HOME=str(root), TMPDIR=str(root) + '/', PYTHONNOUSERSITE='1',
                   PYTHONDONTWRITEBYTECODE='1', READY_DATA_ROOT=str(root), READY_STORE_TOOLS_ROOT='/missing',
                   DOTNET_CLI_TELEMETRY_OPTOUT='1', DOTNET_NOLOGO='1')
        profile = ('(version 1)(allow default)(deny network-outbound (remote ip))(deny network-inbound (local ip))'
                   '(deny file-read* (subpath "/opt/homebrew") (subpath "/usr/local") (literal "/usr/bin/python3"))'
                   '(deny file-write* (subpath ' + json.dumps(str(app)) + '))')
        def run(*cmd, request=None):
            result = subprocess.run(['/usr/bin/sandbox-exec', '-p', profile, *cmd], env=env, cwd=root,
                                    input=json.dumps(request) + '\n' if request else '', text=True,
                                    stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=60)
            if result.returncode:
                raise RuntimeError(f'{Path(cmd[0]).name} exited {result.returncode}: {result.stderr[-1000:]}')
            return result.stdout
        if not staged:
            result = json.loads(run(app / 'Contents/MacOS/ready', '--frontend-self-test', '--data-root', root))
            assert result['storeToolsSelectionValid'] and result['steamServiceAvailable']
            assert Path(result['storeToolsRoot']).samefile(tools)
            assert result['readySteamNativeAvailable'] == has_steam
            if has_steam:
                for mode in ('native', 'legacy'):
                    env['READY_STEAM_BACKEND'] = mode
                    report = json.loads(run(app / 'Contents/MacOS/ready', '--frontend-self-test', '--data-root', root))
                    assert report['readySteamFrameworkPresent'] and report['readySteamBackendMode'] == 'native'
                    assert report['steamServiceAvailable'] and not report.get('steamClassicServiceAvailable')
                del env['READY_STEAM_BACKEND']
                if (support / 'ReadySteamHost').is_file():
                    # run() uses our private directory as cwd. Keep the local
                    # socket there even if TMPDIR alone fills Darwin's sun_path.
                    env['READY_STEAM_RESIDENT_DIR'] = '.'
                    try:
                        smoke = json.loads(run(support / 'ReadySteamHost', '--self-test'))
                    finally:
                        del env['READY_STEAM_RESIDENT_DIR']
                    assert smoke['stage'] == 'self_test' and smoke['passed'] and not smoke['valveLoaded']
        result = json.loads(run(python, scripts / 'supervisor.py', scripts / 'bridge.py',
                                request={'operation': 'capabilities'}))
        assert {'amazon', 'gog'} == set(result['stores'])
        run(python, '-s', '-B', '-c', '''
import sys, os, ssl, ctypes, sqlite3, requests, certifi
from pathlib import Path
from gogdl.auth import AuthorizationManager
from gogdl.dl.managers.manager import Manager
import gogdl_xdelta3, zstandard
from nile.api.library import Library
from nile.api.session import APIHandler
from nile.cli import main
from nile.proto import sds_proto2_pb2
from Crypto.Cipher import AES
assert hasattr(os, "waitid")
assert Path(certifi.where()).is_relative_to(sys.prefix)
sys.path.insert(0,sys.argv[1])
import runtime_paths
assert runtime_paths.tools_root().samefile(sys.argv[2])
assert all(Path(p).is_relative_to(sys.prefix) for p in sys.path[1:] if p)
''', scripts, tools)
        for script in ('install_steam_wine_host.py', 'install_wine_hosted_component.py'):
            run(python, '-E', '-s', '-B', support / 'Scripts' / script, '--help')
        assert stale.read_text() == '{"kind":"stale-selector"}'
    print('Offline store self-tests passed' + (' (staged payload only)' if staged else ' (signed app and inventory)'))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('app', type=Path)
    parser.add_argument('--staged', action='store_true', help='check the payload before signing, without launching Ready')
    args = parser.parse_args()
    check(args.app, args.staged)
