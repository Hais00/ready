# SPDX-License-Identifier: GPL-3.0-only
"""What a frame of a saved benchmark cost, and two benchmarks side by side.

Measured values come from the kernel's accounts of processor time (cpu.csv), from thread clocks and from
counters of the code that moved the bytes. Estimated values are spans of wall-clock time that stand for
something else: they include whatever interrupted the thread. The two are never added to each other.
"""
import bisect
import collections
import csv
import json
import re

import native_profile
from common import require

NS = 1_000_000_000
# Threads by who made them. The driver names its own, and the ELF loader passes the names on.
RENDER = re.compile(r'ready-native-local|ready-intake')
RENDERER = re.compile(r'^(?:ready|m2v)-')
PROFILER = re.compile(r'^ready-profile$')
DRIVER = re.compile(r'\[vk|\[nv|nvidia|radv|^vk[A-Z:\[]|mesa|WSI |ac_|disk\$|shader', re.I)
DELIVERY = re.compile(r'app\.ready\.')
# Kinds of rows, see ReadyNativeProfile.h and profile.rs.
SPANS = dict(metal={10: 'capture', 11: 'upload', 12: 'sync_submit', 13: 'publish', 15: 'submit', 17: 'event_wait', 18: 'commit_call', 49: 'twin_collect'},
             transport={28: 'event_delivery'}, drawable={6: 'acquire'},
             renderer={23: 'idle', 24: 'payload_read', 25: 'present_queue', 27: 'packetize', 30: 'encode', 31: 'vulkan_submit', 32: 'drain',
                       38: 'poll', 62: 'compile', 64: 'request_queue', 93: 'creation_ahead', 94: 'submission'})
WAITS = {'metal.event_wait': 'a command buffer waits for an event', 'drawable.acquire': 'the title waits for a drawable',
         'renderer.request_queue': 'a request waits for the render thread', 'renderer.present_queue': 'a picture waits for its turn',
         'renderer.idle': 'the render thread waits for work', 'renderer.drain': 'the render thread waits for the card'}


def interval(run):
    """Start and end of the measured part, on the profiler's clock, and its frames."""
    document = json.loads((run/'benchmark.json').read_text())
    first = int(re.search(r'^first (\d+) ', (run/'timer.log').read_text(), re.M)[1])
    start = first+round(document['offset_s']*NS)
    frames = json.loads((run/'summary.json').read_text())['Data']['frameNumber']
    require(frames > 0, 'The benchmark measured no frames')
    return document, start, start+round(document['summary']['duration_s']*NS), frames


def processor_time(path, start, end):
    """{(pid, thread): (name, ns)} used between two moments, interpolated between the samples around them."""
    series = collections.defaultdict(list)
    names = {}
    with path.open(newline='') as file:
        for row in csv.DictReader(file):
            key = int(row['pid']), int(row['thread'])
            series[key].append((int(row['time_ns']), int(row['user_ns'])+int(row['system_ns'])))
            if row['name']:
                names[key] = row['name']      # The last one: threads take their name after they start.

    def at(samples, moment):
        i = bisect.bisect_right(samples, moment, key=lambda x: x[0])
        if i == 0:
            return 0 if samples[0][0] > moment else samples[0][1]
        if i == len(samples):
            return samples[-1][1]
        (t0, a), (t1, b) = samples[i-1], samples[i]
        return a+(b-a)*(moment-t0)/(t1-t0)

    found = {}
    for key, samples in series.items():
        # A thread that did not exist at the start had used nothing. A process is there from its first look.
        used = at(samples, end)-(at(samples, start) if samples[0][0] <= start or key[1] == 0 else 0)
        if samples[-1][0] >= start and samples[0][0] <= end:
            found[key] = names.get(key, ''), max(0, used)
    return found


def group_of(name, thread, encoding):
    for group, pattern in (('render_thread', RENDER), ('profiler_thread', PROFILER), ('renderer_other_threads', RENDERER), ('driver_threads', DRIVER), ('delivery_threads', DELIVERY)):
        if pattern.search(name):
            return group
    return 'threads_that_commit' if thread in encoding else 'other_threads'


