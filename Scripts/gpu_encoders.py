#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""GPU time by encoder and the GPU timeline of a profiled Ready native Metal session.

Reads the renderer's rows 46 (part of a submission), 47 (pipeline) and 48 (GPU start and end),
and pipelines-PID.txt. Rows 46 and 47 exist only when the profile directory held a file
`encoders`; with `dispatches` too, every compute dispatch is a part of its own. Splitting changes
overlap and barriers, so those times are upper bounds.
"""
import argparse
import collections
import json
from pathlib import Path
import sys

sys.dont_write_bytecode = True
import native_profile

KINDS = {0: 'mixed', 1: 'compute', 2: 'render', 3: 'blit'}
# Upper bounds in ns of the idle gap classes.
GAPS = ((10_000, '< 10 us'), (100_000, '10-100 us'), (1_000_000, '0.1-1 ms'),
        (4_000_000, '1-4 ms'), (16_000_000, '4-16 ms'), (None, '>= 16 ms'))


class Part:
    """One command buffer: a part of a submission (row 46) or a whole one (row 48 alone)."""

    def __init__(self, at, ns=0, work=None, pipeline=0):
        self.at = at              # Commit, or GPU start once known.
        self.ns = ns
        self.work = work          # None for a whole submission.
        self.pipeline = pipeline
        self.gpu = None           # (start, end)
        self.exclusive = ns


def read_names(path):
    """{handle: (kind, functions)} and {handle: [threadgroup sizes]} of a pipelines file."""
    names, sizes = {}, collections.defaultdict(list)
    if path.is_file():
        for line in path.read_text(errors='replace').splitlines():
            field = line.split('\t')
            try:
                if field[0] == 'threadgroup':
                    sizes[int(field[1])].append(field[2])
                elif len(field) >= 4:
                    names[int(field[1])] = (field[0], field[3])
            except (ValueError, IndexError):
                continue      # The last line of a killed renderer.
    return names, dict(sizes)


def load(run):
    """(parts, frame times, pipeline labels) of a run directory or its raw folder."""
    folder = run/'raw' if (run/'raw').is_dir() else run
    # A renderer inside a game ends with it: its trace may stop in the middle. The parts before that are whole.
    record = run/'run.json'
    inside = record.is_file() and json.loads(record.read_text()).get('route') == 'in-process'
    found = native_profile.streams(folder, unfinished=inside)
    frames = [row[1] for path in found.get('host', []) for row in native_profile.read(path)
              if row[0] == 1]
    parts, open_parts, hashes, pid = [], {}, {}, None
    for path in found.get('renderer', []):
        pid = path.name.split('.')[0].rsplit('-', 1)[1]
        for kind, start, end, a, b, c, d, _ in native_profile.read(path):
            if kind == 46:
                open_parts[a] = part = Part(start, b, c, d)
                parts.append(part)
            elif kind == 47:
                hashes[a] = f'{b:016x}'
            elif kind == 48:
                # The writer puts a part's row 48 right after its row 46.
                part = open_parts.pop(a, None)
                if part is None:
                    part = Part(start, end-start)
                    parts.append(part)
                part.at, part.gpu = start, (start, end)
    names, sizes = read_names(folder/f'pipelines-{pid}.txt')
    labels = dict(hashes)
    for handle, (_, functions) in names.items():
        labels[handle] = functions
    for handle, seen in sizes.items():
        if handle in labels:
            more = f' +{len(seen)-3}' if len(seen) > 3 else ''
            labels[handle] += f" [{' '.join(seen[:3])}{more}]"
    return parts, frames, labels


def bucket(count):
    if count < 2:
        return str(count)
    low = 1 << (count.bit_length()-1)
    return f'{low}-{2*low-1}'


def encoder_class(part, labels):
    if part.work is None:
        return 'submission', '-', '-'
    kind = KINDS.get(part.work & 255, 'other')
    draws, dispatches = part.work >> 24 & 0xfffff, part.work >> 44
    count = {'compute': bucket(dispatches), 'render': bucket(draws)}.get(kind, '-')
    name = labels.get(part.pipeline, f'#{part.pipeline}') if part.pipeline else '-'
    return kind, name, count


def timeline(parts):
    """Merge the GPU intervals. Sets each part's time not already covered by an earlier start."""
    busy = total = 0
    high = first = None
    gaps = [[0, 0] for _ in GAPS]
    for part in sorted((p for p in parts if p.gpu), key=lambda p: p.gpu):
        start, end = part.gpu
        total += end-start
        if high is None:
            first = high = start
        if start > high:
            index = next(i for i, (limit, _) in enumerate(GAPS) if limit is None or start-high < limit)
            gaps[index][0] += 1
            gaps[index][1] += start-high
        part.exclusive = max(0, end-max(start, high))
        busy += part.exclusive
        high = max(high, end)
    return dict(span=high-first if high is not None else 0, busy=busy, overlap=total-busy, gaps=gaps)


