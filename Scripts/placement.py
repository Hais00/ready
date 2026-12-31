#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""One page from the placement-PID.txt files of a run made with --placement."""
import sys
from collections import defaultdict
from pathlib import Path

AGES = ('<=250ms', '<=500ms', '<=1s', '<=2s', '<=4s', '<=16s', 'older', 'never')
MIB = 1 << 20


def fields(line):
    kind, _, rest = line.partition(' ')
    return kind, dict(x.split('=', 1) for x in rest.split())


def read(run):
    folder = run/'raw' if (run/'raw').is_dir() else run
    for path in sorted(folder.glob('placement-*.txt')):
        lines = path.read_text(errors='replace').split('\n')[:-1]  # An unfinished line is dropped.
        if lines:
            yield fields(lines[0])[0], [fields(x) for x in lines[1:]]


def size(n):
    if n < 1024:
        return f'{n:.0f} B'
    return f'{n/MIB:.2f} MiB' if n >= MIB/10 else f'{n/1024:.1f} KiB'


def share(part, whole):
    return f'{100*part/whole:.1f} %' if whole else 'n/a'


def client(lines):
    heaps, buffers, used, pages, passes = {}, {}, set(), defaultdict(list), []
    for kind, f in lines:
        if kind == 'heap':
            heaps[f['handle']] = f
        elif kind == 'buffer':
            buffers[f['handle']] = f
        elif kind == 'contents':
            used.add(f['handle'])
        elif kind == 'pages':
            pages[f['handle']].append(f)
        elif kind == 'sampler':
            passes.append(int(f['pass_us']))
    print('GAME PROCESS: shared heaps and buffers of 64 KiB or more, over the whole run')
    for name, items in (('heaps', heaps), ('buffers', buffers)):
        wc = [x for x in items.values() if x['wc'] == '1']
        print(f"  {name}: {len(items)}, {size(sum(int(x['length']) for x in items.values()))}; "
              f"write-combined {len(wc)}, {size(sum(int(x['length']) for x in wc))}")
    standalone = sum(x['heap'] == '0' for x in buffers.values())
    print(f"  of the buffers: {standalone} standalone, contents called on {len(used & buffers.keys())}, "
          f"not mapped from the renderer {sum(x['direct'] == '0' for x in buffers.values())}")
    if not pages:
        print('  no buffer over 1 MiB was sampled')
        return
    print(f"  sampled over 1 MiB: {len(pages)} buffers. Page state at the last sample of each, "
          f"16 KiB pages by time since last change:")
    print('    handle       size  changed/sample  peak in 2 s  ' + ' '.join(f'{a:>7}' for a in AGES))
    total = [0]*len(AGES)
    rows = []
    for handle, series in pages.items():
        last = series[-1]
        ages = [int(x) for x in last['age'].split(',')]
        total = [a+b for a, b in zip(total, ages)]
        samples = sum(int(x['samples']) for x in series)
        changed = sum(int(x['changed']) for x in series)
        rows.append((changed, handle, int(last['length']), changed/max(samples, 1),
                     max(int(x['recent']) for x in series), ages))
    for _, handle, length, rate, recent, ages in sorted(rows, key=lambda r: -r[0])[:8]:
        print(f'    {handle:>6} {size(length):>11} {rate:>14.1f} {recent:>12}  ' + ' '.join(f'{a:>7}' for a in ages))
    print(f"    all {size(sum(r[2] for r in rows))}: never changed {share(total[-1], sum(total))}; "
          f"never changed buffers {sum(r[0] == 0 for r in rows)} of {len(rows)}")
    if passes:
        print(f'  sampler pass: median {sorted(passes)[len(passes)//2]/1000:.1f} ms')