def rows_between(raw, start, end):
    """Totals of the numeric rows that began in the interval."""
    spans, counters, encoding = {}, collections.Counter(), set()
    operations = collections.defaultdict(lambda: [0, 0, 0])
    streams = native_profile.streams(raw, unfinished=True)
    for component, files in streams.items():
        kinds = SPANS.get(component, {})
        wanted = set(kinds) | {'metal': {15, 18, 19, 96}, 'transport': {20}, 'renderer': {21, 27, 31, 37, 50, 52, 94, 95}, 'host': {1}}.get(component, set())
        for path in files:
            for data, words in native_profile.blocks(path):
                kind_column, begins = words[0::8].tolist(), words[1::8].tolist()
                if min(begins) >= end or max(begins) < start-NS:
                    continue
                for i, (kind, t0) in enumerate(zip(kind_column, begins)):
                    if kind not in wanted or not start <= t0 < end:
                        continue
                    _, _, t1, a, b, c, d, thread = words[i*8:i*8+8].tolist()
                    if kind in kinds:
                        total = spans.setdefault(f'{component}.{kinds[kind]}', [0, 0, 0])
                        # A drawable is waited for until the reply came, not until it was usable.
                        length = (b-t0 if kind == 6 and t0 <= b <= t1 else t1-t0)
                        total[0] += 1
                        total[1] += length
                        total[2] = max(total[2], length)
                    if component == 'metal':
                        if kind == 18:
                            encoding.add(thread)
                        elif kind == 15:
                            counters['command_records'] += a
                            counters['inline_bytes'] += b
                        elif kind == 96:
                            counters['commit_cpu_rows'] += 1
                            counters['commit_cpu_ns'] += a+b
                    elif component == 'transport' and kind == 20:
                        entry = operations[a]
                        entry[0] += 1
                        entry[1] += b
                        entry[2] += c != 2
                    elif component == 'renderer':
                        if kind == 27:
                            counters['picture_bytes'] += b
                        elif kind == 50:
                            counters['twin_records'] += a
                            counters['twin_ranges'] += b
                            counters['twin_bytes'] += c
                        elif kind == 52:
                            counters['early_ranges'] += a
                            counters['early_bytes'] += b
                        elif kind == 94:
                            counters['render_cpu_rows'] += 1
                            counters['render_queue_ns'] += b
                            counters['render_cpu_ns'] += c
                            counters['lent_command_bytes'] += d
                        elif kind == 95:
                            counters['border_rows'] += 1
                            counters['copied_bytes'] += a
                            counters['returned_bytes'] += b
                            counters['lent_bytes'] += c
                            counters['room_ns'] += d
                    elif component == 'host':
                        counters['received_bytes'] += b
    return spans, counters, operations, encoding


