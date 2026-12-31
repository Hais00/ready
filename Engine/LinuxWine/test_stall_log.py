#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Check that the stall log names the cause of known stops and leaves out what is none, without a driver."""
import argparse
import fcntl
import os
from pathlib import Path
import subprocess
import tempfile

import stall_report
from build_resident import thunk_header
from test_owner import build_fixture, check_endpoints, HERE, OFFLINE_PROFILE


def need(condition, what, text):
    if not condition:
        raise SystemExit(f'{what}\n{text[-12000:]}')


def cold_file(path):
    """512 MB that are on the disk and not in memory."""
    with open(path, 'w+b') as file:
        fcntl.fcntl(file, fcntl.F_NOCACHE, 1)
        for _ in range(64):
            file.write(os.urandom(1 << 20) * 8)
        file.flush()
        os.fsync(file.fileno())


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('root', 'wine', 'host', 'profile', 'zig'):
        parser.add_argument('--' + name, type=lambda s: Path(s).resolve(strict=True), required=True)
    parser.add_argument('--keep', type=Path, help='copy the logs there')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='st-') as name:
        work = Path(name).resolve()
        home, game, logs = work / 'home', work / 'game', work / 'logs'
        for folder in home, game, logs:
            folder.mkdir(mode=0o700)
        fixture = build_fixture(work, args.profile, fixture='stall_log.c', flags=('-I', HERE / 'vulkan'))
        thunk_header(work)
        subprocess.run([args.zig, 'cc', '-target', 'x86_64-linux-gnu.2.36', '-O2', '-pthread', '-I', HERE / 'bridge', '-I', HERE / 'vulkan',
                        '-I', work, HERE / 'tests/stall_log.c', '-o', game / 'stalls'], check=True)
        cold_file(game / 'cold')
        env = dict(PATH='/usr/bin:/bin', HOME=str(home), TMPDIR=str(work), MallocNanoZone='0')
        command = ['/usr/bin/sandbox-exec', '-p', OFFLINE_PROFILE, fixture, args.host / 'libReadyLinuxResident.dylib', args.root, args.wine, home, game]
        subprocess.run(command, env=env, check=True, timeout=120)
        need(not list(logs.iterdir()), 'files without being asked', '')
        env['READY_STALL_LOG'] = str(logs / 'run')
        subprocess.run(command, env=dict(env, STALL_TEST_LAUNCHER='1'), check=True, timeout=120)
        done = subprocess.run(command, env=env, check=True, timeout=120, capture_output=True, text=True)
        print(done.stdout, end='')
        check_endpoints(work)
        files = sorted(logs.glob('run.*.txt'))
        text = '\n'.join(f'== {f.name}\n{f.read_text()}' for f in files)
        if args.keep:
            args.keep.write_text(text)
        stops = stall_report.read(files)
        need(len(stops) == 11, f'{len(stops)} stops instead of 11: ' + ' '.join(f'{s.ms:.1f}' for s in stops), text + done.stderr)
        wait, sleep, busy, driver, short, disk, *row, slow = stops
        # The launcher before has ended in the first one. It must not shift what the others saw.
        need([s.number for s in stops[:5]] == [2, 3, 4, 5, 6], 'wrong numbers', text)
        need(all(60 < s.ms < 140 for s in stops if s not in (short, disk, *row)) and disk.ms > 60 and all(20 < s.ms < 40 for s in (short, *row)), 'wrong lengths', text)
        ended = [e for e in wait.events if e.call.startswith('futex') and e.name == 'pictures']
        need(ended and ended[-1].waker == 'waker' and ended[-1].delay < 5, 'the wait names no waker', text)
        plain = [e for e in sleep.events if e.name == 'pictures' and e.took > 100]
        need(plain and 'nanosleep' in plain[-1].call and not plain[-1].waker, 'a sleep has a waker', text)
        need('idler' not in {t.name for look in wait.looks for t in look.threads}, 'a thread asleep since long is in the way', text)
        need(sum(t.cpu for look in busy.looks for t in look.threads if t.name == 'pictures' and t.cpu) > 15, 'the work is not seen', text)
        need(any(e.call == 'vkCreateGraphicsPipelines' and e.took > 70 for e in driver.events), 'the driver is not named', text)
        need(any(t.vulkan == 'vkCreateGraphicsPipelines' and any('usleep' in frame or 'nanosleep' in frame or 'semwait' in frame for frame in t.host)
                 for look in driver.looks for t in look.threads), 'no native stack', text)
        need(any(t.name == 'server' and t.call.startswith(('nanosleep', 'clock_nanosleep')) for look in driver.looks for t in look.threads),
             'the other process is not seen', text)
        ended = [e for e in short.events if e.call.startswith('futex') and e.name == 'pictures']
        need(len(short.looks) > 2 and ended and ended[-1].waker == 'waker', 'the short wait names no waker', text)
        need(any(t.name == 'pictures' and t.fault.startswith('cold') for look in disk.looks for t in look.threads), 'the file is not named', text)
        causes = [stall_report.cause(s) for s in stops[:6]]
        need(causes == ['a wait', 'a wait', 'work of pictures', 'the driver: vkCreateGraphicsPipelines', 'a wait', 'memory from a disk: cold'],
             f'wrong causes {causes}', text)
        print(f'READY_STALL_LOG stops={len(stops)} processes={len(files)} bytes={len(text)}', *(f'{s.ms:.1f}' for s in stops))


if __name__ == '__main__':
    main()
