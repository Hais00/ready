#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Exercise the staged Apple runtime with a local Win64 fixture and Ready's debug UI."""

import argparse
import json
import os
import subprocess
import tempfile
from pathlib import Path

from test_host import HERE, READY, OFFLINE_PROFILE
from test_window import wait_for_display_socket


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('app', 'mingw', 'bin'):
        parser.add_argument('--' + name, type=lambda s: Path(s).resolve(strict=True), required=True)
    args = parser.parse_args()
    play = READY / 'Sources/ReadyLauncher/Play'
    modules = args.bin / 'Modules' if (args.bin / 'Modules').is_dir() else args.bin
    with tempfile.TemporaryDirectory(prefix='ready-d3d-', dir='/tmp') as tmp:
        work = Path(tmp).resolve()
        for name in ('game', 'display', 'session', 'data', 'InstallLocks'):
            (work / name).mkdir(mode=0o700)
        subprocess.run([args.mingw / 'bin/x86_64-w64-mingw32-clang', HERE / 'tests/d3d11_probe.c',
                        '-ld3d11', '-ldxgi', '-ldxguid', '-o', work / 'game/test.exe'], check=True)
        subprocess.run(['swiftc', '-parse-as-library', '-I', modules, HERE / 'tests/ProfileProbe.swift',
                        play / 'ReadyLinuxWineProfile.swift', play / 'ReadyLinuxLaunchAdmission.swift',
                        args.bin / 'libLauncherCore.a', '-framework', 'IOKit', '-framework', 'Security',
                        '-o', work / 'plan'], check=True)
        plan = json.loads(subprocess.check_output([work / 'plan', args.app, work]))
        sockets = work / 'display'
        host = args.app / 'Contents/Helpers/ReadyLinuxGuestHost'
        tasks = []
        offline = ['/usr/bin/sandbox-exec', '-p', OFFLINE_PROFILE]
        with (work / 'ui.log').open('w+') as ui, (work / 'lease').open('x+b') as lease:
            try:
                view = subprocess.Popen([args.bin / 'ReadyLauncher', '--data-root', work / 'data',
                                         '--skip-permission-setup', '--exercise-linux-guest-view', sockets,
                                         host, '--exercise-linux-d3d11', '--quit-linux-fixture-on-eof'],
                                        stdin=subprocess.PIPE, stdout=ui, stderr=ui,
                                        env={'PATH': '/usr/bin:/bin', 'READY_PROJECT_ROOT': str(READY)})
                tasks.append(view)
                wait_for_display_socket(view, sockets)
                server = subprocess.Popen([*offline, *plan['renderer']], env=plan['rendererEnv'], cwd=sockets)
                tasks.append(server)
                wait_for_display_socket(server, sockets, 'vtest.sock')
                cmd = [*offline, READY / 'Build/ReadySessionHost', *plan['guest']]
                rejected = cmd.copy()
                rejected[rejected.index('--protected-image-sha256') + 1] = '0' * 64
                if subprocess.run(rejected, env=plan['guestEnv'], stdin=lease, timeout=8).returncode != 76:
                    raise SystemExit('invalid image pin was not rejected')
                guest = subprocess.Popen(cmd, stdin=lease, env=plan['guestEnv'], stdout=subprocess.PIPE,
                                         stderr=subprocess.PIPE, text=True)
                tasks.append(guest)
                out, err = guest.communicate()
                ui.seek(0)
                log = ui.read()
                if (guest.returncode or 'READY_D3D11_PRESENT=120' not in out or 'Adapter=Apple' not in out
                        or 'READY_LINUX_GUEST_OVERLAY_ROUND_TRIP' not in log):
                    raise SystemExit(f'guest={guest.returncode}\n{log[-1000:]}{out}{err[-1800:]}')
                print(out.strip(), '\nReady presented a client frame and resumed after the overlay')
            finally:
                # Let the PE and its Wine session finish before retiring the
                # standalone renderer. Close the debug UI via its control pipe.
                if len(tasks) == 3 and guest.poll() is None:
                    guest.communicate()
                if tasks:
                    view.stdin.close()
                    view.wait()
                if len(tasks) >= 2 and server.poll() is None:
                    server.terminate()
                    server.wait()


if __name__ == '__main__':
    main()
