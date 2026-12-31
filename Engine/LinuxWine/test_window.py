#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Check Linux guest presentation and input inside an existing AppKit window."""

import argparse
from contextlib import closing
import os
import select
import subprocess
import tempfile
import time
from pathlib import Path

from test_host import HERE, OFFLINE_PROFILE, READY, wait_for_guest


def build_window_probe(output):
    sources = READY / 'Sources/ReadyHostedView'
    subprocess.run(['xcrun', 'clang', '-fobjc-arc', '-fblocks', '-O2', '-Wall', '-I', sources / 'include',
                    HERE / 'tests/window_probe.m', sources / 'ReadyLinuxGameView.m', sources / 'ReadyLinuxAudio.m',
                    '-framework', 'AudioToolbox', '-framework', 'AVFoundation', '-framework', 'AppKit',
                    '-framework', 'QuartzCore', '-framework', 'Metal', '-o', output], check=True)


def wait_for_display_socket(view, sockets, name='wsd.sock'):
    deadline = time.monotonic() + 8
    fd = os.open(sockets, os.O_RDONLY | os.O_DIRECTORY)
    try:
        with closing(select.kqueue()) as queue:
            watch = select.kevent(fd, filter=select.KQ_FILTER_VNODE, flags=select.KQ_EV_ADD | select.KQ_EV_CLEAR,
                                  fflags=select.KQ_NOTE_WRITE)
            queue.control([watch], 0, 0)
            while True:
                if (sockets / name).is_socket():
                    return
                if view.poll() is not None:
                    raise RuntimeError(f'the embedded window exited ({view.returncode})')
                remaining = deadline - time.monotonic()
                if remaining <= 0 or not queue.control(None, 1, remaining):
                    break
    finally:
        os.close(fd)
    raise RuntimeError('the embedded display socket did not start')


