#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Verify an opt-in Linux bridge transfer on the signed resident Qt owner."""

import argparse
import os
from pathlib import Path
import re
import subprocess


def check_presentations(log, count, lost=None):
    events = re.findall(r'READY_DISPLAY_LIBRARY linux-(timing |texture (?:returned-to-library|released-lost-output) )', log)
    expected = ['timing ', 'texture returned-to-library '] * count
    if lost is not None:
        expected[2 * lost + 1] = 'texture released-lost-output '
    if events != expected:
        raise ValueError('premature return to library or incomplete presentation')
    timings = re.findall(r'linux-timing intervals=119 elapsed_us=(\d+) p50_us=(\d+) p90_us=(\d+) max_us=(\d+)', log)
    if len(timings) != count:
        raise ValueError('missing owner presentation timing')
    for row in timings:
        elapsed, median, p90, longest = map(int, row)
        if not 0 < median <= p90 <= longest <= elapsed:
            raise ValueError('invalid owner presentation timing')


def verify(lines, pid, offscreen, vendor, guest=False, vulkan=False, present=False, d3d=0, mappings=False):
    log = '\n'.join(lines)
    if f'READY_RESIDENT_DISPLAY pid={pid} page_size=4096' not in log:
        raise ValueError('the signed 4 KiB owner did not start')
    devices = re.findall(r'READY_DISPLAY_LIBRARY acquired=(\w+:\w+) pid=(\d+)', log)
    if len(devices) != 1 or devices[0][1] != str(pid):
        raise ValueError('expected one OpenPCI acquisition in the owner')
    gpu = devices[0][0]
    if vendor and not gpu.startswith({'nvidia': '10de:', 'amd': '1002:'}[vendor]):
        raise ValueError('unexpected adapter')
    transfer = re.findall(rf'READY_DISPLAY_LIBRARY linux-transfer pid={pid} gpu={gpu} '
                          rf'status=0 readback=52445931 frame=(\d+) offscreen={int(offscreen)}', log)
    if len(transfer) != 1:
        raise ValueError('missing or duplicate resident transfer')
    after = log.split('READY_DISPLAY_LIBRARY linux-transfer ', 1)[1]
    if 'READY_DISPLAY_LIBRARY input test-controller selection=' not in after:
        raise ValueError('the library did not handle navigation after the transfer')
    if offscreen:
        rendered = re.search(r'offscreen frames-rendered=(\d+)', after)
        if not rendered or int(rendered[1]) < 120 or 'first-frame present=success' in log:
            raise ValueError('invalid offscreen frame sequence')
    elif 'READY_DISPLAY_LIBRARY visible' not in after or 'first-frame present=success' not in log:
        raise ValueError('no confirmed monitor presentation')
    frames = re.search(r'READY_DISPLAY_LIBRARY shutdown frames=(\d+) status=0', after)
    if not frames or int(frames[1]) <= int(transfer[0]):
        raise ValueError('no completed library frame after the transfer')
    if guest:
        layout = log.find('READY_LINUX_LAYOUT page=4096 ')
        if layout < 0 or layout >= log.index('READY_DISPLAY_LIBRARY acquired='):
            raise ValueError('Linux address space was not reserved before the driver')
        launches = re.findall(rf'linux-guest pid={pid} image=([\w-]+) status=(-?\d+)', after)
        if vulkan:
            if d3d:
                counters = re.search(r'linux-vulkan draws=(\d+) submits=(\d+) maps=(\d+) allocations=(\d+) '
                                     r'outstanding=0 failures=0', after)
                if (launches != [('window', '0'), (f'd3d{d3d}', '0')] or f'READY_DXGI_ADAPTER gpu={gpu}' not in after or
                        f'READY_D3D{d3d}_PRESENT=120' not in after or not counters or not int(counters[2]) or
                        not int(counters[4]) or 'DXVK: v' not in after or
                        (d3d == 12 and 'vkd3d-proton - build:' not in after)):
                    raise ValueError('Direct3D backend, adapter or submission count missing')
                expected_pixels = [(str(i), 'ffff00ff', 'ffff0000' if i & 1 else 'ff000000') for i in (0, 59, 119)]
                samples = re.findall(rf'READY_D3D{d3d}_PIXELS frame=(\d+) center=(\w+) corner=(\w+)', after)
                if samples != expected_pixels or int(counters[1]) < 120 or not int(counters[3]):
                    raise ValueError('Direct3D draw or readback mismatch')
            else:
                expected = [('window', '0')] if present else []
                extra = 8 if mappings else 0
                if mappings:
                    expected.append(('mapping-lifetime', '0'))
                    if 'READY_MAPPING transfers=8 explicit=4 implicit=4 absent=8' not in after:
                        raise ValueError('incomplete Linux shadow mapping cleanup')
                expected.append(('triangle', '39'))
                counters = (f'linux-vulkan draws=120 submits={120+extra} maps={120+extra} '
                            f'allocations={2+extra} outstanding=0 failures=0')
                if (launches != expected or f'READY_TRIANGLE_DEVICE gpu={gpu} ' not in after or
                        'READY_WIN64_TRIANGLE frames=120 pixels=491520 covered=1152 errors=0' not in after or
                        counters not in after):
                    raise ValueError('incomplete guest triangle or adapter mismatch')
            if present:
                check_presentations(after, 1)
                overlay = re.findall(r'linux-texture overlay=([01]) frame=(\d+)', after)
                if ([x[0] for x in overlay] != ['1', '0'] or int(overlay[0][1]) >= int(overlay[1][1]) or
                        'linux-texture returned-to-library frame=' not in after or
                        (not d3d and 'READY_WIN64_PRESENT frames=120' not in after) or
                        'linux-wsi presents=120 overlay=1 resumed=1' not in after):
                    raise ValueError('Win32 surface, Qt presentation or overlay transition missing')
        elif launches != [('win64', '37'), ('linux-workers', '38'), ('exit-workers', '0'),
                          ('missing', '-8'), ('win64-again', '37')]:
            raise ValueError('unexpected guest launch sequence')
        n = 0 if vulkan else 6
        marker = f'linux-return pid={pid} gpu={gpu} queries={n} transfers={n} readback=52445932'
        if after.count(marker) != 1:
            raise ValueError('guest callback or owner readback failed')
        resumed = re.search(r'linux-resume frame=(\d+)', after.split(marker)[1])
        if not resumed or int(resumed[1]) >= int(frames[1]):
            raise ValueError('library stopped rendering after guest exit')
    if 'READY_LINUX_GPU lkl_halt=0' not in after or 'READY_LINUX_GPU openpci_released=1' not in after:
        raise ValueError('resident backend did not release the GPU')
    return gpu, int(frames[1])


