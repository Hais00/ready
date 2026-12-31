#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Pass private Swift launch plans for two offline PEs through one signed GPU owner."""

import argparse
from contextlib import ExitStack
import errno
import fcntl
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import threading
import uuid

from test_host import HERE, OFFLINE_PROFILE, READY
from test_apple import bundled_environment, debug_app
from test_owner import check_endpoints
from test_resident import check_presentations


class FirstFrameDiagnostic:
    """Ask the pinned FEX watchdog for a snapshot. Never signal or stop an owner."""
    def __init__(self, path, seconds=60):
        self.request = path / 'dump-request'
        self.seconds = seconds
        self.timer = None

    def snapshot(self):
        try:
            self.request.touch(mode=0o600)
            print('READY_TEST first-frame-pending snapshot=requested', flush=True)
        except OSError as error:
            print(f'READY_TEST snapshot-error={error.errno}', flush=True)

    def close(self):
        if self.timer:
            self.timer.cancel()
            self.timer.join()
            self.timer = None
        try:
            self.request.unlink(missing_ok=True)
        except OSError as error:
            print(f'READY_TEST cleanup-error={error.errno}', flush=True)

    def observe(self, line):
        if line.startswith('READY_WINE_SLOT child=accepted '):
            self.close()
            self.timer = threading.Timer(self.seconds, self.snapshot)
            self.timer.start()
        elif self.timer and line.startswith(('READY_LINUX_FRAME ', 'READY_DISPLAY_LIBRARY linux-first-frame ',
                                             'READY_LINUX_TITLE ')):
            self.close()


def plans(work, args):
    play = READY / 'Sources/ReadyLauncher/Play'
    modules = args.bin / 'Modules' if (args.bin / 'Modules').is_dir() else args.bin
    subprocess.run(['swiftc', '-parse-as-library', '-I', modules, HERE / 'tests/ProfileProbe.swift',
                    play / 'ReadyLinuxWineProfile.swift', play / 'ReadyLinuxLaunchAdmission.swift',
                    args.bin / 'libLauncherCore.a', '-framework', 'IOKit', '-framework', 'Security',
                    '-o', work / 'plan'], check=True)
    entries = []
    programs = ['direct11', 'direct12']
    if args.recovery:
        programs.insert(1, 'recovery')
    for program in programs:
        state = work / program
        state.mkdir(mode=0o700)
        for folder in ('game', 'display', 'session', 'InstallLocks'):
            (state / folder).mkdir(mode=0o700)
        child = program in {f'direct{n}' for n in args.child}
        renderer = 'input11' if args.embedded and program == 'direct11' else program
        if args.stream:
            renderer = renderer.replace('direct', 'stream')
        image = ('bootstrap' if args.detach else 'launcher') if child else renderer
        shutil.copyfile(args.guest_probes / f'{image}.exe', state / 'game/test.exe')
        if child:
            shutil.copyfile(args.guest_probes / f'{renderer}.exe', state / 'game/draw.exe')
            (state / 'game/draw.exe').chmod(0o600)
            if args.auto_child:
                config = state / 'game/EasyAntiCheat'
                config.mkdir(mode=0o700)
                (config / 'Settings.json').write_text(json.dumps({'executable': 'draw.exe'}))
        (state / 'game/test.exe').chmod(0o600)
        entry = json.loads(subprocess.check_output([work / 'plan', args.app, state, '--resident']))
        if entry['arguments'] != ['two words', 'a$b'] or entry['image'] != str(state / 'game/test.exe'):
            raise ValueError('incorrect game image or store argument boundary')
        for field in ('installation', 'workingDirectory', 'lockRoot', 'sockets', 'home', 'image'):
            if str(Path(entry[field]).resolve(strict=True)) != entry[field]:
                raise ValueError(f'noncanonical launch field {field}')
        entries.append(entry)
    if len({request['home'] for request in entries}) != len(entries):
        raise ValueError('overlapping test profiles')
    busy = work / 'busy'
    busy.mkdir(mode=0o700)
    return [dict(entries[0], generation=str(uuid.uuid4()).upper(), imageSHA256='0' * 64),
            dict(entries[0], generation=str(uuid.uuid4()).upper(), home=str(busy)), *entries]


