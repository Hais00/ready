#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Exercise the actual Linux Wine CreateProcess handoff without GPU or store credentials."""

import argparse
from pathlib import Path
import subprocess
import tempfile

from test_host import HERE, OFFLINE_PROFILE


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('runtime', 'mingw', 'work'):
        parser.add_argument('--' + name, type=lambda s: Path(s).resolve(strict=True), required=True)
    args = parser.parse_args()
    host = args.runtime / 'host'
    root = (args.runtime / 'rootfs').resolve(strict=True)
    wine = (args.runtime / 'wine').resolve(strict=True)
    compiler = args.mingw / 'bin/x86_64-w64-mingw32-clang'
    with tempfile.TemporaryDirectory(prefix='slot-', dir=args.work) as tmp:
        work = Path(tmp)
        for folder in ('game', 'home', 'tools'):
            (work / folder).mkdir(mode=0o700)
        for name in ('ready-child', 'ready-filter.exe'):
            target = work / 'tools' / name
            target.write_bytes((host / name).read_bytes())
            target.chmod(0o700)
        subprocess.run([compiler, '-O2', HERE / 'tests/win64_launcher.c', '-o', work / 'game/entry.exe'], check=True)
        child = b'''#include <windows.h>
#include <string.h>
#include <stdio.h>
int main(int argc, char **argv) {
    if (argc == 2) {
        HANDLE e = CreateEventA(NULL, TRUE, FALSE, "ReadyTestLifetime");
        if (!e) return 80;
        if (!strcmp(argv[1], "hold")) return WaitForSingleObject(e, 45000) == WAIT_OBJECT_0 ? 0 : 81;
        return SetEvent(e) ? 0 : 82;
    }
    if (argc != 3 || strcmp(argv[1], "two words") || strcmp(argv[2], "a$b")) return 21;
    puts("READY_SLOT_RENDERED");
    return 0;
}
'''
        subprocess.run([compiler, '-x', 'c', '-', '-o', work / 'game/draw.exe'], input=child, check=True)
        mounts = f'/home={work}/home;/opt/wine={wine}:ro;/game={work}/game:ro;/opt/ready-vulkan={work}/tools:ro'
        # No client, account or network. A live Wine server lets us verify
        # that --shared never sets a prefix-wide alternate loader rule.
        script = r"""
            set -e
            wine=/opt/wine/bin/wine
            slot=/opt/ready-vulkan/ready-child
            key='HKCU\Software\CrossOver\UseAltLoader'
            $wine reg add 'HKCU\Software\Wine\Drivers' /v Graphics /t REG_SZ /d null /f >/dev/null
            $wine 'Z:\game\draw.exe' hold &
            guard=$!
            sleep 1
            echo TEST_SHARED
            $slot --shared draw.exe /game/entry.exe 'two words' 'a$b'
            if $wine reg query "$key" /v draw >/dev/null 2>&1; then exit 87; fi
            echo TEST_MISMATCH
            $slot --shared other.exe /game/entry.exe 'two words' 'a$b'
            echo TEST_PRIVATE
            $slot draw.exe /game/entry.exe 'two words' 'a$b'
            echo TEST_EXISTING
            # Nothing takes the slot here. The helper must outlast every
            # Wine process of its family, the guard included.
            $slot draw.exe /game/entry.exe 'two words' 'a$b' &
            last=$!
            sleep 12
            kill -0 "$last" || exit 88
            $wine 'Z:\game\draw.exe' done
            wait "$guard"
            wait "$last"
            echo TEST_SUPERVISED
            /opt/wine/bin/wineserver -w
            echo TEST_DONE
        """
        run = subprocess.run(
            ['/usr/bin/sandbox-exec', '-p', OFFLINE_PROFILE, host / 'fexdarwin-run',
             '--env', 'HOME=/home', '--env', 'WINEPREFIX=/home/prefix', '--env', 'WINEARCH=win64',
             '--env', 'WINE_HOST_PAGE_SIZE=16384',
             '--env', 'WINEDEBUG=-all', '--env', 'WINEDLLOVERRIDES=winemenubuilder.exe=d;mscoree,mshtml=',
             '/bin/sh', '-c', script], cwd=work, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT, text=True, errors='replace',
            env={'PATH': '/usr/bin:/bin', 'FEXDARWIN_LKD': '1', 'FEXDARWIN_ROOT': str(root),
                 'FEXDARWIN_ROOT_RO': '1', 'FEXDARWIN_BIND': mounts})
        log = run.stdout
        for line in log.splitlines():
            if line.startswith(('TEST_', 'READY_WINE_SLOT ', 'READY_WIN64_CHILD ', 'READY_SLOT_RENDERED')):
                print(line)
        if run.returncode or 'TEST_DONE' not in log:
            print(log[-2400:])
            raise ValueError(f'Wine slot test exited with {run.returncode}')
        if 'TEST_SUPERVISED' not in log:
            raise ValueError('the helper left before the Wine processes it started')
        for case, adopted in [('SHARED', True), ('MISMATCH', False), ('PRIVATE', True), ('EXISTING', False)]:
            block = log.split('TEST_' + case + '\n', 1)[1].partition('TEST_')[0]
            if (block.count('READY_WINE_SLOT child=accepted') != int(adopted) or
                    block.count('READY_SLOT_RENDERED') != 1 or block.count('READY_WIN64_CHILD exit=0') != 1):
                raise ValueError('incorrect child route or duplicate launch in ' + case)
        print('Private and shared child handoffs, unmatched request and existing filter fallback passed')


if __name__ == '__main__':
    main()
