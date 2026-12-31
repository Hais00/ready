#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Verify the provisioned 4 KiB guest owner's process state without opening a GPU."""

import argparse
import importlib.util
import os
from pathlib import Path
import plistlib
import re
import shutil
import subprocess
import tempfile
import uuid

from test_host import HERE, OFFLINE_PROFILE, READY


def check_endpoints(work):
    if any(work.glob('lkdmm.*.sock')) or any(f.is_socket() for f in work.glob('lkdfam.*/*')):
        raise ValueError('Linux service endpoints were left outside a live family')


def build_fixture(work, profile, *, fixture='owner_lifetime.c', flags=()):
    source = READY / 'Engine/Host'
    spec = importlib.util.spec_from_file_location('engine_build', source / 'build.py')
    engine = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(engine)
    signer, grants = engine.development_signing(profile)
    contents = work / 'ReadyEngine.app/Contents'
    (contents / 'MacOS').mkdir(parents=True)
    shutil.copyfile(profile, contents / 'embedded.provisionprofile')
    info = dict(CFBundleExecutable=engine.EXECUTABLE, CFBundleIdentifier=engine.BUNDLE_ID,
                CFBundlePackageType='APPL', CFBundleVersion='1', LSUIElement=True)
    (contents / 'Info.plist').write_bytes(plistlib.dumps(info))
    binary = contents / 'MacOS' / engine.EXECUTABLE
    engine.clang('-O2', '-Wall', '-Wextra', '-Werror', '-mmacosx-version-min=26.5',
                 '-DREADY_APPLE_WINDOWS_LAYOUT=1', '-I', source, '-I', HERE / 'bridge',
                 *flags, HERE / 'tests' / fixture, source / 'ReadyWindowsHost.c', '-o', binary)
    entitlements = work / 'entitlements.plist'
    entitlements.write_bytes(plistlib.dumps(grants))
    subprocess.run(['codesign', '--force', '--sign', signer, '--timestamp=none', '--entitlements',
                    entitlements, contents.parent], check=True)
    subprocess.run(['codesign', '--verify', '--strict', contents.parent], check=True)
    return binary