def renderer(lines):
    total, classes, slots, declare, barrier, heaps = defaultdict(float), defaultdict(lambda: [0, 0]), {}, defaultdict(int), defaultdict(int), set()
    for kind, f in lines:
        if kind == 'window':
            for k, v in f.items():
                total[k] = max(total[k], float(v)) if k in ('t', 'unbound_read_pipelines', 'pipelines') else total[k] + float(v)
        elif kind == 'bytes':
            classes[f['class']][0] += int(f['submission'])
            classes[f['class']][1] += int(f['frame'])
        elif kind == 'slot':
            s = slots.setdefault((f['stage'], int(f['slot']), f['access']), defaultdict(int))
            for k, v in f.items():
                if k in ('stage', 'slot', 'access'):
                    continue
                if k == 'len_max':
                    s[k] = max(s[k], int(v))
                elif k == 'len_min':
                    if int(f['bounded']):
                        s[k] = min(s.get(k) or int(v), int(v))
                else:
                    s[k] += int(v)
        elif kind == 'declare':
            heaps.update(x for x in f.pop('heaps', '').split(',') if x)
            for k, v in f.items():
                declare[k] = max(declare[k], int(v)) if k == 'buffers' else declare[k] + int(v)
        elif kind == 'barrier':
            for k, v in f.items():
                barrier[k] += int(v)
    if not total['shared_ops'] and not classes:
        return set()
    print('\nRENDERER: reads from shared memory')
    frames, subs, ops = total['frames'], total['submissions'], total['ops']
    print(f"  {total['t']:.1f} s, {frames:.0f} frames, {subs:.0f} submissions, {ops:.0f} draws and dispatches; "
          f"collector {total['cost_us']/1000:.0f} ms of CPU")
    if not ops:
        return
    reading, open_ = total['shared_ops'], total['unbounded_ops']
    print(f"  draws/dispatches that read a shared buffer: {reading:.0f} ({share(reading, ops)} of all)")
    print(f"    every such read bounded: {reading-open_:.0f} ({share(reading-open_, reading)}); "
          f"some read without a known end: {open_:.0f}")
    print(f"    writing a shared slot: {total['writing_ops']:.0f}; all draws/dispatches that read through addresses: "
          f"{total['unbound_read_ops']:.0f} ({share(total['unbound_read_ops'], ops)}, "
          f"{total['unbound_read_pipelines']:.0f} of {total['pipelines']:.0f} pipelines); that may write through "
          f"one: {total['unbound_write_ops']:.0f}")
    per = frames or subs
    unit = 'frame' if frames else 'submission'
    print(f'  distinct bytes, mean per {unit} (summed over its submissions | once per frame):')
    for name in ('bounded', 'vertex', 'index', 'indirect', 'ahead', 'unbounded', 'vertex_open', 'blit', 'all'):
        sub, frame = classes.get(name, (0, 0))
        once = size(frame/frames) if frames else 'n/a'
        print(f'    {name:<12} {size(sub/per):>12} | {once:>12}')
    ahead, every = classes.get('ahead', (0, 0))[0], classes.get('all', (0, 0))[0]
    print(f"    'ahead' (bounded, vertex, index, indirect) is {share(ahead, every)} of the bytes in 'all', where an "
          f"unbounded read counts to the buffer's end")
    print(f"    of 'ahead', in buffers the same submission also writes: {share(total['written_overlap'], ahead)}")
    print(f'  slots by distinct bytes, per {unit}:')
    print(f'    stage    slot access    binds    uses bounded  len min..max        pairs/sub  pairs/fr    bytes/{unit}')
    ranked = sorted(slots.items(), key=lambda x: (-x[1]['bytes_submission'], -x[1]['uses']))
    for (stage, slot, access), s in ranked[:12]:
        lens = f"{s['len_min']}..{s['len_max']}" if s['bounded'] else '-'
        print(f"    {stage:<8} {slot:>4} {access:<6} {s['binds']/per:>8.1f} {s['uses']/per:>7.1f} {share(s['bounded'], s['uses']):>7}  "
              f"{lens:<18} {s['pairs_submission']/max(subs, 1):>9.1f} {s['pairs_frame']/max(frames, 1):>9.1f} "
              f"{size(s['bytes_submission']/per):>16}")
    if len(ranked) > 12:
        print(f'    ... {len(ranked)-12} more')
    print(f"  declarations per {unit}: useResource of shared buffers {declare['use_resource']/per:.1f} "
          f"(writing {declare['use_resource_write']/per:.1f}), useHeap of any heap {declare['use_heap']/per:.1f}")
    print(f"  heaps declared by useHeap: {','.join(sorted(heaps, key=int)) or 'none'}")
    print(f"  barriers per {unit}: " + ', '.join(f'{k} {v/per:.1f}' for k, v in sorted(barrier.items()) if v))
    return heaps


def main():
    if len(sys.argv) != 2:
        sys.exit('Usage: placement.py RUN')
    files = list(read(Path(sys.argv[1])))
    if not files:
        sys.exit('No placement-PID.txt in this run. Was it made with --placement?')
    shared, declared = set(), set()
    for kind, lines in sorted(files, key=lambda x: x[0] != 'client'):
        if kind == 'client':
            client(lines)
            shared.update(f['handle'] for k, f in lines if k == 'heap')
        else:
            # The test client's self-check is a second renderer that draws nothing.
            if any(k == 'window' and float(f['ops']) for k, f in lines):
                declared |= renderer(lines) or set()
    if declared and shared:
        print(f"  of those, shared heaps of 64 KiB or more: {len(declared & shared)}")


if __name__ == '__main__':
    main()
