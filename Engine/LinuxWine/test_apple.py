#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Exercise DXMT and Linux Wine in the signed debug launcher, with no store or OpenPCI access."""

import argparse
import importlib.util
import json
import os
from pathlib import Path
import plistlib
import re
import shutil
import subprocess
import tempfile

from test_host import HERE, OFFLINE_PROFILE, READY
from test_owner import check_endpoints


def debug_app(app, binary, temporary, marker=b'--exercise-linux-apple-requests'):
    """Keep the original signed development bundle completely unchanged."""
    relative = 'Contents/Frameworks/libReadyLauncherUI.dylib'
    if marker in (app / relative).read_bytes():
        return app
    source = binary / 'libReadyLauncherUI.dylib'
    if not source.is_file() or marker not in source.read_bytes():
        raise ValueError('build the debug ReadyLauncherUI product first')
    destination = temporary / 'Ready.app'
    if app.stat().st_dev != temporary.stat().st_dev:
        raise ValueError('the private development clone needs an APFS directory on the same volume')
    spec = importlib.util.spec_from_file_location('engine_build', READY / 'Engine/Host/build.py')
    engine = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(engine)
    signer, grants = engine.development_signing(app / 'Contents/embedded.provisionprofile')
    subprocess.run(['/bin/cp', '-cRp', app, destination], check=True)
    launcher = destination / relative
    launcher.unlink()
    shutil.copy2(source, launcher)
    rights = temporary / 'development.plist'
    rights.write_bytes(plistlib.dumps(grants))
    subprocess.run(['codesign', '--force', '--sign', signer, '--timestamp=none', launcher], check=True)
    subprocess.run(['codesign', '--force', '--sign', signer, '--timestamp=none', '--entitlements',
                    rights, destination], check=True)
    subprocess.run(['codesign', '--verify', '--deep', '--strict', destination], check=True)
    return destination