def costs(run):
    """The document of one run. Everything is per frame unless its name says otherwise."""
    document, start, end, frames = interval(run)
    metadata = json.loads((run/'run.json').read_text())
    in_process = metadata.get('route') == 'in-process'
    spans, count, operations, encoding = rows_between(run/'raw', start, end)
    ms = lambda ns: round(ns/1e6/frames, 4)
    kib = lambda size: round(size/1024/frames, 2)
    measured, estimated, missing = {}, {}, []

    census = run/'processes/processes.csv'
    if census.is_file():
        with census.open(newline='') as file:
            roles = {int(row['pid']): row['role'] for row in csv.DictReader(file)}
        # The idle window of another copy of Ready may be open beside the one that started the game.
        ready = re.search(r'^game \d+ host \d+ ready (\d+) ', (run/'timer.log').read_text(), re.M)
        roles = {pid: role for pid, role in roles.items() if role != 'launcher' or ready and pid == int(ready[1])}
        used = processor_time(run/'processes/cpu.csv', start, end)
        by_role, groups, threads = collections.Counter(), collections.Counter(), []
        for (pid, thread), (name, ns) in used.items():
            role = roles.get(pid)
            if thread == 0:
                by_role[role] += ns
            elif role in ('title', 'renderer'):
                group = group_of(name, thread, encoding)
                groups[f'{role}.{group}'] += ns
                if ns >= .01e6*frames:
                    threads.append((round(ns/1e6/frames, 4), role, group, name))
        cpu = {f'{role}_process': ms(by_role[role]) for role in ('title', 'renderer', 'service', 'launcher') if role in by_role}
        cpu['title_renderer_and_owner'] = ms(sum(by_role[r] for r in ('title', 'renderer', 'service')))
        cpu.update({name: ms(ns) for name, ns in sorted(groups.items())})
        # What ended between two looks is in the process, but in no thread.
        listed = sum(ns for name, ns in groups.items() if name.startswith('title.'))
        cpu['title.ended_threads'] = ms(max(0, by_role['title']-listed))
        measured['cpu_ms'] = cpu
        measured['cpu_busiest_threads'] = [dict(ms=a, process=b, group=c, name=d) for a, b, c, d in sorted(threads, reverse=True)[:16]]
    else:
        missing.append('processor time: the run was made before the watch of the processes')
    if count['commit_cpu_rows']:
        measured['frontend_commit_cpu_ms'] = ms(count['commit_cpu_ns'])
    else:
        missing.append("processor time of the frontend's commits: no rows of kind 96 in this trace")
    if count['render_cpu_rows']:
        measured['render_thread_submission_cpu_ms'] = ms(count['render_cpu_ns'])
    transfers = {name+'_kib': kib(count[key]) for name, key in (
        ('inline_command_data', 'inline_bytes'), ('early_copies', 'early_bytes'), ('twin_refreshes', 'twin_bytes'), ('pictures', 'picture_bytes'),
        ('pictures_received', 'received_bytes'), ('lent_to_renderer', 'lent_bytes'), ('copied_to_renderer', 'copied_bytes'),
        ('returned_to_title', 'returned_bytes')) if count[key]}
    if not in_process:
        transfers['requests_over_the_wire_kib'] = kib(sum(size for _, size, _ in operations.values()))
    measured['transfers'] = transfers
    measured['counts'] = dict(
        submissions=round(spans.get('metal.submit', [0])[0]/frames, 3), command_records=round(count['command_records']/frames, 1),
        requests=round(sum(n for n, _, _ in operations.values())/frames, 2), requests_waited_for=round(sum(w for _, _, w in operations.values())/frames, 3),
        early_ranges=round(count['early_ranges']/frames, 1), twin_ranges=round(count['twin_ranges']/frames, 2))
    measured['waits'] = {name: dict(ms=ms(spans[name][1]), count=round(spans[name][0]/frames, 3), longest_ms=round(spans[name][2]/1e6, 3), what=what)
                         for name, what in WAITS.items() if name in spans}
    if count['room_ns'] or count['border_rows']:
        measured['waits']['title.room_in_queue'] = dict(ms=ms(count['room_ns']), what='the title waits for room in the queue of the renderer')

    estimated['spans_ms'] = {name: ms(total) for name, (_, total, _) in sorted(spans.items()) if name not in WAITS}
    frontend = [name for name in ('metal.capture', 'metal.upload', 'metal.sync_submit', 'metal.submit', 'metal.twin_collect') if name in spans]
    estimated['frontend_spans_ms'] = ms(sum(spans[name][1] for name in frontend))
    if 'renderer.vulkan_submit' in spans:
        estimated['driver_submit_ms'] = ms(spans['renderer.vulkan_submit'][1])
    missing.append("the driver's part of the encoding: its calls are inside the renderer's own, and no clock is between them")

    drivers = run/'drivers.json'
    translation = None
    if drivers.is_file():
        entry = json.loads(drivers.read_text())
        translation = dict(libraries=entry['libraries'], translated_for_this_stage=entry['translated'], prepare_ms=entry['prepare_ms'],
                           translation_s=entry.get('translation_s'), instructions_replaced=sum(m['patched'] for m in entry['modules']),
                           thread_pointer_reads=sum(m['thread_pointers'] for m in entry['modules']),
                           added_code_kib=round(sum(m['sequences_bytes'] for m in entry['modules'])/1024, 1))
    result = dict(schema=1, route=metadata.get('route', 'separate'), card=metadata.get('card'), frames=frames, seconds=round((end-start)/NS, 3),
                  measured=measured, estimated=estimated, not_visible=missing, translation=translation)
    if document['summary'].get('renderer_errors'):
        result['renderer_errors'] = document['summary']['renderer_errors']
    try:
        (run/'frame-costs.json').write_text(json.dumps(result, indent=1)+'\n')
    except PermissionError:
        pass
    return result


