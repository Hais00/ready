#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Verify that the optional Linux package preserves the existing Darwin Wine path."""

import argparse
from pathlib import Path
import subprocess
import tempfile

from test_host import HERE, OFFLINE_PROFILE


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for option in ('app', 'mingw'):
        parser.add_argument('--' + option, required=True, type=lambda s: Path(s).resolve(strict=True))
    parser.add_argument('--work', type=Path)
    args = parser.parse_args()
    owner = args.app / 'Contents/MacOS/ReadyEngine'
    server = args.app / 'Contents/Resources/Engine/wine/bin/wineserver'
    if not (args.app / 'Contents/Frameworks/libReadyLinuxResident.dylib').is_file():
        parser.error('test a resident package containing the optional Linux module')
    subprocess.run(['codesign', '--verify', '--deep', '--strict', args.app], check=True)
    sandbox = ['/usr/bin/sandbox-exec', '-p', OFFLINE_PROFILE]
    with tempfile.TemporaryDirectory(prefix='rld-', dir=args.work or '/private/tmp') as folder:
        work = Path(folder).resolve()
        prefix = work / 'prefix'
        prefix.mkdir(mode=0o700)
        env = dict(HOME=str(work), TMPDIR=str(work) + '/', PATH='/usr/bin:/bin', WINEDEBUG='-all',
                   WINEPREFIX=str(prefix), WINEARCH='win64', READY_WINE_GPU='0', READY_WINE_SCREEN='off',
                   READY_FEX_JIT_TRACE='1', WINEDLLOVERRIDES='mscoree,mshtml=d;winemenubuilder.exe=d')
        for arch, name in (('aarch64', 'arm64'), ('x86_64', 'x64')):
            program = work / (name + '.exe')
            compiler = args.mingw / f'bin/{arch}-w64-mingw32-clang'
            subprocess.run([compiler, '-Wall', '-Wextra', '-Werror', '-O2', HERE / 'tests/darwin_compatibility.c',
                            '-o', program], check=True)
            task = subprocess.run([*sandbox, owner, '--wine', program, 'two words', 'a$b'], env=env, cwd=work,
                                  start_new_session=True, stdin=subprocess.DEVNULL, capture_output=True)
            subprocess.run([*sandbox, server, '-w'], env=env, cwd=work, check=True)
            output = (task.stdout + task.stderr).decode(errors='replace').splitlines()
            expected = f'READY_DARWIN_PROBE cpu={name} page=4096 event=1 memory=52445933 args=1'
            if (task.returncode or expected not in output or
                    any(line.startswith(('READY_LINUX_LAYOUT ', 'READY_DISPLAY_LIBRARY acquired=')) for line in output) or
                    (name == 'x64' and not any(line.startswith('READY_FEX') for line in output))):
                raise ValueError(f'Darwin Wine {name} regression, status={task.returncode}')
            print(expected, flush=True)


if __name__ == '__main__':
    main()
