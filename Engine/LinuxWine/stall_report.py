#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Read the stall logs of one session (bridge/ReadyStallLog.h) and say what held each picture up."""
import argparse
from collections import Counter
from dataclasses import dataclass, field
from pathlib import Path
import re


@dataclass
class Thread:
    pid: int
    tid: int
    name: str
    state: str
    cpu: float
    vulkan: str = ''
    call: str = ''
    since: float = 0
    same: bool = False
    translating: bool = False
    fault: str = ''
    windows: list = field(default_factory=list)
    host: list = field(default_factory=list)


@dataclass
class Look:
    at: float
    threads: list = field(default_factory=list)


@dataclass
class Event:
    pid: int
    at: float
    took: float
    tid: int
    name: str
    call: str
    args: str
    result: int
    text: str
    waker: str
    delay: float


@dataclass
class Stop:
    number: int
    ms: float
    clock: str
    began_us: float
    ended: bool
    work: dict = field(default_factory=dict)
    processes: list = field(default_factory=list)
    looks: list = field(default_factory=list)
    events: list = field(default_factory=list)


THREAD = re.compile(r'  thread (-?\d+) "(.*?)" (\w+)(?: cpu=([\d.]+))?( translating)?(?: (vk\w+|vk\?) since=(-?[\d.]+))?'
                    r'(?: (\w+|\?)\((.*?)\) since=(-?[\d.]+))?( same)?$')
EVENT = re.compile(r' done at=(-?[\d.]+) took=([\d.]+) thread (\d+) "(.*?)" ([\w?]+)(?:\((.*?)\))? result=(-?\d+)(?: \[(.*?)\])?'
                   r'(?: woken-by=(-?\d+) "(.*?)" delay=(-?[\d.]+))?$')


def read(files):
    """The stops in order. The process that shows pictures has the header, the others add what they saw."""
    stops, extra = {}, []
    for path in files:
        pid = int(path.name.rsplit('.', 2)[1])
        stop = look = thread = None
        for line in path.read_text(errors='replace').splitlines():
            if line.startswith('stop '):
                number = int(line.split()[1])
                fields = dict(part.split('=', 1) for part in line.split()[2:])
                look = thread = None
                if 'ms' in fields:
                    stop = Stop(number, float(fields['ms'].rstrip('+')), fields['at'], float(fields['began-us']), not fields['ms'].endswith('+'))
                    stops[number] = stop
                else:
                    stop = Stop(number, 0, '', 0, True)
                    extra.append(stop)
            elif stop is None:
                continue
            elif line.startswith(' work '):
                stop.work = {k: float(v.rstrip('%')) for k, v in (p.split('=') for p in line.split()[1:])}
            elif line.startswith(' process '):
                stop.processes.append(line.split()[1:])
            elif line.startswith(' look '):
                look = Look(float(line.split('at=')[1].split()[0]))
                stop.looks.append(look)
            elif line.startswith('  thread ') and look and (m := THREAD.match(line)):
                thread = Thread(pid, int(m[1]), m[2], m[3], float(m[4] or 0), m[6] or '', f'{m[8]}({m[9]})' if m[8] else '',
                                float(m[10] or m[7] or 0), bool(m[11]), bool(m[5]))
                look.threads.append(thread)
            elif line.startswith('    fault') and thread:
                thread.fault = line.split(None, 1)[1]
            elif line.startswith('    windows') and thread:
                thread.windows = line.split()[1:]
            elif line.startswith('    host') and thread:
                thread.host = line.split()[1:]
            elif line.startswith(' done ') and (m := EVENT.match(line)):
                stop.events.append(Event(pid, float(m[1]), float(m[2]), int(m[3]), m[4], m[5], m[6] or '', int(m[7]), m[8] or '',
                                         m[10] or '', float(m[11] or 0)))
    for other in extra:
        if other.number in stops:
            stops[other.number].looks += other.looks
            stops[other.number].events += other.events
    for stop in stops.values():
        stop.events.sort(key=lambda e: e.at)
    return [stops[n] for n in sorted(stops)]


NAMES = {'access', 'getdents64', 'mkdir', 'newfstatat', 'open', 'openat', 'readlink', 'rename', 'stat', 'statx', 'unlink'}


