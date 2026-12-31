#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Build the pinned macOS arm64 host for isolated Linux x86-64 compatibility tests."""

import argparse
import hashlib
import json
import os
import platform
import shutil
import subprocess
import tempfile
from pathlib import Path


HERE = Path(__file__).resolve().parent
CORE_SUBMODULES = ('fmt', 'xxhash', 'unordered_dense', 'range-v3')


def git(tree, *arguments):
    return subprocess.check_output(['git', '-C', tree, *arguments], text=True).strip()


def pinned_checkout(tree, lock):
    tree.parent.mkdir(parents=True, exist_ok=True)
    if not tree.exists():
        with tempfile.TemporaryDirectory(prefix='.fetch-', dir=tree.parent) as temp:
            source = Path(temp) / 'source'
            source.mkdir()
            git(source, 'init', '--quiet')
            git(source, 'fetch', '--depth=1', lock['git'], lock['commit'])
            git(source, 'checkout', '--detach', 'FETCH_HEAD')
            source.rename(tree)
    if git(tree, 'rev-parse', 'HEAD') != lock['commit']:
        raise SystemExit(f'{tree.name}: source does not match the pinned revision')


def stage_network(lkd, host_lock):
    # LKD uses these two host calls for socket connections and sends,
    # including nonblocking calls, write and sendmmsg.
    header = HERE.parent / "Host/ReadyWineNetworkSocket.h"
    if hashlib.sha256(header.read_bytes()).hexdigest() != host_lock["networkPolicySHA256"]:
        raise SystemExit("Unexpected Wine network policy digest")
    source = lkd / "src/net"
    shutil.copyfile(header, source / header.name)
    prologue = '#define __APPLE_USE_RFC_3542 1\n#include "ReadyWineNetworkSocket.h"\n'
    for name, old, new in [
        ("socket.c", ": connect(h->fd, h->sa, h->len)", ": ready_wine_network_connect(h->fd, h->sa, h->len)"),
        ("sockmsg.c", "c->r = sendmsg(c->fd, c->m, c->flags)", "c->r = ready_wine_network_sendmsg(c->fd, c->m, c->flags)"),
    ]:
        path = source / name
        contents = path.read_text()
        if contents.count(old) != 1:
            raise SystemExit(f"Unexpected pinned LKD socket implementation in {name}")
        path.write_text(prologue + contents.replace(old, new))