def bundled_environment(app, work):
    """Verify that the signed UI resolves its own resources with no project override."""
    data = work / 'data'
    data.mkdir(mode=0o700)
    env = dict(PATH='/usr/bin:/bin', TMPDIR=str(work) + '/', HOME=str(work))
    result = subprocess.run(['/usr/bin/sandbox-exec', '-p', OFFLINE_PROFILE, app / 'Contents/MacOS/ReadyEngine',
                             '--data-root', data, '--frontend-self-test'], env=env, cwd=work, stdin=subprocess.DEVNULL,
                            capture_output=True, check=True)
    report = json.loads(result.stdout)
    if (not all(report.get(name) is True for name in ('bundledFrontend', 'frontendSupportAvailable',
                                                       'runtimeConfigurationAvailable')) or
            Path(report['codeRoot']) != app / 'Contents/Resources/ReadySupport' or
            Path(report['runtimeRoot']) != app / 'Contents/Resources/Engine' or
            report.get('runtimeLocationOrigin') != 'bundle'):
        raise ValueError('the application is using a different runtime or frontend')
    print('READY_LINUX_FIXTURE frontend=bundle runtime=bundle', flush=True)
    return env


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('app', 'bin', 'mingw'):
        parser.add_argument('--' + name, required=True, type=lambda s: Path(s).resolve(strict=True))
    parser.add_argument('--work', type=Path)
    parser.add_argument('--draw', action='store_true', help='also submit HLSL draws and check readbacks')
    parser.add_argument('--detach', action='store_true', help='run the drawing program after its Win64 launcher exits')
    parser.add_argument('--stream', action='store_true', help='update the sampled texture and check every frame')
    args = parser.parse_args()
    args.draw = args.draw or args.detach or args.stream
    subprocess.run(['codesign', '--verify', '--deep', '--strict', args.app], check=True)
    modules = args.bin / 'Modules' if (args.bin / 'Modules').is_dir() else args.bin
    with (tempfile.TemporaryDirectory(prefix='rla-', dir=args.work or '/private/tmp') as folder,
          tempfile.TemporaryDirectory(prefix='.debug-apple-', dir=args.app.parent) as temporary):
        work = Path(folder).resolve()
        app = debug_app(args.app, args.bin, Path(temporary).resolve())
        play = READY / 'Sources/ReadyLauncher/Play'
        subprocess.run(['swiftc', '-parse-as-library', '-I', modules, HERE / 'tests/ProfileProbe.swift',
                        play / 'ReadyLinuxWineProfile.swift', play / 'ReadyLinuxLaunchAdmission.swift',
                        args.bin / 'libLauncherCore.a', '-framework', 'IOKit', '-framework', 'Security',
                        '-o', work / 'plan'], check=True)
        requests = []
        for program in (['clear', 'draw'] if args.draw else ['clear']):
            state = work / program
            state.mkdir(mode=0o700)
            for name in ('game', 'display', 'session', 'InstallLocks'):
                (state / name).mkdir(mode=0o700)
            flags = ['-DREADY_DRAW=1', '-DREADY_GUEST_TIMING=1', '-ld3dcompiler_47'] if program == 'draw' else []
            if program == 'draw' and args.stream:
                flags.append('-DREADY_TEXTURE=1')
            child = args.detach and program == 'draw'
            if child:
                subprocess.run([args.mingw / 'bin/x86_64-w64-mingw32-clang', HERE / 'tests/win64_launcher.c',
                                '-O2', '-DREADY_DETACH=1', '-o', state / 'game/test.exe'], check=True)
            subprocess.run([args.mingw / 'bin/x86_64-w64-mingw32-clang', HERE / 'tests/d3d11_probe.c',
                            '-O2', '-DREADY_INPUT=1', '-ld3d11', '-ldxgi', '-ldxguid', *flags,
                            '-o', state / ('game/draw.exe' if child else 'game/test.exe')], check=True)
            requests.append(json.loads(subprocess.check_output([work / 'plan', app, state, '--resident-apple'])))
        request = work / 'requests.json'
        request.write_text(json.dumps(requests))
        request.chmod(0o600)
        env = bundled_environment(app, work)
        owner = subprocess.Popen(['/usr/bin/sandbox-exec', '-p', OFFLINE_PROFILE,
            app / 'Contents/MacOS/ReadyEngine', '--data-root', work / 'data', '--skip-permission-setup',
            '--display-library-probe',
            '--exercise-linux-apple-requests', request], env=env, cwd=work, stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, start_new_session=True)
        lines = []
        for data in owner.stdout:
            line = data.decode(errors='replace').strip()
            if line.startswith(('READY_LINUX_', 'READY_RESIDENT_LAUNCHER', 'READY_D3D', 'READY_DXGI',
                                'READY_APPLE_FIXTURE', 'READY_WIN64_CHILD ', 'READY_DISPLAY_LIBRARY acquired=', 'wine:', 'vtest:',
                                'Adapter=', 'D3D11', 'ID3D11', 'IDXGI', 'client:', 'npt:', '[npt]',
                                'render:', 'Ready:', 'Failed ', 'dyld[', 'vtest_client_')):
                print(line, flush=True)
                lines.append(line)
        status = owner.wait()
        owner.stdout.close()
        check_endpoints(work)
        log = '\n'.join(lines)
        count = len(requests)
        if (status or (work / '_dxmt.log').exists() or
                f'READY_RESIDENT_LAUNCHER pid={owner.pid} page_size=4096' not in log or
                log.count(f'READY_LINUX_APPLE dxmt=1 pid={owner.pid}') < count or
                log.count(f'READY_LINUX_APPLE pid={owner.pid} status=0 release=0') != count or
                log.count('failures=0 stopped=1') != count or
                log.count('READY_APPLE_FIXTURE status=0 frame=1 library=1') != count or
                log.count('READY_LINUX_GUEST_OVERLAY_ROUND_TRIP') != count or
                log.count('READY_D3D11_PRESENT=120') != count or
                log.count('READY_D3D11_INPUT keys=3 buttons=3 ') != count or
                log.count('READY_DXGI_ADAPTER gpu=106b:') != count or
                'READY_APPLE_FIXTURE result=0' not in log or 'READY_DISPLAY_LIBRARY acquired=' in log):
            raise SystemExit(f'Apple owner or presentation check failed, status={status}')
        updates = re.findall(r'READY_LINUX_VIEW offered=(\d+) layer_updates=(\d+) metal=(\d+) shown=(\d+)', log)
        if len(updates) != count or any(int(total) != 120 or int(accepted) != 120 or int(metal) != 120
                                         or not 1 < int(shown) <= 120 for total, accepted, metal, shown in updates):
            raise ValueError('incomplete WSD or Metal presentation sequence')
        timing = re.findall(r'READY_LINUX_VIEW_TIMING shown=(\d+) interval_p50_us=(\d+) interval_p90_us=(\d+) '
                            r'receive_to_present_p50_us=(\d+) receive_to_present_p90_us=(\d+)', log)
        if len(timing) != count or any(not (int(n) > 1 and 0 < int(p50) <= int(p90) and 0 < int(a) <= int(b))
                                       for n, p50, p90, a, b in timing):
            raise ValueError('missing or invalid drawable presentation timestamps')
        if args.detach:
            pids = re.findall(r'READY_WIN64_CHILD parent=(\d+) child=(\d+)', log)
            if (len(pids) != 1 or pids[0][0] == pids[0][1] or log.count('READY_WIN64_CHILD detached=1') != 1 or
                    not log.index('READY_D3D11_PRESENT=120') < log.index('READY_WIN64_CHILD detached=1') <
                    log.rindex('READY_D3D11_PRESENT=120')):
                raise ValueError('the drawing session did not outlive its launcher')
        if args.draw:
            if not re.search(r'READY_D3D11_TIMING intervals=119 elapsed_us=[1-9]\d* p50_us=[1-9]\d*', log):
                raise ValueError('missing Windows Present timing')
            samples = re.findall(r'READY_D3D11_PIXELS frame=(\d+) center=(\w+) corner=(\w+)', log)
            frames = range(120) if args.stream else (0, 59, 119)
            if samples != [(str(i), f'ff{255-i:02x}{i+1:02x}ff' if args.stream else 'ffff00ff',
                            'ffff0000' if i & 1 else 'ff000000') for i in frames]:
                raise ValueError('incorrect DXMT samples')
        print(f'Ready Apple owner pid={owner.pid} sessions={count} presents={120 * count}')


if __name__ == '__main__':
    main()