def check_namespace(work, family, provider, client, env):
    """A Wine process makes the objects of a family, and others join it."""
    key = uuid.uuid4().hex
    (work / 'home/close-request').unlink(missing_ok=True) # from the family before
    refused = subprocess.run([*client, 'second', key], env=env, capture_output=True)
    if (refused.returncode != 10 or b'namespace role=second status=-2' not in refused.stderr
            or any(family.iterdir())):
        raise ValueError('a client must not create a missing provider namespace')
    output = b''
    joined = False
    with subprocess.Popen([*provider, 'first', key], env=env, stdout=subprocess.PIPE) as first:
        for line in first.stdout:
            output += line
            if not joined and line.strip() == b'READY_WINE_NAMESPACE waiting=1':
                joined = True
                endpoint = family / f'{first.pid}.m'
                if not endpoint.is_socket() or any(work.glob('lkdmm.*.sock')):
                    raise ValueError('the memory endpoint is outside its private family')
                subprocess.run([*client, 'launcher', key], env=env, check=True)
                subprocess.run([*client, 'cancel', key], env=env, check=True)
                if first.poll() is not None or not endpoint.is_socket():
                    raise ValueError('the joining client retired the live provider')
                output += subprocess.check_output([*client, 'second', key], env=env)
        if first.wait() or not joined:
            raise ValueError('Wine namespace producer failed')
    clients = re.findall(rb'READY_WINE_NAMESPACE first=([01]) shared=1 pid=(\d+)', output)
    if len(clients) != 2 or len(set(dict(clients).values())) != 2:
        raise ValueError('two independent Wine clients did not share an event and section')
    if endpoint.exists():
        raise ValueError('the provider left its memory service endpoint open')
    print('READY_WINE_NAMESPACE clients=4 event=1 shared-section=1 detached=1 cancelled=1 private_socket=1')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('root', 'wine', 'host', 'profile'):
        parser.add_argument('--' + name, required=True, type=lambda s: Path(s).resolve(strict=True))
    parser.add_argument('--guest-probes', type=lambda s: Path(s).resolve(strict=True))
    args = parser.parse_args()
    # LKD reserves space for the endpoint name in Darwin's 104-byte socket path.
    with tempfile.TemporaryDirectory(prefix='rl-') as tmp:
        work = Path(tmp).resolve()
        binary = build_fixture(work, args.profile)
        for folder in ('home', 'a', 'b', 'bad', 'outside'):
            (work / folder).mkdir(mode=0o700)
        (work / 'bad/tmp').symlink_to(work / 'outside')
        env = dict(PATH='/usr/bin:/bin', HOME=str(work / 'home'), TMPDIR=str(work), MallocNanoZone='0')
        subprocess.run(['/usr/bin/sandbox-exec', '-p', OFFLINE_PROFILE, binary, args.host / 'libReadyLinuxResident.dylib',
                        args.root, args.wine, work / 'home', work / 'a', work / 'b', work / 'bad'],
                       env=env, check=True)
        if os.listdir(work / 'outside'):
            raise ValueError('followed a guest scratch directory link')
        for directory in ('tmp', 'shm'):
            for name in ('a', 'b'):
                path = work / name / directory
                if path.stat().st_mode & 0o077 or (path / 'previous').read_text() != name.upper() + '\n':
                    raise ValueError('wrong scope or permissions for guest scratch space')
        if args.guest_probes:
            family = work / 'family'
            if len(os.fsencode(family)) > 85:
                raise ValueError('Linux namespace path exceeds 85 bytes. Use a shorter private TMPDIR.')
            family.mkdir(mode=0o700)
            session = work / 'ipc'
            session.mkdir(mode=0o700)
            offline = OFFLINE_PROFILE + ' (deny ipc-posix-shm ipc-posix-sem)'
            command = ['/usr/bin/sandbox-exec', '-p', offline, binary, args.host / 'libReadyLinuxResident.dylib',
                       args.root, args.wine, work / 'home', args.guest_probes, session, family]
            subprocess.run([*command, 'code'], env=env, check=True)
            check_endpoints(work)
            # The processor's own x86 order, then the translator's. A forked child always uses the translator's.
            for hardware in '1', '0':
                order = subprocess.run([*command, 'order'], env=dict(env, READY_FEX_HARDWARE_TSO=hardware), check=True,
                                       capture_output=True, text=True, timeout=120)
                rounds = re.findall(r'MEMORY_ORDER (?:first|child|again) \w+ met=(\d+) old=0', order.stdout)
                if len(rounds) != 9 or '0' in rounds:
                    raise ValueError('the memory order test did not run: ' + order.stdout)
                if hardware == '1' and 'READY_LINUX_TSO hardware=1' not in order.stderr:
                    print('READY_LINUX_TSO this Mac refuses the order of x86: the translator keeps it')
                print(*re.findall(r'MEMORY_ORDER \w+ object_update_ns=\S+', order.stdout), sep='\n')
            check_endpoints(work)
            subprocess.run([*command, 'files'], env=env, check=True)
            check_endpoints(work)
            subprocess.run([*command, 'transport'], env=env, check=True)
            check_endpoints(work)
            if (args.wine / 'lib/wine/i386-windows').is_dir():
                from wine_layout import verify_wine
                verify_wine(args.wine, args.root)
                if not all((args.guest_probes / n).is_file() for n in ('parent64.exe', 'helper32.exe', 'helper \u03b1.exe')):
                    raise ValueError('Rebuild the guest probes with --wow64 to test this Wine payload')
                subprocess.run([*command, 'wow64'], env=env, check=True)
                check_endpoints(work)
            # The store's own programs may not use shared memory by name, a game may, and both can be in one family.
            plain = [*command[:2], OFFLINE_PROFILE, *command[3:]]
            check_namespace(work, family, command, command, env)
            for number, provider in enumerate((plain, command)):
                family = work / f'family{number}'
                family.mkdir(mode=0o700)
                check_namespace(work, family, [*provider[:-1], family], [*plain[:-1], family], env)
        check_endpoints(work)


if __name__ == '__main__':
    main()