def show(c):
    m, e = c['measured'], c['estimated']
    print(f"Per frame, {c['frames']} frames in {c['seconds']} s, {c['route']} renderer")
    if cpu := m.get('cpu_ms'):
        print('  measured, processor time in ms: '+' · '.join(f'{k} {v:.3f}' for k, v in cpu.items()))
    clocks = [f'{label} {m[key]:.3f}' for key, label in (('frontend_commit_cpu_ms', "frontend's commits"), ('render_thread_submission_cpu_ms', 'render thread in submissions')) if key in m]
    if clocks:
        print('  measured, thread clocks in ms: '+' · '.join(clocks))
    print('  measured, waits in ms: '+' · '.join(f"{k} {v['ms']:.3f}" for k, v in m['waits'].items()))
    print('  measured, KiB moved: '+' · '.join(f"{k.removesuffix('_kib')} {v:.1f}" for k, v in m['transfers'].items()))
    print('  estimated from wall-clock spans, ms: '+' · '.join(f'{k} {v:.3f}' for k, v in e['spans_ms'].items()))
    if t := c['translation']:
        print(f"  driver: {t['libraries']} libraries, {t['translated_for_this_stage']} translated for this app and the rest from the cache · "
              f"{t['instructions_replaced']} instructions replaced, {t['thread_pointer_reads']} thread pointer reads · {t['added_code_kib']} KiB of code added")
    for line in c['not_visible']:
        print('  not visible: '+line)


MEASURED = {'averageFps', 'minFps', 'maxFps', 'time', 'frameNumber', 'gpuName', 'gpuMemory', 'gpuDriverVersion', 'cpuName', 'macProductName',
            'osName', 'osVersion', 'systemMemory'}
MARKS = ('.rnp', '.rnp-incomplete')


def settings(run):
    """Everything that must be equal for two runs to be compared. The route is what may differ."""
    metadata = json.loads((run/'run.json').read_text())
    require(metadata.get('mode') == 'benchmark' and (run/'benchmark.json').is_file(), f'{run.name} is not a finished benchmark')
    # A run that ended with an error for this has its report all the same.
    lost = [name for name, stream in json.loads((run/'benchmark.json').read_text()).get('streams', {}).items() if stream.get('truncated')]
    require(not lost, f"{run.name} lost rows of its {' and '.join(lost)} trace")
    game = json.loads((run/'summary.json').read_text())['Data']
    profile = json.loads((run/'benchmark-profile.json').read_text()) if (run/'benchmark-profile.json').is_file() else {}
    options = {}
    for key, value in metadata.get('environment', {}).items():
        if key == 'READY_ENGINE_ENV':
            options.update(item.split('=', 1) for item in value.split(';') if item)
        elif key != 'READY_NATIVE_IN_PROCESS':
            options[key] = value
    markers = metadata.get('markers')
    if markers is None:      # Before the list was kept: the markers are the empty files beside the traces.
        markers = [p.name for p in (run/'raw').iterdir() if p.is_file() and not p.name.endswith(MARKS) and p.name != 'pause' and not p.stat().st_size]
    return {'card': metadata.get('card'), 'PCIe counters': metadata.get('pcie'), 'diagnostics': sorted(markers),
            'requested preset': profile.get('requested_preset'), 'resolution': profile.get('resolution'),
            **{f'option {k}': v for k, v in options.items()},
            **{f'game {k}': v for k, v in game.items() if k not in MEASURED and not k.endswith('LocalizedName')}}


