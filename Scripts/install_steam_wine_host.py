#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Install the Ready worker with native C++ and separately acquired Valve components."""
import argparse
import fcntl
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import shutil
import stat
import tempfile
import urllib.request
from urllib.parse import urlsplit
import zipfile

from build_steam_wine_host import client_abi, install_component, native_worker, sha
from ready_runtime_document import load_runtime_document


# The SteamCMD package supplies the ABI with the cached-login entry points.
VALVE_PACKAGE = 'https://client-update.akamai.steamstatic.com/steamcmd_bins_win32.zip.7ae579f513787b332395a86b4515b400c2f57eaa'
VALVE_SHA256 = '89af5e9c4a781f4849544fe6194f3681af6f8f9d89ced3a9dfa58bf9dd14041a'
DOTNET_VERSION = '10.0.15'
WINDOWS_INPUTS = {
    'x86_64': ('x64', '06f0bedd59ae4ac722ada805a6d6bbf605bcdc790c71f59b7003878072902b5cde5dec8c40c0baa81192660d4748e9d79afdbdcb0c0ea9d6b821d0a044c4c6dd',
               ('steamclient64.dll', 'tier0_s64.dll', 'vstdlib_s64.dll')),
    'x86': ('x86', '184be357a27891e80d57737be8ef4749945ee958e6a3faf7d57b867fc6e1938db3d86c7b525b92393a7ffae3af5322a039410ce71b0a11475cd326fb2fbb903f',
            ('steamclient.dll', 'tier0_s.dll', 'vstdlib_s.dll')),
}


def download(url, destination, algorithm, expected):
    digest = hashlib.new(algorithm)
    size = 0
    with urllib.request.urlopen(url, timeout=30) as source, destination.open('xb') as target:
        final = urlsplit(source.geturl())
        if final.scheme != 'https' or final.hostname != urlsplit(url).hostname:
            raise ValueError('Unexpected package source')
        while True:
            block = source.read(1024 * 1024)
            if not block:
                break
            size += len(block)
            if size > 64 * 1024 * 1024:
                raise ValueError('Dependency archive is too large')
            digest.update(block)
            target.write(block)
    if digest.hexdigest() != expected:
        raise ValueError('Dependency archive digest mismatch')


def extract(archive, destination, selected=None):
    destination.mkdir(mode=0o700)
    with zipfile.ZipFile(archive) as source:
        members = source.infolist() if selected is None else [source.getinfo(name) for name in selected]
        paths = set()
        for member in members:
            name = member.filename
            path = PurePosixPath(name)
            kind = stat.S_IFMT(member.external_attr >> 16)
            if (not path.parts or path.is_absolute() or '..' in path.parts or '\\' in name
                    or kind not in (0, stat.S_IFDIR, stat.S_IFREG) or path in paths):
                raise ValueError('Unsafe dependency archive entry')
            paths.add(path)
        if sum(member.file_size for member in members) > 160 * 1024 * 1024:
            raise ValueError('Dependency payload is too large')
        for member in members:
            source.extract(member, destination)


def publish_dependency(staged, target):
    if target.is_symlink():
        raise ValueError('Dependency location is a symlink')
    if not target.exists():
        staged.rename(target)
        return

    def inventory(root):
        files = {}
        for path in root.rglob('*'):
            if path.is_symlink():
                raise ValueError('Unexpected dependency alias')
            if path.is_file():
                files[path.relative_to(root)] = sha(path)
        return files

    if not target.is_dir() or inventory(staged) != inventory(target):
        raise ValueError('Existing dependency differs from the verified package')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('state-root', 'worker', 'wine-config', 'wine-binary', 'wine-server'):
        parser.add_argument('--' + name, type=Path, required=True)
    parser.add_argument('--architecture', choices=WINDOWS_INPUTS, default='x86_64')
    args = parser.parse_args()
    arch, _, client_files = WINDOWS_INPUTS[args.architecture]
    out = args.worker / 'host'
    guardian = args.worker / 'ready-steam-wine-guardian'
    if not os.access(guardian, os.X_OK) or native_worker(args.worker,args.architecture) is None:
        parser.error('The native ReadySteam worker or guardian is missing')
    # Resolve before downloading dependencies. The builder repeats the
    # check when it binds the component to the exact executable hashes.
    config = load_runtime_document(args.wine_config)
    if config.get('pathFormat') == 'ready-app-relative-v1' and (
            args.wine_binary.resolve(strict=True) != Path(config['wine']) or
            args.wine_server.resolve(strict=True) != Path(config['wineServer'])):
        parser.error('The selected Wine pair does not match the resident application')
    components = args.state_root.resolve(strict=True) / 'Components/SteamWineHost'
    components.mkdir(mode=0o700, parents=True, exist_ok=True)
    if components.resolve(strict=True) != components:
        raise ValueError('Component directory is aliased')
    lock = os.open(components / '.provision.lock', os.O_RDWR | os.O_CREAT | os.O_NOFOLLOW, 0o600)
    try:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        dependencies = components / 'Dependencies'
        dependencies.mkdir(mode=0o700, exist_ok=True)
        if dependencies.is_symlink():
            raise ValueError('Dependency directory is aliased')
        with tempfile.TemporaryDirectory(prefix='.fetch-', dir=dependencies) as work:
            work = Path(work)
            download(VALVE_PACKAGE, work / 'valve.zip', 'sha256', VALVE_SHA256)
            extract(work / 'valve.zip', work / 'valve', client_files)
            _, _, cached_login = client_abi(work / 'valve', args.architecture)
            if args.architecture == 'x86_64' and not cached_login:
                raise ValueError('Valve package lacks the required login interface')
            client = dependencies / f'valve-steamcmd-1769731548-{arch}'
            publish_dependency(work / 'valve', client)
            report = install_component(runtime=None, client=client, wine_config=args.wine_config,
                state_root=args.state_root, architecture=args.architecture, out=out, guardian=guardian,
                wine_binary=args.wine_binary, wine_server=args.wine_server)
            print(json.dumps(report))
    finally:
        os.close(lock)


if __name__ == '__main__':
    main()