def summarize(parts, frames, labels, start=0, end=None, given_frames=None):
    """Select [start, end) seconds from the first frame, else from the first part."""
    origin = min(frames) if frames else min((p.at for p in parts), default=0)
    low = origin+start*1e9
    high = float('inf') if end is None else origin+end*1e9
    chosen = [p for p in parts if low <= p.at < high]
    count = sum(low <= t < high for t in frames) or given_frames
    if not count:
        raise ValueError('No frames in the host stream. Give --frames N')
    line = timeline(chosen)
    classes = collections.defaultdict(lambda: [0, 0, 0])      # parts, ns, exclusive ns
    for part in chosen:
        total = classes[encoder_class(part, labels)]
        total[0] += 1
        total[1] += part.ns
        total[2] += part.exclusive
    return dict(frames=count, parts=len(chosen), untimed=sum(p.gpu is None for p in chosen),
                classes=sorted(classes.items(), key=lambda x: (-x[1][2], x[0])), timeline=line)


def text(result, top):
    frames, line = result['frames'], result['timeline']
    everything = sum(v[2] for _, v in result['classes'])
    out = [f"{result['parts']} command buffers over {frames} frames",
           'GPU ms/frame: excl = not covered by an earlier one, raw = its own two timestamps',
           f"{'excl':>8} {'raw':>8} {'n/frame':>8} {'avg ms':>8} {'share':>6}  kind count pipeline"]
    for (kind, name, count), (n, ns, exclusive) in result['classes'][:top]:
        out.append(f'{exclusive/1e6/frames:8.3f} {ns/1e6/frames:8.3f} {n/frames:8.2f} {ns/1e6/n:8.3f} '
                   f'{100*exclusive/max(1, everything):5.1f}%  {kind} {count} {name}')
    rest = result['classes'][top:]
    if rest:
        out.append(f'{sum(v[2] for _, v in rest)/1e6/frames:8.3f} ms/frame in {len(rest)} more classes')
    out.append(f"{everything/1e6/frames:8.3f} ms/frame in all")
    if result['untimed']:
        out.append(f"{result['untimed']} without GPU start and end: not on the timeline")
    span = line['span']
    if not span:
        out.append('No row 48: no calibrated GPU clock, so no timeline')
        return '\n'.join(out)
    idle = span-line['busy']
    out.append(f"Timeline {span/1e9:.3f} s: busy {line['busy']/1e6/frames:.3f} ms/frame "
               f"({100*line['busy']/span:.1f} %), idle {idle/1e6/frames:.3f} ms/frame, "
               f"overlap {line['overlap']/1e6/frames:.3f} ms/frame")
    for (_, label), (n, ns) in zip(GAPS, line['gaps']):
        out.append(f'  gaps {label:>10}: {n/frames:8.2f} per frame, {ns/1e6/frames:8.3f} ms/frame')
    return '\n'.join(out)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('run', type=Path, help='run directory or its raw folder')
    parser.add_argument('--from', dest='start', type=float, default=0, help='seconds from the first frame')
    parser.add_argument('--to', dest='end', type=float)
    parser.add_argument('--top', type=int, default=25)
    parser.add_argument('--frames', type=int, help='frame count, when there is no host stream')
    args = parser.parse_args(argv)
    try:
        parts, frames, labels = load(args.run)
        print(text(summarize(parts, frames, labels, args.start, args.end, args.frames), args.top))
    except (OSError, ValueError) as error:
        sys.exit(str(error))


if __name__ == '__main__':
    main()