def check_children(log, pid, children, detached=False, resident=False):
    # Wine services may open the Vulkan loader to inspect an adapter. Keep
    # those clients separate from the process that actually presented.
    rendered = set()
    win32 = re.findall(r'READY_WIN64_CHILD parent=(\d+) child=(\d+)', log)
    if len(win32) != len(set(children)) or any(parent == child for parent, child in win32):
        raise ValueError('Windows process identity did not change')
    expected = 'READY_WIN64_CHILD detached=1' if detached else 'READY_WIN64_CHILD exit=0'
    if log.count(expected) != len(win32) or len(re.findall(r'READY_WIN64_CHILD (?:exit|detached)=', log)) != len(win32):
        raise ValueError('incorrect child application handoff')
    if resident:
        slots = re.findall(r'READY_WINE_SLOT linux_pid=(\d+) launcher=(\d+)', log)
        adopted = re.findall(r'READY_WINE_SLOT child=accepted linux_pid=(\d+)', log)
        if (len(slots) != len(win32) or any(owner == parent for owner, parent in slots) or
                [owner for owner, _ in slots] != adopted):
            raise ValueError('missing Linux exec in the original slot')
        if re.search(r'READY_LINUX_GRAPHICS child=\d+ draws=\d+ submits=\d+ presents=[1-9]', log):
            raise ValueError('renderer used child Vulkan IPC')
        direct = re.findall(rf'READY_LINUX_DIRECT owner={pid} draws=(\d+) submits=(\d+) '
                            r'presents=120 outstanding=0 failures=0', log)
        if len(direct) != 2 or any(int(a) < 120 or int(b) < 120 for a,b in direct):
            raise ValueError('missing owner Vulkan submissions or incomplete cleanup')
        for section in log.split('READY_WINE_SLOT child=accepted ')[1:]:
            section = section.partition('READY_LINUX_DIRECT ')[0]
            complete = re.search(r'READY_D3D(11|12)_PRESENT=120', section)
            if not complete or expected not in section or (section.index(expected) < complete.start()) != detached:
                raise ValueError('incorrect child lifetime or rendering')
            rendered.add(int(complete[1]))
    clients = re.findall(r'READY_LINUX_GRAPHICS owner=(\d+) child=(\d+) linux=(\d+)', log)
    if len({child for _, child, _ in clients}) != len(clients):
        raise ValueError('duplicate guest process identity')
    for owner, child, guest in clients:
        stats = re.findall(rf'READY_LINUX_GRAPHICS child={child} draws=(\d+) submits=(\d+) '
                           r'presents=(\d+) outstanding=0 failures=0', log)
        if int(owner) != pid or int(child) == pid or not int(guest) or len(stats) != 1:
            raise ValueError('invalid owner or incomplete child cleanup')
        draws, submits, presents = map(int, stats[0])
        if not (draws or submits or presents):
            continue
        if draws < 120 or submits < 120 or presents != 120:
            raise ValueError('child did not complete all draws on the owner')
        section = log.split(f'READY_LINUX_GRAPHICS child={child} draws=', 1)[0].rsplit('linux-resume frame=', 1)[-1]
        versions = re.findall(r'READY_D3D(11|12)_PRESENT=120', section)
        if len(versions) != 1 or expected not in section:
            raise ValueError('missing child D3D sequence')
        complete = 'READY_D3D' + versions[0] + '_PRESENT=120'
        if (section.index(expected) < section.index(complete)) != detached:
            raise ValueError('launcher returned at the wrong stage')
        rendered.add(int(versions[0]))
    if rendered != set(children):
        raise ValueError('missing or unexpected child renderer')