def build_core(tree, revision, jobs):
    # Match the release configuration in the pinned fexdarwin/scripts/build.sh.
    # Stage two links these *archives by path*. A Homebrew config package
    # satisfies find_package but leaves Ninja without the local fmt target.
    core = tree / 'fexdarwin/build/fexcore'
    flags = ['-DCMAKE_DISABLE_FIND_PACKAGE_' + package + '=ON' for package in CORE_SUBMODULES]
    flags.extend('-D' + option + '=OFF' for option in (
        'ENABLE_LTO', 'ENABLE_FEX_ALLOCATOR', 'ENABLE_JEMALLOC_GLIBC_ALLOC',
        'BUILD_TESTING', 'BUILD_THUNKS', 'BUILD_FEXCONFIG', 'ENABLE_CCACHE',
        'ENABLE_GDB_SYMBOLS', 'ENABLE_ASSERTIONS', 'ENABLE_OFFLINE_TELEMETRY'))
    subprocess.run(['cmake', '-G', 'Ninja', '-S', tree / 'fex', '-B', core,
                    '-DCMAKE_BUILD_TYPE=Release', '-DCMAKE_C_COMPILER=/usr/bin/clang',
                    '-DCMAKE_CXX_COMPILER=/usr/bin/clang++', '-DCMAKE_OSX_DEPLOYMENT_TARGET=15.0',
                    f'-DOVERRIDE_VERSION=FEX-{revision[:9]}-darwin', f'-DOVERRIDE_HASH={revision}',
                    *flags], check=True)
    subprocess.run(['ninja', '-C', core, '-j', str(jobs), 'FEXCore', 'FEXCore_Base',
                    'JemallocDummy', 'cephes_128bit', 'softfloat_3e', 'fmt', 'xxhash'], check=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--work', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--jobs', type=int, default=4, choices=range(1, 17), metavar='1–16')
    args = parser.parse_args()
    if (platform.system(), platform.machine()) != ('Darwin', 'arm64'):
        parser.error('the Linux guest host requires macOS on Apple Silicon')

    lock = json.loads((HERE / 'source.json').read_text())['host']
    tree = args.work.resolve() / 'voile-lkd' / lock['commit']
    pinned_checkout(tree, lock)
    git(tree, 'submodule', 'update', '--init', '--depth=1', '--', 'fex')
    # The Darwin core-only build does not use the Linux test binaries or disassemblers.
    git(tree / 'fex', 'submodule', 'update', '--init', '--depth=1', '--jobs', str(args.jobs),
        '--', *('External/' + package for package in CORE_SUBMODULES))
    if git(tree / 'fex', 'rev-parse', 'HEAD') != lock['fexSubmodule'] or git(tree, 'status', '--porcelain'):
        raise SystemExit('the Linux host and its submodules must match their clean pinned revisions')

    env = dict(os.environ, JOBS=str(args.jobs), FEX_SRC=str(tree / 'fex'), BUILD_TYPE='Release', ASSERTIONS='OFF')
    build_core(tree, lock['fexSubmodule'], args.jobs)
    host_build = tree / 'fexdarwin/build/host'
    with tempfile.TemporaryDirectory(prefix='.ready-host-network-', dir=args.work.resolve()) as temp:
        lkd = Path(temp) / 'lkd'
        shutil.copytree(tree / 'lkd', lkd, symlinks=True, ignore=shutil.ignore_patterns('build', 'build.configure.log'))
        stage_network(lkd, lock)
        subprocess.run([lkd / 'build.sh', 'lkd'], cwd=tree, env=env, check=True)
        subprocess.run(['cmake', '-G', 'Ninja', '-S', tree / 'fexdarwin', '-B', host_build,
                        '-DCMAKE_BUILD_TYPE=Release', '-DFEX_ASSERTIONS=OFF',
                        '-DCMAKE_C_COMPILER=/usr/bin/clang', '-DCMAKE_CXX_COMPILER=/usr/bin/clang++',
                        f'-DLKD_DIR={lkd}', f'-DLKD_LIB={lkd / "build/lib/liblkd.a"}'], check=True)
        subprocess.run(['ninja', '-C', host_build, '-j', str(args.jobs)], check=True)
    host = host_build / 'fexdarwin-run'
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='.ready-linux-host-', dir=output) as temp:
        stage = Path(temp)
        executable = stage / 'fexdarwin-run'
        shutil.copy2(host, executable)
        shutil.copy2(tree / 'LICENSE', stage / 'LICENSE')
        shutil.copy2(tree / 'NOTICE', stage / 'NOTICE')
        with (stage / 'NOTICE').open('a') as notices:
            for path in [tree / 'lkd/NOTICE', *sorted((tree / 'lkd/src').rglob('NOTICE'))]:
                notices.write(f'\n{path.relative_to(tree)}\n{path.read_text()}\n')
            external = tree / 'fex/External'
            for package in (*CORE_SUBMODULES, 'cephes', 'tiny-json'):
                path = external / package / ('LICENSE.txt' if package == 'range-v3' else 'LICENSE')
                revision = git(path.parent, 'rev-parse', 'HEAD')
                notices.write(f'\n{path.relative_to(tree)} ({revision})\n{path.read_text()}\n')
            softfloat = external / 'SoftFloat-3e/include/SoftFloat-3e/softfloat.h'
            notice, end, _ = softfloat.read_text().partition('*/')
            if not end or 'Redistribution' not in notice:
                raise SystemExit('missing SoftFloat notice')
            notices.write(f'\n{softfloat.relative_to(tree)}\n{notice}{end}\n')
        shutil.copy2(tree / 'fex/LICENSE', stage / 'FEX-LICENSE')
        with executable.open('rb') as binary:
            digest = hashlib.file_digest(binary, 'sha256').hexdigest()
        receipt = stage / 'build.json'
        receipt.write_text(json.dumps({**lock, 'sha256': digest}, indent=2) + '\n')
        for name in ('fexdarwin-run', 'LICENSE', 'NOTICE', 'FEX-LICENSE', 'build.json'):
            (stage / name).replace(output / name)
    print(output / 'fexdarwin-run')


if __name__ == '__main__':
    main()
