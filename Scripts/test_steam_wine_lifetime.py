#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Exercise the native Steam game lifetime barrier with inert subprocesses."""

import array
import fcntl
import hashlib
import json
import os
from pathlib import Path
import signal
import socket
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]


def await_condition(predicate):
    deadline = time.monotonic() + 8
    while not predicate():
        if time.monotonic() >= deadline:
            raise TimeoutError('Steam lifetime fixture did not advance')
        time.sleep(0.02)


def script(path, body):
    path.write_text('#!/bin/sh\n' + body + '\n')
    path.chmod(0o700)
    return path


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def check(keeper, guardian, root):
    prefix = root / 'prefix'
    installation = root / 'installation'
    prefix.mkdir(mode=0o700)
    installation.mkdir(mode=0o700)
    nonce = '12345678901234567890123456789012'
    marker = prefix / '.ready-windows-auth-prefix'
    marker.write_text(nonce)
    marker.chmod(0o600)
    image = installation / 'synthetic.exe'
    sdk = installation / 'synthetic.dll'
    image.write_text('fixture executable identity')
    sdk.write_text('fixture SDK identity')
    progress = prefix / '.ready-windows-guardian-progress.json'
    cleanup = prefix / 'server-commands'
    launcher = script(root / 'launcher', 'touch "$WINEPREFIX/launched"\n'
                      'while [ ! -f "$WINEPREFIX/finished" ]; do /bin/sleep 0.02; done')
    server = script(root / 'server', 'printf "%s\\n" "$1" >> "$WINEPREFIX/server-commands"')
    arguments = [keeper, '--steam-bootstrap', '--steam-in-process', '--prefix', prefix,
                 '--wine-server', server, '--installation', installation,
                 '--installation-lock-root', root / 'locks', '--steam-windows-executable', image,
                 '--steam-executable-sha256', sha(image), '--steam-sdk', sdk,
                 '--steam-sdk-sha256', sha(sdk), '--', launcher, image]
    env = {'PATH': '/usr/bin:/bin', 'HOME': str(root), 'READY_WINDOWS_PREFIX_NONCE': nonce,
           'READY_WINDOWS_GUARDIAN_FD': '3', 'READY_WINDOWS_GAME_LIFETIME_FD': '6'}
    keeper_process = None
    guardian_pid = None
    open_fds = set()

    def pipe():
        ends = os.pipe()
        open_fds.update(ends)
        return ends

    def close(fd):
        os.close(fd)
        open_fds.remove(fd)

    try:
        for valid in (False, True):
            parent, child = socket.socketpair()
            with parent, child:
                parent.settimeout(4)
                with (prefix / 'lease').open('w+b') as lease:
                    health_read, health_write = pipe()
                    lifetime_read, lifetime_write = pipe()
                    keeper_process = subprocess.Popen(arguments, env=env, stdin=child,
                                                      stdout=subprocess.PIPE, stderr=subprocess.PIPE)
                    child.close()
                    fds = [lease.fileno(), health_read]
                    if valid:
                        fds.append(lifetime_write)
                    parent.sendmsg([b'RDYSLF2\0' if valid else b'RDYSLF1\0'],
                                   [(socket.SOL_SOCKET, socket.SCM_RIGHTS, array.array('i', fds))])
                    parent.shutdown(socket.SHUT_WR)
                    reply = bytearray()
                    while chunk := parent.recv(8):
                        reply.extend(chunk)
                    close(health_read)
                    close(lifetime_write)
                    if not valid:
                        assert not reply and keeper_process.wait(timeout=4) == 65
                        assert not (prefix / 'launched').exists()
                        close(health_write)
                        close(lifetime_read)
                        continue
                    assert reply == b'RDYACK1\0'
                    # Steam stops before the fake game. The keeper owns the
                    # only write end that can release wineserver cleanup.
                    with open(os.devnull, 'r+b') as null:
                        control, _ = pipe()
                        sources = [null.fileno()] * 3 + [control, health_write, lease.fileno(), lifetime_read]
                        moved = [fcntl.fcntl(fd, fcntl.F_DUPFD_CLOEXEC, 10) for fd in sources]
                        open_fds.update(moved)
                        actions = [(os.POSIX_SPAWN_DUP2, fd, target) for target, fd in enumerate(moved)]
                        guardian_pid = os.posix_spawn(
                            guardian, [guardian, prefix, server, '/usr/bin/true', 'unused', 'unused', 'unused'],
                            env, file_actions=actions)
                        for fd in [*moved, control, health_write, lifetime_read]:
                            close(fd)
            await_condition(lambda: progress.exists() and b'"healthClosed":true' in progress.read_bytes())
            assert not cleanup.exists()
            time.sleep(2.2)  # Legacy forced termination has a two-second deadline.
            assert keeper_process.poll() is None and not cleanup.exists()
            (prefix / 'finished').touch()
            keeper_process.communicate(timeout=6)
            assert keeper_process.returncode == 75
            await_condition(lambda: cleanup.exists() and cleanup.read_text() == '-k\n-w\n')
            def guardian_done():
                nonlocal guardian_pid
                pid, status = os.waitpid(guardian_pid, os.WNOHANG)
                if pid == 0:
                    return False
                guardian_pid = None
                assert os.waitstatus_to_exitcode(status) == 0
                return True
            await_condition(guardian_done)
            assert json.loads(progress.read_text())['state'] == 'finished'
    finally:
        for fd in open_fds:
            os.close(fd)
        if keeper_process and keeper_process.poll() is None:
            (prefix / 'finished').touch()
            keeper_process.communicate(timeout=5)
        if guardian_pid is not None:
            os.kill(guardian_pid, signal.SIGKILL)
            os.waitpid(guardian_pid, 0)


if __name__ == '__main__':
    with tempfile.TemporaryDirectory(prefix='ready-steam-lifetime-', dir='/private/tmp') as directory:
        root = Path(directory)
        keeper, guardian = root / 'keeper', root / 'guardian'
        subprocess.run(['/usr/bin/clang', '-D_DARWIN_C_SOURCE', str(ROOT / 'SessionHost/ReadySessionHost.c'),
                        str(ROOT / 'SessionHost/InstallationLease.c'), '-o', str(keeper)], check=True)
        subprocess.run(['/usr/bin/clang', str(ROOT / 'Scripts/steam_wine_guardian.c'), '-o', str(guardian)],
                       check=True)
        check(keeper, guardian, root)
    print('Steam lifetime barrier passed')