def figures(run):
    """(section, name, unit, value) of one run, in the order in which they are shown."""
    cost = costs(run)
    document = json.loads((run/'benchmark.json').read_text())
    summary, sensors = document['summary'], document.get('sensors') or {}
    with (run/'frames.csv').open() as file:
        times = sorted(float(row[1]) for row in list(csv.reader(file))[1:] if len(row) > 1)
    game = json.loads((run/'summary.json').read_text())['Data']
    rows = [('measured', 'frames per second', 'fps', game['averageFps']),
            *(('measured', f'frame time p{round(q*100)}', 'ms', native_profile.percentile(times, q)) for q in (.5, .95, .99)),
            ('measured', 'longest pause between pictures', 'ms', summary['longest_pause_ms']),
            ('measured', 'card busy', '%', sensors.get('busy_pct', {}).get('mean')),
            ('measured', 'card power', 'W', (sensors.get('power_w') or {}).get('mean'))]
    m, e = cost['measured'], cost['estimated']
    rows += [('measured', 'cpu '+k.replace('_', ' '), 'ms', v) for k, v in m.get('cpu_ms', {}).items()]
    rows += [('measured', k.removesuffix('_ms').replace('_', ' '), 'ms', m.get(k)) for k in ('frontend_commit_cpu_ms', 'render_thread_submission_cpu_ms')]
    rows += [('measured', 'wait '+k, 'ms', v['ms']) for k, v in m['waits'].items()]
    rows += [('measured', k.removesuffix('_kib').replace('_', ' '), 'KiB', v) for k, v in m['transfers'].items()]
    rows += [('measured', k.replace('_', ' '), 'each', v) for k, v in m['counts'].items()]
    rows += [('estimated', 'span '+k, 'ms', v) for k, v in e['spans_ms'].items()]
    rows += [('estimated', 'frontend, sum of its spans', 'ms', e['frontend_spans_ms']), ('estimated', 'driver, span of the submit calls', 'ms', e.get('driver_submit_ms'))]
    return cost, rows


def compare(a, b):
    """Print two benchmarks side by side, or refuse and say what is not equal."""
    mine, other = settings(a), settings(b)
    different = {k: (mine.get(k), other.get(k)) for k in {**mine, **other} if mine.get(k) != other.get(k)}
    require(not different, 'These runs cannot be compared. Different settings:\n'+'\n'.join(f'  {k}: {x} and {y}' for k, (x, y) in sorted(different.items())))
    (left, first), (right, second) = figures(a), figures(b)
    found = {(s, n): (u, v) for s, n, u, v in first}, {(s, n): (u, v) for s, n, u, v in second}
    order = list(dict.fromkeys([(s, n) for s, n, _, _ in first]+[(s, n) for s, n, _, _ in second]))
    order.sort(key=lambda key: key[0] != 'measured')     # Stable: only the two sections move.
    width = max(len(n) for _, n in order)
    print(f"{'':{width}}        {left['route']:>14} {right['route']:>14}   difference\n{'':{width}}        {a.name[:15]:>14} {b.name[:15]:>14}")
    section = None
    for key in order:
        x, y = found[0].get(key, (None, None)), found[1].get(key, (None, None))
        if x[1] is None and y[1] is None:
            continue
        if key[0] != section:
            section = key[0]
            print('Measured, per frame where it applies' if section == 'measured' else 'Estimated from wall-clock spans')
        shown = [f'{v:14.3f}' if v is not None else f"{'-':>14}" for v in (x[1], y[1])]
        change = f'{y[1]-x[1]:+10.3f} ({100*(y[1]/x[1]-1):+.1f} %)' if x[1] and y[1] is not None else ''
        print(f'{key[1]:{width}} {(x[0] or y[0]):>6} {shown[0]} {shown[1]}   {change}')