def check_resident_input(zig, session_host, launcher, env, home, lease, view_log):
    executable = home / 'wsd-input'
    subprocess.run([zig.resolve(strict=True), 'cc', '-target', 'x86_64-linux-gnu.2.36', '-Wall', '-Wextra',
                    '-Werror', HERE / 'tests/wsd_input_probe.c', '-o', executable], check=True, timeout=60)
    task = subprocess.Popen(['/usr/bin/sandbox-exec', '-p', OFFLINE_PROFILE, session_host, '--', launcher,
                             '/home/wsd-input'], env=env, stdin=lease, stdout=subprocess.PIPE,
                            stderr=subprocess.PIPE, text=True)
    try:
        stdout, stderr = wait_for_guest(task)
    except subprocess.TimeoutExpired as error:
        view_log.seek(0)
        raise SystemExit(f'guest input probe timed out\n{view_log.read()}') from error
    view_log.seek(0)
    if task.returncode or 'READY_LINUX_WSD_INPUT_WITHOUT_FRAMES' not in stdout or (
            'READY_LINUX_RESIDENT_VIEW_INPUT' not in view_log.read()):
        view_log.seek(0)
        raise SystemExit(f'guest input probe failed ({task.returncode})\n{view_log.read()}{stdout}{stderr}')
    print('Without a GDI frame, the guest received the renderer mode, fullscreen sizes, pointer and keys')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for folder in ('host', 'root'):
        parser.add_argument(f'--{folder}', required=True, type=Path)
    parser.add_argument('--wine', type=Path)
    parser.add_argument('--mingw', type=Path)
    parser.add_argument('--ready', type=Path, help='also exercise Ready’s hosted overlay with a debug launcher')
    parser.add_argument('--input-zig', type=Path, help='test resident display input without submitting a copied frame')
    args = parser.parse_args()
    if args.input_zig and any((args.wine, args.mingw, args.ready)):
        parser.error('--input-zig uses the native window probe and an ELF guest')
    if not args.input_zig and not (args.wine and args.mingw):
        parser.error('the Win64 fixture requires --wine and --mingw')
    launcher = (args.host / 'fexdarwin-run').resolve(strict=True)
    root = args.root.resolve(strict=True)
    wine = args.wine.resolve(strict=True) if args.wine else None
    if wine and ';' in str(wine):
        parser.error('the Wine path cannot contain a semicolon')
    session_host = READY / 'Build/ReadySessionHost'
    if not os.access(session_host, os.X_OK):
        subprocess.run(['/bin/sh', READY / 'Scripts/build_session_host.sh'], check=True)

    with tempfile.TemporaryDirectory(prefix='ready-window-', dir='/tmp') as tmp:
        work = Path(tmp).resolve()
        home, sockets = work / 'home', work / 'display'
        home.mkdir(mode=0o700)
        sockets.mkdir(mode=0o700)
        probe = work / 'probe'
        build_window_probe(probe)
        if args.mingw:
            cc = args.mingw.resolve(strict=True) / 'bin/x86_64-w64-mingw32-clang'
            subprocess.run([cc, HERE / 'tests/gdi_probe.c', '-mwindows', '-lgdi32', '-luser32',
                            '-o', home / 'gdi.exe'], check=True)
        view_log = (work / 'view.log').open('w+')
        command = [probe, sockets, launcher]
        if args.input_zig:
            command.append(home / 'input-armed')
        elif args.ready:
            data = work / 'ready-data'
            data.mkdir(mode=0o700)
            command = [args.ready.resolve(strict=True), '--data-root', data, '--skip-permission-setup',
                       '--exercise-linux-guest-view', sockets, launcher]
        view = subprocess.Popen(command, stdout=view_log, stderr=view_log, text=True,
                                env={'PATH': '/usr/bin:/bin', 'READY_PROJECT_ROOT': str(READY)})
        game = None
        try:
            try:
                wait_for_display_socket(view, sockets)
            except RuntimeError as error:
                view_log.seek(0)
                raise SystemExit(f'{error}\n{view_log.read()}') from error
            env = {'PATH': '/usr/bin:/bin', 'FEXDARWIN_LKD': '1', 'FEXDARWIN_ROOT': str(root),
                   'FEXDARWIN_ROOT_RO': '1', 'FEXDARWIN_SUPERVISOR_PID': str(os.getpid()),
                   'FEXDARWIN_BIND': f'/home={home};/run={sockets}'}
            if args.input_zig:
                with (work / 'lease').open('x+b') as lease:
                    check_resident_input(args.input_zig, session_host, launcher, env, home, lease, view_log)
                return
            env['FEXDARWIN_BIND'] += f';/opt/wine={wine}:ro'
            script = (r"/opt/wine/bin/wine reg add 'HKCU\Software\Wine\Drivers' /v Graphics /t REG_SZ /d obelisk /f"
                      r" && /opt/wine/bin/wine 'Z:\home\gdi.exe'; result=$?; "
                      r'/opt/wine/bin/wineserver -w; exit "$result"')
            with (work / 'lease').open('x+b') as lease, (work / 'guest.log').open('w+') as log:
                game = subprocess.Popen(['/usr/bin/sandbox-exec', '-p', OFFLINE_PROFILE, session_host, '--', launcher,
                                         '--env', 'HOME=/home', '--env', 'WINEPREFIX=/home/prefix',
                                         '--env', 'WINE_HOST_PAGE_SIZE=16384', '--env', 'WINEDEBUG=-all',
                                         '--env', 'WINE_OBELISK_SOCKET=/run/wsd.sock', '--env',
                                         'WINEDLLOVERRIDES=winemenubuilder.exe=d;mscoree,mshtml=',
                                         '/bin/sh', '-c', script],
                                        env=env, stdin=lease, stdout=log, stderr=log)
                marker = 'READY_LINUX_WINE_FRAME_IN_EXISTING_WINDOW'
                if args.ready:
                    marker = 'READY_LINUX_GUEST_OVERLAY_ROUND_TRIP'
                    status = game.wait(timeout=35)
                else:
                    view.wait(timeout=28)
                    status = game.wait(timeout=12)
                view_log.seek(0)
                output = view_log.read()
                if view.returncode or status or marker not in output:
                    log.seek(0)
                    raise SystemExit(f'window={view.returncode}, guest={status}\n{output}{log.read()}')
                if args.ready:
                    print('Ready’s existing window presented the guest frame and handled Menu and Resume commands')
                else:
                    print('Win64 GDI pixels reached the existing AppKit window without a second window')
        finally:
            for task in (game, view):
                if task is None or task.poll() is not None:
                    continue
                task.terminate()
                try:
                    task.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    task.kill()
                    task.wait(timeout=3)
            view_log.close()


if __name__ == '__main__':
    main()
