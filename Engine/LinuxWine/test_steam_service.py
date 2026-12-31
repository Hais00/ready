#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Offline control checks for the packaged Linux Wine service. No account or game."""

import argparse
from contextlib import ExitStack
import fcntl
import hashlib
import json
import os
from pathlib import Path
import socket
import subprocess
import tempfile
import uuid

from test_host import HERE, OFFLINE_PROFILE, READY
from test_owner import check_endpoints


def digest(path):
    with path.open('rb') as file:
        return hashlib.file_digest(file, 'sha256').hexdigest()


def external_libraries(selector):
    choice = json.loads(selector.read_bytes())
    manifest = selector.parent / choice['manifestPath']
    if (choice.get('kind') != 'ready-steam-wine-host-selection-v1' or manifest.resolve(strict=True) != manifest
            or not manifest.is_relative_to(selector.parent) or digest(manifest) != choice['manifestSHA256']):
        raise ValueError('invalid Steam Windows component selection')
    record = json.loads(manifest.read_bytes())
    if record.get('kind') != 'ready-steam-wine-host-binding-v1' or record.get('architecture') != 'x86_64':
        raise ValueError('the x64 component is required')
    roots = []
    inventory = {Path(file['path']): file['sha256'] for file in record['files']}
    for role, name in (('dotnet', 'dotnet.exe'), ('client', 'steamclient64.dll')):
        asset = record['assets'][role]
        binary = Path(asset['path'])
        if (binary.name != name or binary.resolve(strict=True) != binary or
                inventory.get(binary) != asset['sha256']):
            raise ValueError('invalid external runtime binding')
        root = binary.parent
        files = [path for path in inventory if path.is_relative_to(root)]
        if role == 'dotnet' and set(files) != {p for p in root.rglob('*') if p.is_file()}:
            raise ValueError('unlisted .NET runtime file')
        if any(path.resolve(strict=True) != path or digest(path) != inventory[path] for path in files):
            raise ValueError('the external runtime has changed')
        roots.append(root)
    return roots


def check_guardian(sandbox, guardian, engine, root, prefix, environment):
    """Use the actual prefix guardian with the offline worker and no credential frame."""
    env = dict(environment, READY_WINDOWS_GUARDIAN_FD='3', READY_WINDOWS_GAME_LIFETIME_FD='6',
               READY_WINDOWS_PREFIX_NONCE=environment['READY_STEAM_WINE_PREFIX_NONCE'])
    marker = prefix / '.ready-windows-auth-prefix'
    with os.fdopen(os.open(marker, os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o600), 'w') as stream:
        stream.write(env['READY_WINDOWS_PREFIX_NONCE'])
    with ExitStack() as stack:
        def pipe():
            return tuple(stack.enter_context(os.fdopen(fd, mode, buffering=0))
                         for fd, mode in zip(os.pipe(), ('rb', 'wb')))

        output, events = pipe()
        control, life = pipe()
        health, presence = pipe()
        barrier, game = pipe()
        lease = stack.enter_context((root / 'prefix.lock').open('x+b'))
        fcntl.flock(lease, fcntl.LOCK_EX | fcntl.LOCK_NB)
        actions = [(os.POSIX_SPAWN_OPEN, 0, '/dev/null', os.O_RDONLY, 0),
                   (os.POSIX_SPAWN_OPEN, 2, '/dev/null', os.O_WRONLY, 0)]
        with ExitStack() as spawn:
            for source, target in ((events, 1), (control, 3), (presence, 4), (lease, 5), (barrier, 6)):
                fd = fcntl.fcntl(source, fcntl.F_DUPFD_CLOEXEC, 10)
                spawn.callback(os.close, fd)
                actions.append((os.POSIX_SPAWN_DUP2, fd, target))
            command = [*sandbox, guardian, prefix, engine, engine, '--ready-linux-store', '--wine-lifeline-check']
            pid = os.posix_spawn(command[0], list(map(str, command)), env, file_actions=actions, setpgroup=0)
        for source in (events, control, presence, barrier):
            source.close()
        opened = ended = False
        try:
            while True:
                # Only the read end of the guardian lifeline is inherited by Wine.
                line = output.readline()
                if not line:
                    break
                event = json.loads(line)
                if event.get('stage') == 'linux_control_failure':
                    raise ValueError(f"guardian worker status={int(event['status'])}")
                if event.get('credentialsRead') is not False or event.get('valveLoaded') is not False:
                    raise ValueError('unexpected guardian event')
                if event['stage'] == 'wine_lifeline_observing' and event['readableAndInitiallyAlive']:
                    opened = True
                    life.close()
                if event['stage'] == 'wine_lifeline_end' and event['parentEOFObserved'] and opened:
                    ended = True
                    break
            if not ended or health.read(1) != b'' or not marker.is_file():
                raise ValueError('service shutdown crossed the live game barrier')
        finally:
            life.close()
            game.close()
            _, status = os.waitpid(pid, 0)
        progress = json.loads((prefix / '.ready-windows-guardian-progress.json').read_bytes())
        if (os.waitstatus_to_exitcode(status) not in (0, 130) or marker.exists() or
                progress.get('state') != 'finished' or not progress.get('childReaped') or
                not progress.get('healthClosed') or progress.get('serverWait') != 0):
            raise ValueError('incomplete guardian cleanup')
        print('READY_LINUX_STORE guardian=1 health=1 barrier=1 reaped=1 server_wait=0', flush=True)