def check(log, pid, requests, children=(), detached=False, retire_surface=False, embedded=False, vendor=None,
          stream=False, resident=False, mac_return=None):
    role = 'LAUNCHER' if embedded else 'DISPLAY'
    if f'READY_RESIDENT_{role} pid={pid} page_size=4096' not in log:
        raise ValueError('unexpected owner PID or page size')
    devices = re.findall(rf'READY_DISPLAY_LIBRARY acquired=(\w+:\w+) pid={pid}', log)
    if len(devices) != 1 or log.count('READY_DISPLAY_LIBRARY acquired=') != 1:
        raise ValueError('expected one GPU acquisition')
    if vendor and not devices[0].startswith({'nvidia': '10de:', 'amd': '1002:'}[vendor]):
        raise ValueError('unexpected owner adapter')
    status = re.findall(rf'linux-title pid={pid} status=(-?\d+) frames=(\d+)', log)
    recovery = len(requests) == 5
    failure = -errno.ENODEV if retire_surface else 42
    expected = [os.EX_PROTOCOL, -errno.EWOULDBLOCK, 0, *([failure] if recovery else []), 0]
    if status != [(str(code), '120' if code in (0, failure) else '0') for code in expected]:
        raise ValueError(f'unexpected title results {status}')
    for request, code in zip(requests, expected, strict=True):
        generation = request['generation']
        if log.count(f'linux-first-frame {generation}') != int(code in (0, failure)):
            raise ValueError('incorrect frame admission')
        if log.count(f'linux-exit {generation} {code}') != 1:
            raise ValueError('incorrect exit generation')
        if not code and not (Path(request['home']) / 'prefix-vulkan/system.reg').is_file():
            raise ValueError('missing private Linux prefix')
        if code == -errno.EWOULDBLOCK and any(Path(request['home']).iterdir()):
            raise ValueError('a busy home was modified')
    if log.count(f'READY_LINUX_TITLE pid={pid} status=0 release=0') != 2:
        raise ValueError('the Linux address window did not retire')
    if log.count('READY_DXGI_ADAPTER gpu=' + devices[0]) != 2:
        raise ValueError('the two titles did not select the owner adapter')
    if recovery and ('READY_WIN64_RECOVERY frames=120 pixels=491520 errors=0' not in log or
                     f'READY_LINUX_TITLE pid={pid} status=42 release=0' not in log or
                     'READY_LINUX_VK cleanup failed' in log):
        raise ValueError('incomplete recovery from a failed guest')
    handoffs = re.findall(rf'linux-transfer pid={pid} gpu={devices[0]} status=0 readback=52445931 frame=1 offscreen=1', log)
    if len(handoffs) != 1 + int(retire_surface):
        raise ValueError('incorrect number of successful resident output transfers')
    if retire_surface:
        events = re.findall(r'READY_DISPLAY_LIBRARY (linux-transfer|recover-output|linux-texture released-lost-output|'
                            r'linux-resume frame=1 offscreen=1|linux-timing)', log)
        if events != ['linux-transfer', 'linux-timing', 'linux-timing', 'recover-output',
                      'linux-texture released-lost-output', 'linux-transfer',
                      'linux-resume frame=1 offscreen=1', 'linux-timing']:
            raise ValueError('a lost output was reused or the next title preceded library recovery')
    if mac_return:
        results = re.findall(r'READY_LINUX_STREAM transport=(\w+) frames=(\d+) bytes=(\d+) shown=(\d+)', log)
        picks = re.findall(r'READY_LINUX_MAILBOX offered=120 selected=(\d+) replaced=(\d+) cancelled=0 status=0', log)
        if picks and (len(picks) != 2 or any(int(n) + int(r) != 120 or int(n) == 0 for n, r in picks)):
            raise ValueError('incomplete pre-encode mailbox')
        expected_packets = [n for n, _ in picks] if picks else ['120', '120']
        if (len(results) != 2 or [row[1] for row in results] != expected_packets or
                any(mode != mac_return or int(size) <= 0 or not 0 < int(shown) <= int(n)
                    for mode, n, size, shown in results)
                or log.count('READY_LINUX_STREAM first-drawable=presented') != 2
                or 'READY_LINUX_KMS registered=' in log):
            raise ValueError('incomplete Mac return, drawable or transport mismatch')
        stats = re.findall(r'READY_FIXTURE_STATS frames=120 fps=(\d+) shown=(\d+) display_fps=(\d+)', log)
        if len(stats) != 2 or any(min(map(int, row)) <= 0 or int(row[1]) > 120 for row in stats):
            raise ValueError('missing or stale game / Metal FPS counters')
    else:
        check_presentations(log, len(expected) - 2, 1 if retire_surface else None)
    check_children(log, pid, children, detached, resident)
    if embedded:
        statuses = re.findall(r'READY_RESIDENT_FIXTURE status=(-?\d+) frame=(\d+) library=1', log)
        overlays = re.findall(r'linux-texture overlay=([01]) frame=(\d+)', log)
        if (statuses != [(str(code), str(int(i >= 2))) for i, code in enumerate(expected)] or
                log.count('linux-offscreen-ready') != len(expected) + 1 or
                f'READY_RESIDENT_FIXTURE done=1 launches={len(expected)}' not in log or
                'READY_DISPLAY_PROBE display-exit code=0' not in log or 'READY_DISPLAY_LIBRARY visible' in log):
            raise ValueError('missing AppKit presentation or library return')
        if mac_return:
            changes = re.findall(r'READY_DISPLAY_PROBE pyrowave-overlay visible=([01])', log)
            if changes != ['1', '0'] * 2 or log.count('READY_LINUX_GUEST_OVERLAY_ROUND_TRIP') != 2:
                raise ValueError('incomplete AppKit menu round trip')
        elif (log.count('READY_LINUX_GUEST_OVERLAY_ROUND_TRIP') != len(expected) - 2 or
                [state for state, _ in overlays] != ['1', '0'] * (len(expected) - 2) or
                any(int(b[1]) <= int(a[1]) for a, b in zip(overlays[::2], overlays[1::2], strict=True))):
            raise ValueError('Qt did not display the overlay and resume the guest')
        pointer = re.findall(r'READY_D3D11_INPUT keys=3 buttons=3 x=(\d+) y=(\d+)', log)
        if len(pointer) != 1 or abs(int(pointer[0][0]) - 320) > 1 or abs(int(pointer[0][1]) - 180) > 1:
            raise ValueError('missing Win64 input in the resident window')
    for version in (11, 12):
        if f'READY_D3D{version}_PRESENT=120' not in log:
            raise ValueError('missing presentation sequence')
        samples = re.findall(rf'READY_D3D{version}_PIXELS frame=(\d+) center=(\w+) corner=(\w+)', log)
        frames = range(120) if stream else (0, 59, 119)
        if samples != [(str(i), f'ff{255-i:02x}{i+1:02x}ff' if stream else 'ffff00ff',
                        'ffff0000' if i & 1 else 'ff000000') for i in frames]:
            raise ValueError('incorrect Direct3D pixels')
    if 'READY_LINUX_GPU lkl_halt=0' not in log or 'READY_LINUX_GPU openpci_released=1' not in log:
        raise ValueError('incomplete backend teardown')
    print(f'Ready pid={pid} gpu={devices[0]} wrong hash and busy home rejected, '
          f'titles={len(expected)-2} presents={120*(len(expected)-2)} recovery={int(recovery)}')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('app', 'bin', 'data-root', 'guest-probes'):
        parser.add_argument('--' + name, required=True, type=lambda s: Path(s).resolve(strict=True))
    parser.add_argument('--vendor', choices=('amd', 'nvidia'))
    parser.add_argument('--work', type=Path, help='short private directory with room for two test prefixes')
    parser.add_argument('--mac-return', choices=('pyrowave', 'framebuffer'),
                        help='exercise a signed AppKit layer instead of direct scanout')
    parser.add_argument('--plans-only', action='store_true')
    parser.add_argument('--embedded', action='store_true',
                        help='drive the actual signed AppKit window and embedded Qt owner from the debug UI')
    parser.add_argument('--stream', action='store_true',
                        help='sample a changing D3D11 texture and D3D12 upload buffer on every frame')
    parser.add_argument('--recovery', action='store_true',
                        help='exercise a failed Vulkan guest with live objects between the two D3D sessions')
    parser.add_argument('--retire-surface', action='store_true',
                        help='retire the test output after the recovery fixture exits and verify a new Qt surface')
    parser.add_argument('--child', type=int, action='append', choices=(11, 12), default=[],
                        help='start this Direct3D program from a separate Win64 launcher in the Linux session')
    parser.add_argument('--shared-memory', action='store_true',
                        help='require shared coherent mappings in both resident streaming fixtures')
    parser.add_argument('--auto-child', action='store_true',
                        help='check the default route using the fixture metadata, without enabling environment switches')
    parser.add_argument('--resident-child', action='store_true',
                        help='require direct owner Vulkan dispatch from the Wine child')
    parser.add_argument('--detach', action='store_true', help='exit the Win64 launcher without waiting for its child')
    parser.add_argument('--guest-dumps', type=Path,
                        help='new private directory for a one-time FEX snapshot after 60s without a first frame')
    parser.add_argument('--profile-vulkan', action='store_true', help='aggregate CPU cost per Vulkan command at exit')
    parser.add_argument('--vk-mode', choices=('generic', 'scratch', 'cache', 'both', 'fast'))
    parser.add_argument('--trace-vulkan', action='store_true', help='include the bounded Vulkan command trace')
    parser.add_argument('--presentation', nargs=5, metavar=('MODE', 'IMAGES', 'QUEUE', 'FLIGHT', 'ASYNC'),
                        help='verify resident Mac video settings, e.g. mailbox 3 3 3 on')
    parser.add_argument('--async-compute', action='store_true',
                        help='require PyroWave on a distinct Vulkan compute family')
    parser.add_argument('--hud-clocks', action='store_true', help='check GPU markers and graph values on live Mac frames')
    args = parser.parse_args()
    if args.auto_child:
        if args.resident_child:
            parser.error('select either --auto-child or --resident-child')
        args.resident_child = True
    if args.hud_clocks and not args.mac_return:
        parser.error('--hud-clocks requires --mac-return')
    if args.async_compute and (args.mac_return != 'pyrowave' or not args.presentation or
            args.presentation[0] != 'mailbox' or args.presentation[3] == '1' or args.presentation[4] != 'on'):
        parser.error('--async-compute requires PyroWave and asynchronous Mailbox at depth 2 or 3')
    if args.presentation:
        mode, images, render, flight, worker = args.presentation
        if (not args.mac_return or mode not in ('fifo', 'immediate', 'mailbox') or
                images not in tuple('2345678') or render not in tuple('12345678') or
                flight not in tuple('123') or worker not in ('on', 'off')):
            parser.error('--presentation needs --mac-return, fifo/immediate/mailbox, 2..8 1..8 1..3 and on/off')
    if args.guest_dumps and (not args.resident_child or args.plans_only):
        parser.error('--guest-dumps requires an active offline --resident-child test')
    if args.mac_return:
        args.embedded = True
    if args.embedded and (args.retire_surface or args.recovery or args.stream):
        parser.error('run the input fixture separately from recovery and streaming')
    if args.retire_surface:
        args.recovery = True
    if args.shared_memory and not (args.stream and args.resident_child and set(args.child) == {11, 12}):
        parser.error('--shared-memory needs --stream --resident-child --child 11 --child 12')
    if args.resident_child and (not args.child or args.recovery):
        parser.error('--resident-child needs --child and a normal output')
    if args.detach and not args.child:
        parser.error('--detach needs at least one --child')
    with tempfile.TemporaryDirectory(prefix='rlt-', dir=args.work or '/private/tmp') as tmp, ExitStack() as stack:
        work = Path(tmp).resolve()
        requests = plans(work, args)
        if args.plans_only:
            print('Swift title requests, argument boundaries and separate home directories passed')
            return
        request = work / 'titles.json'
        request.write_text(json.dumps(requests))
        request.chmod(0o600)
        busy = os.open(work / 'busy', os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW)
        stack.callback(os.close, busy)
        fcntl.flock(busy, fcntl.LOCK_EX | fcntl.LOCK_NB)
        env = {k: v for k, v in os.environ.items() if not k.startswith(('READY_', 'DYLD_', 'FEXDARWIN_', 'MallocNanoZone'))}
        env.update(TMPDIR=str(work) + '/', READY_DISPLAY_LIBRARY_LINUX_TITLE_TEST=str(request),
                   READY_DISPLAY_LIBRARY_LINUX_TRANSFER_TEST='1', READY_DISPLAY_LIBRARY_LINUX_OFFSCREEN_TEST='1')
        app = args.app
        launch = ['--resident-display-probe', '--data-root', args.data_root]
        if args.embedded:
            temporary = stack.enter_context(tempfile.TemporaryDirectory(prefix='.debug-display-', dir=app.parent))
            marker = '--exercise-linux-resident-requests'
            app = debug_app(app, args.bin, Path(temporary).resolve(), marker.encode())
            env = bundled_environment(app, work)
            launch = ['--data-root', work / 'data', '--display-library', '--skip-permission-setup', marker, request]
            env.update(READY_DISPLAY_LIBRARY_LINUX_TRANSFER_TEST='1', READY_DISPLAY_LIBRARY_LINUX_OFFSCREEN_TEST='1',
                       READY_DISPLAY_LIBRARY_SECONDS='180',
                       READY_DISPLAY_LIBRARY_QUIT_WHEN_DONE='1')
            if args.mac_return:
                env.update(READY_DISPLAY_LIBRARY_STREAM=args.mac_return, READY_DISPLAY_LIBRARY_LOCAL='1',
                           READY_DISPLAY_LIBRARY_LINUX_STREAM_MODE='1920x1080@60')
        if args.presentation:
            env.update(READY_PRESENT_MODE=mode, READY_SWAPCHAIN_IMAGES=images, READY_RENDER_QUEUE=render,
                       READY_FRAMES_IN_FLIGHT=flight, READY_PRESENT_ASYNC=worker)
        if args.async_compute:
            env['READY_LINUX_ASYNC_COMPUTE'] = '1'
        if args.hud_clocks:
            env['READY_HUD_GPU_CLOCK'] = '1'
        if args.retire_surface:
            env.update(READY_DISPLAY_LIBRARY_TEST_LINK_LOSS='1',
                       READY_DISPLAY_LIBRARY_LINUX_LOSS_GENERATION=requests[3]['generation'])
        if args.shared_memory and not args.auto_child:
            env['READY_DISPLAY_LIBRARY_LINUX_ALIAS'] = '1'
        if args.resident_child:
            env['READY_DISPLAY_LIBRARY_LINUX_FRAME_TRACE'] = '1'
            if not args.auto_child:
                env['READY_DISPLAY_LIBRARY_LINUX_RESIDENT_CHILD'] = 'draw.exe'
        diagnostic = None
        if args.guest_dumps:
            location = args.guest_dumps.resolve()
            if len(os.fsencode(location)) > 960:
                parser.error('guest dump directory path too long')
            location.mkdir(mode=0o700)
            if location.stat().st_mode & 0o077:
                parser.error('guest dump directory is not private')
            env['FEXDARWIN_DUMP_DIR'] = str(location)
            diagnostic = FirstFrameDiagnostic(location)
            stack.callback(diagnostic.close)
        if args.profile_vulkan:
            env['READY_LINUX_VK_PROFILE'] = '1'
        if args.vk_mode:
            env['READY_LINUX_VK_MODE'] = args.vk_mode
        if args.trace_vulkan:
            env['READY_DISPLAY_LIBRARY_LINUX_VK_TRACE'] = '1'
        if args.vendor:
            env['READY_LINUX_GPU_VENDOR'] = args.vendor
        owner = subprocess.Popen(['/usr/bin/sandbox-exec', '-p', OFFLINE_PROFILE,
            app / 'Contents/MacOS/ReadyEngine', *launch], env=env, cwd=work, stdin=subprocess.PIPE,
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, start_new_session=True)
        lines = []
        for raw in owner.stdout:
            line = raw.decode(errors='replace').strip()
            if line.startswith('READY_DISPLAY_PROBE READY_DISPLAY_LIBRARY '):
                line = line.removeprefix('READY_DISPLAY_PROBE ')
            if diagnostic:
                diagnostic.observe(line)
            if line.startswith(('READY_DISPLAY_LIBRARY action ', 'READY_LINUX_GPU_PROFILE ')):
                continue
            if line.startswith(('READY_RESIDENT_DISPLAY ', 'READY_DISPLAY_LIBRARY ', 'READY_LINUX_TITLE ',
                                'READY_WIN64_TRIANGLE ',
                                'READY_RESIDENT_LAUNCHER ', 'READY_RESIDENT_FIXTURE ', 'READY_DISPLAY_PROBE display-exit ',
                                'READY_LINUX_GUEST_OVERLAY_ROUND_TRIP', 'READY_FIXTURE_STATS ', 'READY_FIXTURE_CLOCKS ', 'READY_GPU_CLOCK ', 'READY_LINUX_STATS ', 'READY_LINUX_STREAM ', 'READY_PYROWAVE ',
                                'READY_DISPLAY_PROBE pyrowave-overlay ', 'READY_WIN64_PRESENT ', 'READY_WIN64_SURFACE ',
                                'READY_LINUX_KMS ', 'READY_VIDEO ',
                                'READY_LINUX_MAILBOX ', 'READY_LINUX_COMPUTE ', 'READY_LINUX_WSI ', 'READY_PRESENT policy', 'READY_KMS_POLICY ', 'READY_KMS_MAILBOX ',
                                'READY_LINUX_LAYOUT ', 'READY_LINUX_GPU lkl_halt=', 'READY_LINUX_GPU openpci_released=',
                                'READY_LINUX_GPU step=', 'READY_LINUX_GPU module=', 'READY_LINUX_GPU start_failed',
                                'READY_LINUX_GPU reset=', 'READY_LINUX_GPU pci=', 'READY_LINUX_GPU lkl_start_kernel=',
                                'READY_LINUX_GPU bound_driver=', 'READY_LINUX_GPU ram_mb=', 'HOST_EXEC_',
                                'BRIDGE_FIRST_FAILURE ', 'READY_WIN64_RECOVERY ', 'READY_TRIANGLE_DEVICE ',
                                'READY_LINUX_FRAME ', 'READY_LINUX_GRAPHICS ', 'READY_LINUX_ROUTE ', 'READY_WIN64_CHILD ', 'READY_LINUX_DIRECT ', 'READY_WINE_SLOT ', 'READY_LINUX_MEMORY ',
                                'triangle check ', 'triangle Vulkan ', 'READY_D3D', 'READY_DXGI', 'READY_LINUX_VK ', 'READY_LINUX_VK_COST ',
                                'D3D12 line ', 'wine:')) or re.search(r'RELA [0-9]+|relocation out of range', line):
                lines.append(line)
                print(line, flush=True)
        code = owner.wait()
        owner.stdin.close()
        owner.stdout.close()
        if code:
            raise SystemExit(f'GPU owner exited with status {code}')
        check_endpoints(work)
        if args.hud_clocks:
            clocks = re.findall(r'READY_FIXTURE_CLOCKS backend=(\w+) game=([1-9]\d*) output=([1-9]\d*) gpu=([1-9]\d*) paired=true live=true',
                                '\n'.join(lines))
            if [r[0] for r in clocks] != ['linux', 'linux']:
                raise ValueError(f'incomplete native clock or graph mismatch: {clocks}')
        if args.presentation:
            log = '\n'.join(lines)
            asynchronous = worker == 'on'
            depth = int(flight) if asynchronous else 1
            effective = 'fifo' if not asynchronous and mode == 'mailbox' else mode
            expected = (f'READY_VIDEO linux mode={mode} images={images} queue={render} '
                        f'flight={flight} async={1 if asynchronous else 2}')
            if expected not in log:
                raise ValueError('presentation settings did not reach the title')
            if f'READY_LINUX_STREAM policy mode={effective} async={int(asynchronous)} flight={depth} sync={int(effective != "immediate")}' not in log:
                raise ValueError('incorrect Linux output policy')
            counts = re.findall(r'READY_LINUX_WSI requested=(\d+) images=(\d+)', log)
            if len(counts) < 2 or any(int(n) != max(int(request), int(images)) for request, n in counts):
                raise ValueError('incorrect swapchain depth')
            if asynchronous:
                early = args.mac_return == 'pyrowave' and effective == 'mailbox' and depth > 1
                if early and log.count('READY_LINUX_MAILBOX offered=120 ') != 2:
                    raise ValueError('expected pre-encode selection for both titles')
                if args.async_compute:
                    families = re.findall(r'READY_LINUX_COMPUTE active=1 render_family=(\d+) encode_family=(\d+) preencode=1', log)
                    if len(families) < 2 or any(r == e for r, e in families):
                        raise ValueError('distinct compute family unavailable')
                jobs = re.findall(r'READY_LINUX_STREAM pipeline submitted=([1-9]\d*) delivered=(\d+) replaced=(\d+) peak=(\d+) status=0', log)
                if len(jobs) != 2 or any(int(n) + int(r) != int(total) or not 1 <= int(peak) <= depth or
                        ((early or effective != 'mailbox') and int(r)) for total, n, r, peak in jobs):
                    raise ValueError('invalid Linux queue depth or missing output')
        if args.auto_child:
            selected = sum(line.startswith('READY_LINUX_ROUTE child=auto ') for line in lines)
            if selected != len(set(args.child)):
                raise ValueError(f'unexpected automatic child selection count, got {selected}')
        if args.shared_memory:
            active = [line for line in lines if re.match(r'READY_LINUX_MEMORY shared=[1-9]', line)]
            if len(active) != 2:
                raise ValueError('missing direct coherent mappings in a streaming title')
        check('\n'.join(lines), owner.pid, requests, args.child, args.detach, args.retire_surface, args.embedded,
              args.vendor, args.stream, args.resident_child, args.mac_return)


if __name__ == '__main__':
    main()
