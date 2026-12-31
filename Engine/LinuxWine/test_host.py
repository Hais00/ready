#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Check a pinned Linux x86-64 host with a local Debian root through ReadySessionHost."""

import argparse
import array
import fcntl
import hashlib
import json
import mmap
import os
import signal
import socket
import struct
import subprocess
import tempfile
import time
from pathlib import Path


HERE = Path(__file__).resolve().parent
READY = HERE.parents[1]
OFFLINE_PROFILE = '(version 1) (allow default) (deny network-outbound (remote ip)) (deny network-inbound (local ip))'


def wait_for_guest(task, timeout=20):
    try:
        return task.communicate(timeout=timeout)
    except subprocess.TimeoutExpired:
        task.send_signal(signal.SIGTERM)
        try:
            task.communicate(timeout=3)
        except subprocess.TimeoutExpired:
            task.kill()
            task.communicate(timeout=3)
        raise


def check_frame_transport(zig, command, home, lease, env):
    subprocess.run([zig, 'cc', '-target', 'x86_64-linux-gnu.2.36', '-Wall', '-Wextra', '-Werror',
                    HERE / 'frame_probe.c', '-o', home / 'frame-probe'], check=True, timeout=60)
    with socket.socket(socket.AF_UNIX) as server:
        server.settimeout(8)
        server.bind(str(home / 'frame.sock'))
        server.listen(1)
        task = subprocess.Popen([*command, '/home/frame-probe'], stdin=lease, stdout=subprocess.PIPE,
                                stderr=subprocess.PIPE, text=True, env=env)
        try:
            peer, _ = server.accept()
            with peer:
                peer.settimeout(3)
                fds = array.array('i')
                tag, ancillary, flags, _ = peer.recvmsg(1, socket.CMSG_SPACE(fds.itemsize))
                for level, kind, value in ancillary:
                    if (level, kind) == (socket.SOL_SOCKET, socket.SCM_RIGHTS):
                        fds.frombytes(value[:len(value) - len(value) % fds.itemsize])
                try:
                    if flags & socket.MSG_CTRUNC or tag != b'F' or len(fds) != 1:
                        raise SystemExit('guest did not pass exactly one complete frame descriptor')
                    pixels = struct.pack('<4I', 0xffff0000, 0xff00ff00, 0xff0000ff, 0xffffffff)
                    if os.fstat(fds[0]).st_size != len(pixels):
                        raise SystemExit('guest frame has the wrong size')
                    with mmap.mmap(fds[0], len(pixels), access=mmap.ACCESS_READ) as frame:
                        if frame[:] != pixels:
                            raise SystemExit('received pixels differ from the guest frame')
                    peer.sendall(b'R')
                finally:
                    for fd in fds:
                        os.close(fd)
        finally:
            _, stderr = wait_for_guest(task)
        if task.returncode:
            raise SystemExit(f'guest frame transfer failed ({task.returncode}):\n{stderr}')
    print('ReadySessionHost: guest shared frame and release acknowledgement passed')


def check_wine(wine, command, home, lease, env, mingw=None, prefix_timeout=20):
    if ';' in str(wine) or not (wine / 'bin/wine').is_file():
        raise SystemExit('Wine test directory must contain bin/wine and be representable as an LKD bind')
    from wine_layout import verify_wine
    installed = verify_wine(wine, Path(env['FEXDARWIN_ROOT']))
    probe = 'cmd.exe /c exit 37'
    if installed.get('vulkan') is True and mingw:
        compiler = mingw / 'bin/x86_64-w64-mingw32-clang'
        subprocess.run([compiler, HERE / 'tests/vulkan_probe.c', '-o', home / 'vulkan.exe'], check=True)
        probe = r"'Z:\home\vulkan.exe'"
    wine_env = {**env, 'FEXDARWIN_BIND': env['FEXDARWIN_BIND'] + f';/opt/wine={wine}:ro'}
    if 'loaderSHA256' in installed:
        version = ['/bin/sh', '-c', 'set -e; a=$(/opt/wine/bin/wine --version); '
                   'b=$(/opt/wine/bin/wine64 --version); test -n "$a"; test "$a" = "$b"']
        with subprocess.Popen([*command, *version], stdin=lease, stdout=subprocess.PIPE,
                              stderr=subprocess.PIPE, text=True, env=wine_env) as check:
            wait_for_guest(check)
            if check.returncode:
                raise SystemExit('Wine command names must launch the same x86-64 loader')
    args = ['--env', 'WINEPREFIX=/home/prefix', '--env', 'WINE_HOST_PAGE_SIZE=16384',
            '--env', 'WINEDEBUG=-all', '--env', 'WINEDLLOVERRIDES=winemenubuilder.exe=d;mscoree,mshtml=',
            '/bin/sh', '-c', f'/opt/wine/bin/wine {probe}; result=$?; '
            '/opt/wine/bin/wineserver -w || exit 38; exit "$result"']
    # A cold Wine startup also populates System32 and, on WoW64, SysWOW64.
    start = time.monotonic()
    task = subprocess.Popen([*command, *args], stdin=lease, stdout=subprocess.PIPE,
                            stderr=subprocess.PIPE, text=True, env=wine_env)
    _, stderr = wait_for_guest(task, prefix_timeout)
    print(f'Wine startup, probe and shutdown took {time.monotonic() - start:.2f} s')
    if task.returncode != 37 or not (home / 'prefix/system.reg').is_file():
        raise SystemExit(f'Win64 guest launch failed ({task.returncode}):\n{stderr}')
    case = 'Win64 Vulkan loader' if 'vulkan.exe' in probe else 'Win64 command'
    print(f'ReadySessionHost: {case}, dedicated Wine prefix and clean wineserver exit passed')