def cause(stop):
    """The most likely one, in a few words. It is a guess from what took most of the stop: the lines below it decide."""
    looks = max(len(stop.looks), 1)
    faults = Counter((t.name or str(t.tid), t.fault.split('+')[0]) for look in stop.looks for t in look.threads if t.fault)
    if faults and faults.most_common(1)[0][1] / looks > .4:
        return 'memory from a disk: ' + faults.most_common(1)[0][0][1]
    if stop.work.get('translate', 0) > stop.ms / 2:
        return 'translation of code'
    ended = [(e.took, e.call) for e in stop.events if 0 < e.at <= stop.ms + 1]
    took = max(((t, c) for t, c in ended if c in NAMES), default=(0, ''))
    if took[0] > stop.ms * .4:
        return 'names of files: ' + took[1]
    took = max(((t, c) for t, c in ended if c.startswith('vk') and not c.startswith('vkWait')), default=(0, ''))
    if took[0] > stop.ms / 2:
        return 'the driver: ' + took[1]
    cpu = Counter()
    for look in stop.looks:
        for t in look.threads:
            cpu[t.name or str(t.tid)] += t.cpu
    if cpu and cpu.most_common(1)[0][1] > stop.ms * .4:
        return 'work of ' + cpu.most_common(1)[0][0]
    return 'a wait'


def tell(stop, full):
    print(f'\n#{stop.number} {stop.clock}  {stop.ms:.1f} ms{"" if stop.ended else " and more"}  {cause(stop)}')
    w = stop.work
    if w:
        print(f'   translated code {w["translate"]:.1f} ms, page-ins {w["page-ins"]:.0f}',
              *(f'· {p[1]} {p[2].split("=")[1]} ms' for p in stop.processes))
    cpu = Counter()
    for look in stop.looks:
        for t in look.threads:
            cpu[t.pid, t.tid, t.name] += t.cpu
    print('   working:', ', '.join(f'{n[2] or n[1]} {ms:.0f} ms' for n, ms in cpu.most_common(5) if ms >= 1) or 'nobody')
    # What came from a disk, or was being written to it, while a thread touched it.
    faults = Counter((t.name or str(t.tid), t.fault) for look in stop.looks for t in look.threads if t.fault)
    for (name, fault), looks in faults.most_common(4):
        print(f'   {name} waited for the memory of {fault} in {looks} of {len(stop.looks)} looks')
    # The calls that ended last before the picture came back: each one let the next go on.
    last = [e for e in stop.events if e.at <= stop.ms + 1 and e.took >= 3]
    for e in last[-(40 if full else 8):]:
        print(f'   +{e.at:7.1f}  {e.name or e.tid} [{e.pid}] ended {e.call} after {e.took:.1f} ms'
              + (f' {e.text}' if e.text else '') + (f' · woken by {e.waker} {e.delay:.2f} ms before' if e.waker else ''))
    if full:
        for look in stop.looks[:3]:
            for t in look.threads:
                if t.same:
                    continue
                print(f'   +{look.at:7.1f}  {t.name or t.tid} [{t.pid}] {t.state} {t.vulkan} {t.call}')
                for label, frames in ('windows', t.windows), ('host', t.host):
                    if frames:
                        print(f'               {label}: {" < ".join(frames[:8])}')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('folder', type=Path, help='a measurement folder of Ready, or the directory with the logs')
    parser.add_argument('--above', type=float, default=0, help='only stops of at least so many milliseconds')
    parser.add_argument('--full', action='store_true', help='with the stacks of the first looks')
    args = parser.parse_args()
    files = sorted(args.folder.glob('*.[0-9]*.txt'))
    if not files:
        raise SystemExit('no stall logs in ' + str(args.folder))
    stops = [s for s in read(files) if s.ms >= args.above]
    print(f'{len(stops)} stops of at least {args.above:g} ms, {len(files)} processes')
    causes = {}
    for stop in stops:
        causes.setdefault(cause(stop), []).append(stop.ms)
    for name, times in sorted(causes.items(), key=lambda c: -sum(c[1])):
        print(f'   {len(times):4}  {sum(times):7.0f} ms, longest {max(times):6.1f}  {name}')
    for stop in stops:
        tell(stop, args.full)


if __name__ == '__main__':
    main()