def verify_sensor_profile(lines, gpu):
    records = re.findall(r"^READY_DISPLAY_LIBRARY gpu-sensors v1 (\d+) (\d+) ([a-z0-9.-]{1,31}) (\d+) (\d+)$",
                         "\n".join(lines), re.M)
    if len(records) != 1:
        raise ValueError("the resident driver did not publish exactly one sensor inventory")
    vendor, device, driver, supported, retry = records[0]
    if (f"{int(vendor):04x}:{int(device):04x}" != gpu or not int(supported) or
            (int(supported) | int(retry)) >> 56):
        raise ValueError("inconsistent GPU sensor inventory")
    print(f"Driver {driver} supported={int(supported):#x} count={int(supported).bit_count()} retry={int(retry):#x}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--app', type=Path, required=True)
    parser.add_argument('--data-root', type=Path, required=True, help='test catalog with at least two selectable cards')
    parser.add_argument('--vendor', choices=('amd', 'nvidia'))
    parser.add_argument('--sensors', action='store_true', help='require an inventory matching the acquired PCI device')
    parser.add_argument('--guest-probes', type=Path, help='trusted output of build_probes.py')
    parser.add_argument('--vulkan', action='store_true', help='run Win64 Vulkan rendering and verify all pixels')
    parser.add_argument('--mapping-lifetime', action='store_true', help='also verify explicit and implicit Vulkan unmaps')
    parser.add_argument('--present', action='store_true', help='also present the Win64 swapchain in the Qt scene')
    parser.add_argument('--d3d', type=int, choices=(11, 12), help='exercise Direct3D via Ready GPU modules')
    output = parser.add_mutually_exclusive_group()
    output.add_argument('--offscreen', action='store_true')
    output.add_argument('--connector')
    args = parser.parse_args()
    if args.mapping_lifetime:
        if args.d3d:
            parser.error('--mapping-lifetime needs the Vulkan probe without Direct3D')
        args.vulkan = True
    if args.d3d:
        args.present = True
    if args.present:
        args.vulkan = True
    if args.vulkan and not args.guest_probes:
        parser.error('--vulkan requires --guest-probes')
    exe = args.app.resolve() / 'Contents/MacOS/ReadyEngine'
    if not (args.data_root / 'library.pb').is_file():
        parser.error('the probe needs a private library.pb fixture')
    env = {k: v for k, v in os.environ.items() if not k.startswith(('READY_', 'DYLD_', 'FEXDARWIN_'))}
    env.update(READY_DISPLAY_LIBRARY_LINUX_TRANSFER_TEST='1', READY_DISPLAY_LIBRARY_SECONDS='8')
    if args.offscreen:
        env['READY_DISPLAY_LIBRARY_LINUX_OFFSCREEN_TEST'] = '1'
    if args.connector:
        env['READY_DISPLAY_CONNECTOR'] = args.connector
    if args.vendor:
        env['READY_LINUX_GPU_VENDOR'] = args.vendor
    if args.guest_probes:
        # Exercise the launcher's allocator choice even from a shell which
        # already disabled the high Darwin nano-zone mapping.
        env.pop('MallocNanoZone', None)
        env['READY_DISPLAY_LIBRARY_LINUX_GUEST_TEST'] = str(args.guest_probes.resolve(strict=True))
    if args.vulkan:
        env['READY_DISPLAY_LIBRARY_LINUX_VULKAN_TEST'] = '1'
    if args.mapping_lifetime:
        env['READY_DISPLAY_LIBRARY_LINUX_MAP_TEST'] = '1'
    if args.present:
        env['READY_DISPLAY_LIBRARY_LINUX_PRESENT_TEST'] = '1'
    if args.d3d:
        env['READY_DISPLAY_LIBRARY_LINUX_D3D_TEST'] = str(args.d3d)
    lines = []
    task = subprocess.Popen([exe, '--resident-display-probe', '--data-root', args.data_root.resolve()],
                            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            env=env, start_new_session=True)
    # Keep the control pipe open until the resident timer ends the probe.
    # Neither a failed assertion nor an output timeout should kill a GPU owner.
    for data in task.stdout:
        line = data.decode(errors='replace').strip()
        if 'vkd3d-proton - build:' in line:
            lines.append(line)
            print(line.split('vkd3d-proton - build:', 1)[-1].strip(), flush=True)
        if line.startswith(('READY_RESIDENT_DISPLAY ', 'READY_DISPLAY_LIBRARY ', 'READY_LINUX_GPU ', 'READY_LINUX_LAYOUT ',
                            'READY_TRIANGLE_DEVICE ', 'READY_WIN64_TRIANGLE ', 'READY_WIN64_PRESENT ',
                            'READY_DXGI_ADAPTER ', 'READY_D3D', 'READY_LINUX_D3D ', 'READY_MAPPING ')):
            lines.append(line)
        if line.startswith('READY_DISPLAY_LIBRARY linux-transfer '):
            try:
                task.stdin.write(b'focus 1\ntest-controller right\ntest-controller left\n')
                task.stdin.flush()
            except BrokenPipeError:
                pass
        if line.startswith(('READY_DISPLAY_LIBRARY linux-', 'READY_DISPLAY_LIBRARY gpu-sensors ',
                            'READY_DISPLAY_LIBRARY shutdown ', 'READY_LINUX_VK ',
                            'READY_TRIANGLE_DEVICE ', 'READY_WIN64_TRIANGLE ', 'READY_WIN64_PRESENT ',
                            'READY_WIN64_SWAPCHAIN ', 'triangle check ', 'triangle Vulkan ', 'READY_DXGI_ADAPTER ',
                            'READY_D3D', 'READY_LINUX_D3D ', 'READY_MAPPING ',
                            'READY_DISPLAY_LIBRARY error=', 'READY_DISPLAY_LIBRARY input test-controller ')):
            print(line, flush=True)
    status = task.wait()
    task.stdin.close()
    task.stdout.close()
    if status:
        raise SystemExit(f'resident probe exited with status {status}')
    try:
        gpu, frames = verify(lines, task.pid, args.offscreen, args.vendor,
                             args.guest_probes is not None, args.vulkan, args.present, args.d3d, args.mapping_lifetime)
        if args.sensors:
            verify_sensor_profile(lines, gpu)
    except ValueError as error:
        raise SystemExit(str(error)) from error
    print(f'Ready owner pid={task.pid} gpu={gpu} frames={frames} offscreen={int(args.offscreen)} released=1')


if __name__ == '__main__':
    main()