def check_linux_scratch(session_host, work):
    """The supervisor, not the Wine guest, owns the host IPC directory."""
    # An offline shell fixture publishes the directory, then waits for a
    # one-byte acknowledgement through a private FIFO. The parent leaves a
    # real Unix socket there to model an LKD child exiting without unlink.
    shell = Path('/bin/sh').resolve(strict=True)
    with shell.open('rb') as binary:
        digest = hashlib.file_digest(binary, 'sha256').hexdigest()
    marker = work / 'sentinel'
    marker.write_bytes(b'preserve')
    command = ['/usr/bin/sandbox-exec', '-p', OFFLINE_PROFILE, session_host]
    env = dict(PATH='/usr/bin:/bin', TMPDIR=str(work), HOME=str(work))
    script = r'''
        set -eu
        test -n "$TMPDIR"
        printf '%s\n' "$TMPDIR"
        read -r done < "$1"
        exit 37
    '''
    fifo = work / 'ack'
    os.mkfifo(fifo, 0o600)
    # O_RDWR on Darwin keeps this end open even if the child exits early.
    with (work / 'scratch.lock').open('x+b') as lease, os.fdopen(os.open(fifo, os.O_RDWR), 'wb', 0) as ack:
        base = [*command, '--linux-guest-host-sha256', digest, '--', shell, '-c']
        with subprocess.Popen([*base, script, 'test', fifo], stdin=lease, stdout=subprocess.PIPE,
                              env=env, text=True) as task:
            try:
                directory = Path(task.stdout.readline().strip())
                if (directory.parent != Path('/private/tmp') or not directory.name.startswith('ready-lkd.')
                        or len(os.fsencode(directory)) > 70 or directory.resolve(strict=True) != directory):
                    raise ValueError('Linux IPC directory is not private and short')
                st = directory.stat()
                if not directory.is_dir() or st.st_uid != os.geteuid() or st.st_mode & 0o777 != 0o700:
                    raise ValueError('Linux IPC directory has unexpected permissions')
                with socket.socket(socket.AF_UNIX) as probe:
                    probe.bind(str(directory / 'lkdmm.1.sock'))
                nested = directory / 'lkdfam.fixture'
                nested.mkdir()
                (nested / 'link').symlink_to(work, target_is_directory=True)
            finally:
                ack.write(b'1\n')
            if task.wait() != 37 or os.path.lexists(directory):
                raise ValueError('Linux IPC directory survived guest exit or changed the exit code')
        if marker.read_bytes() != b'preserve':
            raise ValueError('Linux IPC cleanup followed a symlink')
        # Other backends must retain their own scratch path.
        value = subprocess.check_output([*command, '--', shell, '-c', 'printf "%s" "$TMPDIR"'],
                                        env=env, stdin=lease, text=True)
        if value != str(work):
            raise ValueError('non-Linux TMPDIR changed')
    print('ReadySessionHost: private Linux IPC, nested cleanup and independent native TMPDIR passed')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--session-host', type=Path, help='test this built ReadySessionHost')
    parser.add_argument('--host', required=True, type=Path, help='output directory of build_host.py')
    parser.add_argument('--root', required=True, type=Path, help='local Debian amd64 root')
    parser.add_argument('--work', type=Path, help='short private directory with enough space for a Wine prefix')
    parser.add_argument('--prefix-timeout', type=int, default=20, help='seconds for the first offline Wine prefix run')
    parser.add_argument('--zig', type=Path, help='also cross-build and run the shared-frame producer')
    parser.add_argument('--seqpacket', action='store_true',
                        help='require Linux Unix packet boundaries and sender credentials across fork')
    parser.add_argument('--wine', type=Path, help='also run Win64 cmd from the build_wine.py payload')
    parser.add_argument('--mingw', type=Path, help='check the Vulkan loader through Win64 for a --vulkan build')
    args = parser.parse_args()
    if args.prefix_timeout <= 0:
        parser.error('--prefix-timeout must be positive')
    if args.seqpacket and not args.zig:
        parser.error('--seqpacket requires --zig')
    host = args.host.resolve(strict=True)
    root = args.root.resolve(strict=True)
    executable = host / 'fexdarwin-run'
    build = json.loads((host / 'build.json').read_text())
    expected = json.loads((HERE / 'source.json').read_text())['host']
    with executable.open('rb') as binary:
        digest = hashlib.file_digest(binary, 'sha256').hexdigest()
    if build != {**expected, 'sha256': digest}:
        parser.error('the host binary and provenance do not match the pinned build')

    session_host = args.session_host.resolve(strict=True) if args.session_host else READY / 'Build/ReadySessionHost'
    if not args.session_host and not os.access(session_host, os.X_OK):
        subprocess.run(['/bin/sh', READY / 'Scripts/build_session_host.sh'], check=True)

    with tempfile.TemporaryDirectory(prefix='ready-linux-guest-', dir=args.work or '/tmp') as name:
        work = Path(name).resolve(strict=True)
        check_linux_scratch(session_host, work)
        home = work / 'home'
        home.mkdir(mode=0o700)
        env = {'PATH': '/usr/bin:/bin', 'FEXDARWIN_LKD': '1', 'FEXDARWIN_ROOT': str(root),
               'FEXDARWIN_ROOT_RO': '1', 'FEXDARWIN_BIND': f'/home={home}'}
        if ';' in str(home) or str(home).endswith(':ro'):
            parser.error('the temporary directory cannot be represented as an LKD bind')
        script = r"""
            set -eu
            if ( : > /ready-guest-probe ) 2>/dev/null; then exit 31; fi
            /usr/bin/printf '%s\n' 'Ready Linux x86-64 guest' > /home/proof &
            wait "$!"
            /usr/bin/cat /home/proof
            exit 37
        """
        command = ['/usr/bin/sandbox-exec', '-p', OFFLINE_PROFILE, session_host,
                   '--linux-guest-host-sha256', digest, '--', executable,
                   '--env', 'HOME=/home']
        with (work / 'session.lock').open('x+b') as lease:
            task = subprocess.Popen(
                [*command, '/bin/sh', '-c', script],
                stdin=lease, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=env,
            )
            stdout, stderr = wait_for_guest(task)
            if task.returncode != 37 or stdout != 'Ready Linux x86-64 guest\n':
                raise SystemExit(f'guest launch failed ({task.returncode}):\n{stderr}')
            if (home / 'proof').read_text() != stdout:
                raise SystemExit('guest bind output differs from the process output')
        with (work / 'session.lock').open('rb') as probe:
            fcntl.flock(probe, fcntl.LOCK_EX | fcntl.LOCK_NB)
        if args.zig:
            with (work / 'frame-session.lock').open('x+b') as lease:
                check_frame_transport(args.zig.resolve(strict=True), command, home, lease, env)
            from build_tls import CLIENT_RECEIPT, verify_client
            if (root / CLIENT_RECEIPT).is_file():
                verify_client(root)
                subprocess.run([args.zig.resolve(strict=True), 'cc', '-target', 'x86_64-linux-gnu.2.36',
                                '-Wall', '-Wextra', '-Werror', HERE / 'tests/client_libraries.c',
                                '-ldl', '-o', home / 'client-libraries'], check=True)
                with (work / 'library-session.lock').open('x+b') as lease:
                    result = subprocess.run([*command, '/home/client-libraries'], stdin=lease, env=env,
                                            text=True, stdout=subprocess.PIPE, check=True, timeout=60)
                if result.stdout.strip() != 'READY_LINUX_CLIENT libraries=6':
                    raise ValueError('Linux client library probe did not complete')
                print(result.stdout.strip())
        if args.seqpacket:
            subprocess.run([args.zig.resolve(strict=True), 'cc', '-target', 'x86_64-linux-gnu.2.36',
                            '-Wall', '-Wextra', '-Werror', HERE / 'tests/unix_seqpacket.c',
                            '-o', home / 'unix-seqpacket'], check=True)
            with (work / 'seqpacket-session.lock').open('x+b') as lease:
                task = subprocess.Popen([*command, '/home/unix-seqpacket'], stdin=lease, env=env,
                                        text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
                out, err = wait_for_guest(task, timeout=30)
            print(out.strip(), flush=True)
            if task.returncode:
                raise SystemExit(f'Unix SOCK_SEQPACKET probe failed ({task.returncode}):\n{err}')
        if args.wine:
            with (work / 'wine-session.lock').open('x+b') as lease:
                check_wine(args.wine.resolve(strict=True), command, home, lease, env,
                           args.mingw.resolve(strict=True) if args.mingw else None, args.prefix_timeout)
    print('ReadySessionHost: Linux x86-64 fork, exec, bind, exit status and lock release passed')


if __name__ == '__main__':
    main()
