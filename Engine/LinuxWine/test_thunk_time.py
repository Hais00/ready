#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Measure an offline guest transition without a driver or GPU lease."""
import argparse
from pathlib import Path
import subprocess
import tempfile

from build_resident import thunk_header
from test_owner import build_fixture, check_endpoints, HERE, OFFLINE_PROFILE


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('root', 'wine', 'host', 'profile', 'zig'):
        parser.add_argument('--' + name, type=lambda s: Path(s).resolve(strict=True), required=True)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='thunk-') as name:
        work = Path(name).resolve()
        home, game = work / 'home', work / 'game'
        home.mkdir(mode=0o700)
        game.mkdir(mode=0o700)
        fixture = build_fixture(work, args.profile, fixture='thunk_time.c')
        thunk_header(work)
        subprocess.run([args.zig, 'cc', '-target', 'x86_64-linux-gnu.2.36', '-O2', '-I', HERE / 'bridge',
                        '-I', work, HERE / 'tests/thunk_time.c', '-o', game / 'measure'], check=True)
        subprocess.run(['/usr/bin/sandbox-exec', '-p', OFFLINE_PROFILE, fixture,
                        args.host / 'libReadyLinuxResident.dylib', args.root, args.wine, home, game],
                       env=dict(PATH='/usr/bin:/bin', HOME=str(home), TMPDIR=str(work), MallocNanoZone='0'),
                       check=True)
        check_endpoints(work)


if __name__ == '__main__':
    main()
