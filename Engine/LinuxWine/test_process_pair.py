#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Controlled Win64 fixture. No driver, desktop, existing prefix, account or game."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import time

from build_probes import write_triangle_header, build_windows_vulkan
from test_host import HERE, READY, OFFLINE_PROFILE
from wine_layout import verify_wine



def build(work, mingw, sdk):
    work.mkdir(mode=0o700)
    flags = ['-I', HERE / 'bridge', '-I', work, '-isystem', sdk / 'include',
             '-O2', '-Wall', '-Wextra', '-Werror', '-Wno-missing-field-initializers']
    write_triangle_header(work)
    build_windows_vulkan(work, argparse.Namespace(mingw=mingw), flags)
    cc = mingw / 'bin/x86_64-w64-mingw32-clang'
    for source, options, exe in [('win64_launcher.c', ['-DREADY_LAB_PAIR'], 'pair.exe'),
                                 ('win64_pair_cpu.c', [], 'pair_cpu.exe')]:
        subprocess.run([cc, *flags, *options, HERE / 'tests' / source, '-o', work / exe], check=True)
    for exe in work.glob('*.exe'):
        pe = exe.read_bytes()
        header = int.from_bytes(pe[60:64], 'little')
        if pe[:2] != b'MZ' or pe[header:header+6] != b'PE\0\0\x64\x86':
            raise ValueError('Expected an x86-64 PE')


def verify_proofs(directory, mode, trace):
    proofs = sorted(directory.glob('proof-*.txt'))
    if len(proofs) != 2:
        raise ValueError(f'Expected two Win64 completion records, found {len(proofs)}')
    pids = set()
    parents = set()
    for slot, path in enumerate(proofs):
        parent, pid, n, parallel, result = path.read_text().split()
        expected = 0x52445931 + slot
        for i in range(120):
            expected = ((expected ^ i) * 16777619) & 0xffffffff
        if slot != int(n) or int(parallel) != (mode != 'serial') or int(result, 16) != expected:
            raise ValueError('Win64 slot, barrier or checksum mismatch')
        pids.add(pid)
        parents.add(parent)
    if len(parents) != 1 or len(pids) != 2 or pids & parents:
        raise ValueError('Invalid Win64 process identities')
    launches = re.findall(r'READY_PAIR parent=(\d+) child=(\d+) slot=(\d+)', trace)
    if (len(launches) != 2 or set(item[0] for item in launches) != parents
            or set(item[1] for item in launches) != pids or {item[2] for item in launches} != {'0', '1'}):
        raise ValueError('Win64 launcher and completion records disagree')
    closes = re.findall(r'READY_PAIR closed=(\d+) status=0 wait=0', trace)
    if set(closes) != (set() if mode == 'detach' else pids):
        raise ValueError('Unexpected Win64 wait result')
    if f'READY_PAIR parent_done=1 detached={int(mode == "detach")}' not in trace:
        raise ValueError('Missing parent exit acknowledgement')
    # Only the cardinalities leave the private directory.
    return dict(parent_count=1, child_count=2, verified_checksums=2, rendezvous=mode != 'serial')


