#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Offline WSD audio test. Use --cpu-only for a silent test of alignment.
Other runs play a quiet, brief tone on the default output.

Run on macOS with TMPDIR on a volume with room for a temporary prefix. Pass
--app and --zig for an x86-64 memfd client, --app and --wine-cc for WinMM and XAudio2.
No GPU lease, store, network access, visible window or microphone is needed.
"""

import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

from test_host import HERE, READY, OFFLINE_PROFILE, wait_for_guest
from test_window import build_window_probe, wait_for_display_socket


def check_peer(probe, work, host, command, resident, expected, env=None):
    sockets = work / 'wsd'
    sockets.mkdir(mode=0o700, exist_ok=True)
    if len(os.fsencode(sockets / 'wsd.sock')) >= 104:
        raise ValueError('choose a shorter temporary directory for the WSD socket')
    mode = '--audio-resident' if resident else '--audio'
    with (work / 'server.log').open('w+') as log, (work / 'lease').open('w+b') as lease:
        server = subprocess.Popen([probe, sockets, host, mode], stdin=subprocess.PIPE, stdout=log, stderr=log,
                                  env=dict(os.environ, READY_WSD_AUDIO_VERIFY='1'))
        try:
            wait_for_display_socket(server, sockets)
            task = subprocess.Popen(command, env=env, stdin=lease, stdout=subprocess.PIPE,
                                    stderr=subprocess.PIPE, text=True)
            # A cold Wine prefix populates both System32 and SysWOW64.
            out, errors = wait_for_guest(task, timeout=600 if expected == 'READY_WAVEOUT_OK' else 30)
        finally:
            server.stdin.close()
            server.wait(timeout=10)
            (sockets / 'wsd.sock').unlink(missing_ok=True)
        log.seek(0)
        trace = log.read()
        if server.returncode or task.returncode or expected not in out:
            raise RuntimeError(f'WSD server={server.returncode}, client={task.returncode}\n{out}{errors}{trace}')
        # The synthetic producer writes float PCM, WinMM sends signed 16-bit.
        fmt, frames = (1, 12000) if expected == 'READY_WAVEOUT_OK' else (4, 9600)
        counts = re.findall(rf'READY_WSD_AUDIO format={fmt} rate=48000 channels=2 rendered=(\d+) signal=1', trace)
        if not counts or max(map(int, counts)) != frames:
            raise RuntimeError('unexpected stereo frame count or missing signal in the callback\n' + trace)
        print(f'{expected} ({mode}, {frames} rendered stereo frames, signal detected)')
        if expected == 'READY_WAVEOUT_OK':
            mixes = re.findall(r'READY_WSD_AUDIO format=4 rate=48000 channels=2 rendered=(\d+) signal=1', trace)
            if 'READY_XAUDIO2_OK' not in out or not mixes or max(map(int, mixes)) < frames:
                raise RuntimeError('missing XAudio2 mix in the callback\n' + trace)
            print(f'READY_XAUDIO2_OK ({mode}, floating-point mix, signal detected)')


def check_guest(args, work, probe):
    contents = args.app.resolve(strict=True) / 'Contents'
    host = contents / 'Helpers/ReadyLinuxGuestHost'
    support = contents / 'Resources/ReadySupport'
    runtime = support / 'LinuxWine'
    home = work / 'home'
    home.mkdir(mode=0o700)
    sockets = work / 'wsd'
    # Standalone FEX and the resident module have independent IPC lifetimes.
    # The former can leave its host-side sockets until scratch cleanup.
    scratch = work / 'tmp'
    scratch.mkdir(mode=0o700)
    env = dict(PATH='/usr/bin:/bin', TMPDIR=str(scratch) + '/', FEXDARWIN_LKD='1',
               FEXDARWIN_ROOT=str(runtime / 'rootfs'), FEXDARWIN_ROOT_RO='1',
               FEXDARWIN_SUPERVISOR_PID=str(os.getpid()),
               FEXDARWIN_BIND=f'/home={home};/run/obelisk={sockets}:ro')
    run = ['/usr/bin/sandbox-exec', '-p', OFFLINE_PROFILE, support / 'Build/ReadySessionHost', '--', host]
    if args.zig:
        command = [args.zig, 'cc', '-target', 'x86_64-linux-gnu.2.36', '-Wall', '-Wextra', '-Werror', '-O2',
                   HERE / 'tests/wsd_audio_probe.c', '-o', home / 'wsd-audio']
        subprocess.run(command, check=True)
        check_peer(probe, work, host, [*run, '/home/wsd-audio', '/run/obelisk/wsd.sock'],
                   True, 'READY_WSD_AUDIO_OK', env)
    if args.wine_cc:
        subprocess.run([args.wine_cc, '-Wall', '-Wextra', '-Werror', '-O2', HERE / 'tests/wine_audio_probe.c',
                        '-o', home / 'audio.exe', '-lwinmm', '-lxaudio2_9', '-lole32'], check=True)
        env['FEXDARWIN_BIND'] += f';/opt/wine={runtime}/wine:ro'
        for pair in ('HOME=/home', 'USER=user', 'LOGNAME=user', 'LC_CTYPE=C.UTF-8', 'WINEPREFIX=/home/prefix',
                     'WINEARCH=win64', 'WINE_HOST_PAGE_SIZE=16384', 'WINEDEBUG=-all',
                     'WINE_OBELISK_SOCKET=/run/obelisk/wsd.sock',
                     'WINEDLLOVERRIDES=winemenubuilder.exe=d;mscoree,mshtml='):
            run.extend(['--env', pair])
        script = (r"/opt/wine/bin/wine reg add 'HKCU\Software\Wine\Drivers' /v Graphics /t REG_SZ /d obelisk /f"
                  r" && /opt/wine/bin/wine 'Z:\home\audio.exe'; result=$?; "
                  r'/opt/wine/bin/wineserver -w; exit "$result"')
        check_peer(probe, work, host, [*run, '/bin/sh', '-c', script], False, 'READY_WAVEOUT_OK', env)
        if args.resident:
            from test_owner import build_fixture, check_endpoints
            owner = build_fixture(work, contents / 'embedded.provisionprofile')
            for name in ('game', 'family', 'resident'):
                (work / name).mkdir(mode=0o700)
            shutil.copyfile(home / 'audio.exe', work / 'game/audio.exe')
            env = dict(PATH='/usr/bin:/bin', HOME=str(work / 'resident'), TMPDIR=str(work) + '/', MallocNanoZone='0')
            run = ['/usr/bin/sandbox-exec', '-p', OFFLINE_PROFILE, owner,
                   contents / 'Frameworks/libReadyLinuxResident.dylib', runtime / 'rootfs', runtime / 'wine',
                   work / 'resident', work / 'game', sockets, work / 'family', 'audio']
            check_peer(probe, work, owner, run, True, 'READY_WAVEOUT_OK', env)
            check_endpoints(work)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--cpu-only', action='store_true', help='only test the ring and simulated audio unit')
    parser.add_argument('--app', type=Path, help='Ready.app with the bundled Linux runtime and session host')
    parser.add_argument('--zig', type=Path, help='Zig compiler for the Linux memfd client')
    parser.add_argument('--wine-cc', type=Path, help='x86_64-w64-mingw32-gcc or equivalent')
    parser.add_argument('--resident', action='store_true', help='also sign and test a 4 KiB owner using the app profile')
    parser.add_argument('--work', type=Path, help='short parent directory for temporary output')
    args = parser.parse_args()
    if args.cpu_only and (args.app or args.zig or args.wine_cc or args.resident):
        parser.error('--cpu-only uses a synthetic audio source and sink')
    if (args.zig or args.wine_cc) and not args.app:
        parser.error('guest checks require --app')
    if args.resident and not args.wine_cc:
        parser.error('--resident requires --wine-cc')
    with tempfile.TemporaryDirectory(dir=args.work, prefix='wsd-') as tmp:
        work = Path(tmp).resolve()
        os.environ.setdefault('ZIG_GLOBAL_CACHE_DIR', str(work / 'zig-global'))
        os.environ.setdefault('ZIG_LOCAL_CACHE_DIR', str(work / 'zig-local'))
        flags = ['xcrun', 'clang', '-std=gnu11', '-O1', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined']
        subprocess.run([*flags, '-I', READY / 'Sources/ReadyHostedView', HERE / 'tests/audio_ring_test.c',
                        '-o', work / 'ring'], check=True)
        subprocess.run([work / 'ring'], check=True)
        counters = READY / 'Sources/ReadyTelemetry'
        subprocess.run([*flags, '-fobjc-arc', '-fblocks', '-I', READY / 'Sources/ReadyHostedView',
                        '-I', counters / 'include', HERE / 'tests/audio_alignment.m', counters / 'ReadyTelemetry.c',
                        '-framework', 'AudioToolbox', '-framework', 'AVFoundation', '-framework', 'Foundation',
                        '-o', work / 'alignment'], check=True)
        subprocess.run([work / 'alignment', work / 'clock'], check=True, env=dict(os.environ, READY_AV_SYNC='1'))
        if args.cpu_only:
            return
        probe, client = work / 'server', work / 'client'
        build_window_probe(probe)
        subprocess.run([*flags, HERE / 'tests/wsd_audio_probe.c', '-o', client], check=True)
        check_peer(probe, work, client, [client, work / 'wsd/wsd.sock'], False, 'READY_WSD_AUDIO_OK')
        if args.zig or args.wine_cc:
            check_guest(args, work, probe)


if __name__ == '__main__':
    main()
