#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Compare completed presentations from two otherwise identical Ready sessions."""
import argparse
from math import ceil
from pathlib import Path
import re
from statistics import median

FRAME = re.compile(rb'READY_LINUX_FRAME owner=(\d+) renderer=(\d+) frame=(\d+) elapsed_us=(\d+)')
MODE = re.compile(rb'READY_DISPLAY_PROBE READY_DISPLAY_LIBRARY linux-mode (\d+) (\d+) (\d+)')


def measure(path, direct, warmup, seconds):
    frames, modes, renderers = [], set(), set()
    with path.open('rb') as data:
        for line in data:
            mode = MODE.fullmatch(line.strip())
            if mode:
                modes.add(tuple(map(int, mode.groups())))
            if frames and line.startswith((b'READY_DISPLAY_LIBRARY linux-texture overlay=1',
                                           b'READY_DISPLAY_PROBE READY_DISPLAY_LIBRARY unavailable',
                                           b'READY_DISPLAY_LIBRARY linux-title pid=')):
                raise ValueError('overlay, output loss or session exit during measurement')
            frame = FRAME.fullmatch(line.strip())
            if not frame:
                continue
            owner, renderer, index, usec = map(int, frame.groups())
            if (owner == renderer) != direct:
                raise ValueError('unexpected Vulkan route')
            if index != len(frames) + 1 or (frames and usec < frames[-1]) or (not frames and usec):
                raise ValueError('incomplete or multiple frame sequences')
            renderers.add((owner, renderer))
            frames.append(usec)
            if usec >= (warmup + seconds) * 1000000:
                break
    if len(renderers) != 1 or len(modes) != 1 or frames[-1] < (warmup + seconds) * 1000000:
        raise ValueError('missing mode, ambiguous renderer or incomplete measurement interval')
    interval = [t for t in frames if warmup * 1000000 <= t < (warmup + seconds) * 1000000]
    if len(interval) < 2:
        raise ValueError('too few frames')
    times = sorted((b - a) / 1000 for a, b in zip(interval, interval[1:]))
    return modes.pop(), len(interval) / seconds, median(times), times[ceil(0.95 * len(times)) - 1], times[-1]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('ipc', type=Path)
    parser.add_argument('direct', type=Path)
    parser.add_argument('--warmup', type=int, default=20)
    parser.add_argument('--seconds', type=int, default=60)
    args = parser.parse_args()
    if args.warmup < 0 or args.seconds <= 0:
        parser.error('expected a nonnegative warmup and a positive duration')
    baseline = measure(args.ipc, False, args.warmup, args.seconds)
    direct = measure(args.direct, True, args.warmup, args.seconds)
    if baseline[0] != direct[0]:
        parser.error('different display modes')
    print('mode=%dx%d @ %d mHz' % baseline[0])
    for name, result in [('ipc', baseline), ('direct', direct)]:
        print('%s fps=%.2f median_ms=%.2f p95_ms=%.2f max_ms=%.2f' % (name, *result[1:]))
    print('speedup=%.2fx' % (direct[1] / baseline[1]))


if __name__ == '__main__':
    main()