def run(work, probes, *, linux=None, darwin=None):
    if (linux is None) == (darwin is None):
        raise ValueError('Choose exactly one CPU host')
    profile = 'linux' if linux else 'darwin'
    home = work / 'home'
    home.mkdir(mode=0o700)
    common = dict(PATH='/usr/bin:/bin', TMPDIR=str(work)+'/', HOME=str(home))
    layout = {}
    if linux:
        root = (linux / 'rootfs').resolve(strict=True)
        wine = (linux / 'wine').resolve(strict=True)
        host = (linux / 'host').resolve(strict=True)
        executable = host / 'fexdarwin-run'
        digest = hashlib.sha256(executable.read_bytes()).hexdigest()
        expected = json.loads((HERE / 'source.json').read_text())['host']
        if json.loads((host / 'build.json').read_text()) != {**expected, 'sha256': digest}:
            raise ValueError('Unverified Linux host')
        verify_wine(wine, root, vulkan=True)
        layout = {'host_sha256': digest, 'page': os.sysconf('SC_PAGE_SIZE')}
        subprocess.run(['codesign', '--verify', '--strict', executable], check=True)
        session = work / 'ReadySessionHost'
        subprocess.run(['clang', '-std=c11', '-D_DARWIN_C_SOURCE', '-Wall', '-Wextra', '-Werror', '-O2',
                        '-arch', 'arm64', '-mmacosx-version-min=14.0', READY / 'SessionHost/ReadySessionHost.c',
                        READY / 'SessionHost/InstallationLease.c', '-o', session], check=True)
        subprocess.run(['codesign', '--verify', '--strict', session], check=True)
        if any(';' in str(p) or str(p).endswith(':ro') for p in (home, wine)):
            raise ValueError('Unsupported bind path')
        env = dict(**common, FEXDARWIN_LKD='1', FEXDARWIN_ROOT=str(root), FEXDARWIN_ROOT_RO='1',
                   FEXDARWIN_BIND=f'/home={home};/opt/wine={wine}:ro')
        command = ['/usr/bin/sandbox-exec', '-p', OFFLINE_PROFILE, session,
                   '--linux-guest-host-sha256', digest, '--', executable,
                   '--env', 'HOME=/home', '--env', 'WINEPREFIX=/home/prefix', '--env', 'WINE_HOST_PAGE_SIZE=16384',
                   '--env', 'WINEDEBUG=-all', '--env', 'WINEDLLOVERRIDES=winemenubuilder.exe=d;mscoree,mshtml=',
                   '/bin/sh', '-c']
    else:
        # A development artifact, never an installed app. Limit the
        # entitlement-dependent launch to the original 4 KiB executable.
        engine = darwin.resolve(strict=True)
        if engine.name != 'ReadyEngine.app' or engine.is_relative_to('/Applications'):
            raise ValueError('Expected a separate signed engine build')
        wine = engine / 'Contents/Resources/Engine/wine'
        binary = engine / 'Contents/MacOS/ReadyEngine'
        subprocess.run(['codesign', '--verify', '--strict', engine], check=True)
        policy = (OFFLINE_PROFILE + ' (deny file-read* file-write* (subpath "/Users"))'
                  ' (deny iokit-open) (deny file-write* (subpath ' + json.dumps(str(engine)) + '))' +
                  ''.join(' (allow file-read-metadata (literal ' + json.dumps(str(parent)) + '))'
                          for root in (engine, work) for parent in root.parents) +
                  ''.join(' (allow file-read* (subpath ' + json.dumps(str(path)) + '))'
                          for path in (engine, work)) +
                  ' (allow file-write* (subpath ' + json.dumps(str(work)) + '))')
        offline = ['/usr/bin/sandbox-exec', '-p', policy]
        env = dict(**common, WINEDEBUG='-all', WINEPREFIX=str(home / 'prefix'), WINEARCH='win64',
                   READY_WINE_DIR=str(wine),
                   READY_WINE_GPU='0', READY_WINE_SCREEN='off',
                   WINEDLLOVERRIDES='winemenubuilder.exe,mscoree,mshtml,winemac.drv,winevulkan=d')
        check = subprocess.run([*offline, binary, '--windows-host-probe'], env=env, cwd=work,
                               check=True, capture_output=True, timeout=15)
        report = json.loads(check.stdout)
        if (not report['profileBuild'] or report['pageSize'] != 4096 or report['sharedDataMapResult']
                or report['fileOffset4KiBMapErrno']):
            raise ValueError('4 KiB layout unavailable')
        space = subprocess.run([*offline, binary, '--lkl-address-space-probe',
                                '0x7000000000', '0x7080000000', '0x8180000000'],
                               env=env, cwd=work, capture_output=True, timeout=15)
        mapped = json.loads(space.stdout)
        layout = {'host_sha256': hashlib.sha256(binary.read_bytes()).hexdigest(), 'page': report['pageSize'],
                  'windows_slot': report['sharedDataMapResult'], 'reserve': mapped['reserveStatus'],
                  'release': mapped['releaseStatus'], 'file_mapping': report['fileOffset4KiBMapErrno']}
        if space.returncode or layout['reserve'] or layout['release']:
            raise ValueError('The signed probe could not reserve and restore the target range')
        command = [*offline, binary, '--wine']
        init = subprocess.run([*command, 'wineboot', '-u'], cwd=work, env=env, stdin=subprocess.DEVNULL,
                              capture_output=True, timeout=160)
        if init.returncode or not (home / 'prefix/system.reg').is_file():
            lines = [re.sub(r'(/[^ ]+|0x[0-9a-f]{6,})', '<redacted>', line)[:180]
                     for line in init.stderr.decode(errors='replace').splitlines()
                     if line.startswith(('wine: ', 'READY_WINE needs', 'Ready In Process:'))]
            raise RuntimeError(f'Darwin prefix exit {init.returncode} {lines[-3:]}')
        subprocess.run([*offline, wine / 'bin/wineserver', '-w'], cwd=work, env=env,
                       capture_output=True, check=True, timeout=90)
    results = []
    for mode in ('serial', 'parallel', 'detach'):
        directory = home / mode
        directory.mkdir(mode=0o700)
        for name in ('pair.exe', 'pair_cpu.exe'):
            shutil.copyfile(probes / name, directory / name)
        args = ([*command, f"/opt/wine/bin/wine 'Z:\\home\\{mode}\\pair.exe' {mode} cpu; "
                           'r=$?; /opt/wine/bin/wineserver -w || exit 38; exit "$r"']
                if linux else [*command, directory / 'pair.exe', mode, 'cpu'])
        start = time.monotonic_ns()
        with (work / f'{mode}.lock').open('x+b') as lease:
            result = subprocess.run(args, cwd=work, stdin=lease, capture_output=True, env=env, timeout=160)
        if not linux and result.returncode == 0:
            subprocess.run([*offline, wine / 'bin/wineserver', '-w'], cwd=work, env=env,
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=True, timeout=90)
        elapsed = time.monotonic_ns() - start
        if result.returncode or not (home / 'prefix/system.reg').is_file():
            lines = (result.stdout + result.stderr).decode(errors='replace').splitlines()
            safe = [re.sub(r'(/[^ ]+|0x[0-9a-f]{6,})', '<redacted>', line)[:150] for line in lines
                    if re.match(r'^(?:READY_PAIR |ReadySessionHost: |wine: |FEXDARWIN|Failed |err:)', line)]
            raise RuntimeError(f'{profile} {mode} exit {result.returncode} {safe[-5:]}')
        trace = (result.stdout + result.stderr).decode(errors='replace')
        if any(key in trace for key in ('READY_LINUX_GPU reset=', 'READY_LINUX_GPU step=start_kernel',
                                        'READY_LINUX_GPU openpci_endpoint=')):
            raise RuntimeError('Unexpected GPU startup in a CPU fixture')
        results.append(dict(profile=profile, mode=mode, elapsed_ns=elapsed, layout=layout,
                            parent_waited=mode != 'detach', **verify_proofs(directory, mode, trace)))
    return results


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--work', type=Path, required=True)
    parser.add_argument('--mingw', type=Path, required=True)
    parser.add_argument('--sdk', type=Path, required=True)
    parser.add_argument('--linux', type=Path, help='verified offline build inputs')
    parser.add_argument('--darwin', type=Path, help='signed ReadyEngine.app development output with Wine/FEX')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(dir=args.work.resolve(), prefix='pe-') as name:
        work = Path(name)
        build(work / 'pe', args.mingw.resolve(), args.sdk.resolve())
        for profile in ('linux', 'darwin'):
            root = getattr(args, profile)
            if root:
                with tempfile.TemporaryDirectory(dir=args.work.resolve(), prefix='w-') as temp:
                    print(json.dumps(run(Path(temp), work / 'pe', **{profile: root})))


if __name__ == '__main__':
    main()
