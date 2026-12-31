#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Compare alternating direct runs. One separate stderr file per launch."""
import argparse
import json
from math import ceil
from pathlib import Path
import re
from statistics import median

from compare_child import FRAME, measure


def sample(path, immediate=False, nvml=False):
    mode, fps, p50, p95, peak = measure(Path(path), True, 20, 60)
    timestamps, devices, renderer, flags = [], [], set(), set()
    sensors, nvml_times, direct_owners = {}, [], []
    pipelines = []
    in_window = False
    exit_status, direct_stats, maps = [], [], []
    pending_composition = False
    for line in path.read_bytes().splitlines():
        if line.startswith(b'READY_DISPLAY_PROBE '):
            line = line[len(b'READY_DISPLAY_PROBE '):]
        if any(tag in line for tag in (b'READY_LINUX_VK_COST ', b'READY_LINUX_VK call=', b'READY_LINUX_KMS_TIME ')):
            raise ValueError('profiling enabled')
        match = FRAME.fullmatch(line)
        if match:
            owner, process, index, us = map(int, match.groups())
            renderer.add((owner, process))
            if index != len(timestamps) + 1 or owner != process:
                raise ValueError('second session or IPC renderer')
            if timestamps and us < timestamps[-1]:
                raise ValueError('frame time moved backwards')
            timestamps.append(us)
            in_window = 20000000 <= us < 80000000
        acquired = re.search(rb'READY_DISPLAY_LIBRARY acquired=(\w+:\w+) pid=(\d+)', line)
        if acquired:
            devices.append((acquired[1].decode(), int(acquired[2])))
        pipeline = re.search(rb'READY_LINUX_KMS pipeline queued=(\d+) completed=(\d+) owner_wait_ns=(\d+)', line)
        if pipeline:
            queued, completed, wait = map(int, pipeline.groups())
            if not immediate or not queued or queued != completed:
                raise ValueError('incomplete or unexpected KMS worker')
            pipelines.append(dict(queued=queued, completed=completed, owner_wait_ns=wait))
        if b'READY_LINUX_KMS vsync=off immediate=accepted' in line:
            if timestamps and timestamps[-1] >= 20000000 and 'immediate' not in flags:
                raise ValueError('late VSync change')
            flags.add('immediate')
        if re.search(rb'READY_LINUX_KMS .*fallback=', line):
            raise ValueError('KMS or VSync fallback')
        if b'READY_LINUX_KMS Qt composition' in line or b'linux-texture overlay=1' in line:
            pending_composition = True
        if re.search(rb'READY_LINUX_KMS completed=\d+ overlay=0 handoff=1', line):
            pending_composition = False
        if in_window and pending_composition:
            raise ValueError('Qt composition during measurement')
        result = re.search(rb'READY_LINUX_TITLE pid=(\d+) status=(-?\d+) release=(-?\d+)', line)
        if result:
            exit_status.append(tuple(map(int, result.groups())))
        mapping = re.search(rb'READY_LINUX_MEMORY shared=(\d+) shared_bytes=(\d+) staged=(\d+) staged_bytes=(\d+)', line)
        if mapping:
            maps.append(dict(zip(('shared', 'shared_bytes', 'staged', 'staged_bytes'), map(int, mapping.groups()))))
        if in_window and (b'overlay=1' in line or b'Qt composition' in line or b' unavailable' in line):
            raise ValueError('output or overlay changed')
        reported = re.search(rb'READY_LINUX_DIRECT owner=(\d+) draws=\d+ submits=\d+ presents=(\d+) outstanding=(\d+) failures=(\d+)', line)
        if reported and int(reported[2]):
            direct_owners.append(int(reported[1]))
            direct_stats.append(tuple(map(int, reported.groups()[1:])))
        if re.search(rb'READY_LINUX_GRAPHICS child=\d+ .*presents=[1-9]', line):
            raise ValueError('IPC presentation in direct session')
        if b'READY_NVML t=' in line:
            flags.add('nvml')
            stamp = re.search(rb'READY_NVML t=([\d.]+)', line)
            if in_window and stamp:
                nvml_times.append(float(stamp[1]))
        if in_window:
            for field, regex in [('gpu_percent', rb'READY_NVML .* util=(\d+)/'),
                                 ('vram_mib', rb'READY_NVML_MEM vram_used_mib=(\d+)/'),
                                 ('power_w', rb'READY_NVML .* power_w=([\d.]+)'),
                                 ('temperature_c', rb'READY_NVML .* temp=(\d+)')]:
                value = re.search(regex, line)
                if value:
                    sensors.setdefault(field, []).append(float(value[1]))
        for marker, pattern in [
                ('child', rb'READY_WINE_SLOT child=accepted '),
                ('kms', rb'READY_LINUX_KMS registered=\d+ .*async=1'),
                ('handoff', rb'READY_LINUX_KMS completed=\d+ overlay=0 handoff=1'),
                ('submitted', rb'READY_LINUX_KMS submitted=\d+'),
                ('shared', rb'READY_LINUX_MEMORY shared=[1-9]'),
                ('direct', rb'READY_LINUX_DIRECT owner=\d+ draws=[1-9]\d* submits=[1-9]\d* presents=[1-9]'),
                ('released', rb'READY_LINUX_GPU openpci_released=1')]:
            if re.search(pattern, line):
                flags.add(marker)
    expected = {'child', 'kms', 'handoff', 'submitted', 'shared', 'direct', 'released'}
    if immediate:
        expected.add('immediate')
    if nvml:
        expected.add('nvml')
    if flags != expected or len(devices) != 1 or renderer != {(devices[0][1], devices[0][1])}:
        raise ValueError('incompatible devices or route markers: ' + str(sorted(flags ^ expected)))
    if direct_owners != [devices[0][1]]:
        raise ValueError('owner counters missing or ambiguous')
    frames, outstanding, failures = direct_stats[0]
    if frames != len(timestamps):
        raise ValueError('direct statistics do not match trace length')
    if len(exit_status) != 1 or exit_status[0][0] != devices[0][1] or exit_status[0][2]:
        raise ValueError('missing or ambiguous guest exit or unsuccessful release')
    if not any(row['shared'] for row in maps):
        raise ValueError('missing shared mapping counters')
    if nvml:
        # The sampler sleeps for 2 s in 50 ms slices after each query.
        # Report observed spacing separately from the launch setting.
        if len(nvml_times) < 2:
            raise ValueError('missing NVML samples inside the window')
        gaps = [b - a for a, b in zip(nvml_times, nvml_times[1:])]
        if min(gaps) < 1.9:
            raise ValueError('unexpectedly frequent NVML samples')
        sensors['interval_s'] = gaps
    selected = [t for t in timestamps if 20000000 <= t < 80000000]
    times = sorted((b - a) / 1000 for a, b in zip(selected, selected[1:]))
    worst = times[-ceil(len(times) / 100):]
    if sum(worst) == 0:
        raise ValueError('no nonzero intervals')
    return dict(pipelines=pipelines, guest_status=exit_status[0][1], outstanding=outstanding, failures=failures, maps=maps,
                adapter=devices[0][0], mode=mode, accepted=len(selected), fps=fps,
                low_1pct=1000 * len(worst) / sum(worst), median_ms=p50, p95_ms=p95,
                p99_ms=times[ceil(.99 * len(times)) - 1], peak_ms=peak,
                sensors={k: dict(samples=len(v), median=median(v), peak=max(v)) for k, v in sensors.items()})


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('logs', nargs='+', type=Path, help='A1 B1 A2 B2 A3 B3 ...')
    parser.add_argument('--immediate', action='store_true')
    parser.add_argument('--nvml', action='store_true')
    args = parser.parse_args()
    if len(args.logs) < 6 or len(args.logs) % 2 or len({p.resolve() for p in args.logs}) != len(args.logs):
        parser.error('at least three distinct pairs required')
    rows = [sample(p, args.immediate, args.nvml) for p in args.logs]
    if len({(r['mode'], r['adapter']) for r in rows}) != 1:
        parser.error('different hardware or modes')
    if any(len({bool(r['pipelines']) for r in arm}) != 1 for arm in (rows[::2], rows[1::2])):
        parser.error('inconsistent KMS worker selection within a series')
    print(json.dumps({'A': rows[::2], 'B': rows[1::2]}, indent=2))


if __name__ == '__main__':
    main()