def bind_component(app, root, state, binary, dotnet, client):
    support = app / 'Contents/Resources/ReadySupport'
    sandbox = ['/usr/bin/sandbox-exec', '-p', OFFLINE_PROFILE]
    env = dict(PATH='/usr/bin:/bin', TMPDIR=str(root) + '/', HOME=str(root))
    result = subprocess.check_output([*sandbox, '/usr/bin/python3', '-IB', HERE / 'tests/bind_store.py',
                                      app, state, dotnet, client], cwd=root, env=env)
    version = Path(json.loads(result)['version'])
    modules = binary / 'Modules' if (binary / 'Modules').is_dir() else binary
    subprocess.run(['swiftc', '-parse-as-library', '-I', modules, HERE / 'tests/SteamBindingProbe.swift',
                    support / 'Sources/ReadyLauncher/Stores/Steam/SteamWineHostBinding.swift',
                    binary / 'libLauncherCore.a', '-framework', 'IOKit', '-framework', 'Security',
                    '-o', root / 'binding'], check=True)
    subprocess.run([*sandbox, root / 'binding', app, state, version], cwd=root, env=env, check=True)
    return version


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--app', type=lambda s: Path(s).resolve(strict=True), required=True)
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument('--selection', type=lambda s: Path(s).resolve(strict=True))
    source.add_argument('--native-worker', action='store_true',
                        help='test the packaged native x64 worker offline with empty external mounts')
    parser.add_argument('--work', type=Path)
    parser.add_argument('--bin', type=lambda s: Path(s).resolve(strict=True),
                        help='also bind a new external component to this bundle and check the Swift selection')
    args = parser.parse_args()
    if args.native_worker and args.bin:
        parser.error('--bin creates a classic binding and requires --selection')
    if not args.native_worker:
        dotnet, client = external_libraries(args.selection)
    subprocess.run(['codesign', '--verify', '--deep', '--strict', args.app], check=True)
    engine = args.app / 'Contents/MacOS/ReadyEngine'
    service = args.app / 'Contents/Resources/ReadySupport/Build/ReadySteamWineHost'
    guardian = service / 'ready-steam-wine-guardian'
    with tempfile.TemporaryDirectory(prefix='rls-', dir=args.work or '/private/tmp') as d, ExitStack() as folders:
        root = Path(d).resolve()
        host = service / 'host'
        if args.native_worker:
            # Exercise the actual signed CPU-only service. These two empty
            # read-only mounts ensure neither .NET nor Valve can be loaded.
            dotnet, client = root / 'empty-dotnet', root / 'empty-client'
            dotnet.mkdir(mode=0o700)
            client.mkdir(mode=0o700)
            host = service / 'native/x86_64'
            executable = host / 'ReadySteamHost.exe'
            expected = json.loads((host / 'worker.json').read_bytes())
            if (executable.resolve(strict=True) != executable or expected != {
                    'schema': 1, 'kind': 'ready-steam-wine-cpp-worker-v1', 'architecture': 'x86_64',
                    'protocol': 1, 'path': 'native/x86_64/ReadySteamHost.exe', 'sha256': digest(executable)}):
                raise ValueError('invalid native Steam worker receipt')
        if args.bin:
            scope = folders.enter_context(tempfile.TemporaryDirectory(prefix='.binding-', dir=args.app.parent))
            host = bind_component(args.app, root, Path(scope).resolve(), args.bin, dotnet, client)
            guardian = host / guardian.name
        home, ipc, family, tmp, game = [root / name for name in ('home', 'ipc', 'family', 'tmp', 'empty')]
        prefix = home / 'prefix-vulkan'
        if len(os.fsencode(family)) > 85:
            raise ValueError('use a shorter work directory for the Unix sockets')
        for folder in (home, ipc, family, tmp, game, prefix):
            folder.mkdir(mode=0o700)
        sources = READY / 'Sources/LauncherCore/Stores'
        subprocess.run(['swiftc', '-parse-as-library', sources / 'SteamSandboxPolicy.swift',
                        sources / 'LinuxSteamPolicy.swift', HERE / 'tests/SteamPolicyProbe.swift',
                        '-o', root / 'policy'], check=True)
        rules = root / 'offline.sb'
        rules.write_bytes(subprocess.check_output([root / 'policy', engine, guardian, home, ipc, family, tmp,
                                                    args.app, dotnet, client, game, host]))
        sandbox = ['/usr/bin/sandbox-exec', '-f', rules]
        worker = [*sandbox, engine, '--ready-linux-store']
        env = dict(PATH='/usr/bin:/bin', TMPDIR=str(tmp) + '/', HOME=str(home), WINEPREFIX=str(prefix),
                   MallocNanoZone='0', READY_STEAM_WINE_PREFIX_NONCE=uuid.uuid4().hex,
                   steam_master_ipc_name_override='ReadyNative-' + uuid.uuid4().hex,
                   READY_STEAM_WINE_BOUNDARY='session-seatbelt-v2',
                   READY_LINUX_STORE_IPC=str(ipc), READY_LINUX_STORE_FAMILY=str(family),
                   READY_LINUX_STORE_GAME=str(game), READY_LINUX_STORE_CLIENT=str(client),
                   READY_LINUX_STORE_DOTNET=str(dotnet), READY_LINUX_STORE_WORKER=str(host),
                   READY_LINUX_STORE_WORKER_SHA256=digest(host / ('ReadySteamHost.exe' if args.native_worker else 'ReadySteamHost.dll')))
        if args.native_worker:
            env['READY_LINUX_STORE_NATIVE_WORKER'] = 'native-pe-v1'
            bad = dict(env, READY_LINUX_STORE_WORKER_SHA256='0' * 64)
            rejected = subprocess.run([*worker, '--wine-resident-control-check'], env=bad, cwd=tmp,
                                      stdin=subprocess.DEVNULL, capture_output=True)
            if rejected.returncode != os.EX_PROTOCOL:
                raise ValueError('the native Steam worker accepted an incorrect digest')
            print('READY_LINUX_STORE native_pe=1 bad_worker_rejected=1', flush=True)
        with socket.socket(socket.AF_UNIX) as own, socket.socket(socket.AF_UNIX) as other:
            own.bind(str(ipc / 'own'))
            other.bind(str(root / 'outside'))
            own.listen()
            other.listen()
            checks = subprocess.check_output([*sandbox, guardian, '--sandbox-controls', rules,
                root / 'forbidden', root / 'outside', ipc / 'own'], cwd=tmp, env=env)
            if not json.loads(checks).get('allPassed'):
                raise ValueError('incomplete Seatbelt controls')
        print('READY_LINUX_STORE sandbox=1 online=0', flush=True)
        subprocess.run([*worker, 'bootstrap'], env=env, cwd=tmp, check=True, stdin=subprocess.DEVNULL)
        if not (prefix / 'system.reg').is_file() or not (family / 'processes').is_file():
            raise ValueError('missing Linux Wine prefix or family')
        rejected = subprocess.run([*worker, '--native-sdk-peer'], env=env, cwd=tmp, stdin=subprocess.DEVNULL)
        if rejected.returncode != os.EX_PROTOCOL:
            raise ValueError('an unbound SDK peer was accepted')
        reader, writer = os.pipe()
        opened = ended = False
        try:
            with subprocess.Popen([*worker, '--wine-lifeline-check'], env=env, cwd=tmp,
                                  stdin=subprocess.DEVNULL, stderr=reader, stdout=subprocess.PIPE) as task:
                for line in task.stdout:
                    event = json.loads(line)
                    if event.get('stage') == 'linux_control_failure':
                        print('Linux worker status', int(event['status']), flush=True)
                        continue
                    if event.get('credentialsRead') is not False or event.get('valveLoaded') is not False:
                        raise ValueError('unexpected worker event')
                    if event['stage'] == 'wine_lifeline_observing' and event['readableAndInitiallyAlive']:
                        opened = True
                        os.close(writer)
                        writer = -1
                    if event['stage'] == 'wine_lifeline_end' and event['parentEOFObserved'] and opened:
                        ended = True
                code = task.wait()
                if code or not ended:
                    raise ValueError(f'incomplete lifetime channel, code={code} opened={opened} ended={ended}')
        finally:
            os.close(reader)
            if writer != -1:
                os.close(writer)
        # Fixed account-free input from Ready.SteamHost/Program.cs. This
        # operation only exercises the named-pipe transport in the prefix.
        control = subprocess.check_output([*worker, '--wine-resident-control-check'], env=env, cwd=tmp,
                                           input=(76561197960265729).to_bytes(8, 'big'))
        result = json.loads(control.splitlines()[-1])
        if (result.get('stage') != 'resident_control_check' or result.get('passed') is not True
                or any(result.get(key) is not False for key in ('credentialsRead', 'valveLoaded', 'gameLaunchAttempted'))):
            raise ValueError('failed named pipe control')
        subprocess.run([*sandbox, engine, '-w'], cwd=tmp, env=env, check=True)
        check_guardian(sandbox, guardian, engine, root, prefix, env)
        check_endpoints(tmp)
        print('READY_LINUX_STORE lifeline=1 eof=1 pipe=1 unbound_sdk_rejected=1 credentials=0 valve=0')


if __name__ == '__main__':
    main()
