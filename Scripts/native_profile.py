#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Manage and read opt-in Ready native Metal traces. No dependencies or network."""
import argparse
import array
import bisect
import collections
import csv
import json
import math
import operator
import os
from pathlib import Path
import re
import stat
import statistics
import struct
import sys

ROW = struct.Struct('<8Q')
NAMES = {
    1: 'packet_to_decode', 2: 'next_drawable', 3: 'present', 4: 'presentation_callback',
    5: 'pyrowave_return', 6: 'acquire', 10: 'capture', 11: 'upload', 12: 'sync_submit',
    13: 'publish', 14: 'command_lifetime', 15: 'deferred_submit', 16: 'receipt',
    17: 'event_wait', 18: 'enqueue', 19: 'schedule', 20: 'client', 21: 'renderer',
    22: 'transport_setup', 23: 'wait_request', 24: 'read_payload',
    25: 'present_queue', 26: 'present_gpu', 27: 'packetize', 28: 'event_delivery', 29: 'completion',
    30: 'encode', 31: 'commit', 32: 'drain',
    33: 'collect', 34: 'sync_complete', 35: 'upload_complete', 36: 'deferred_complete',
    37: 'workload', 38: 'poll_pending', 39: 'heap_full', 49: 'twin_collect', 50: 'twin_refresh',
    51: 'twin_unbound_writes', 52: 'early_copies', 62: 'compile',
    64: 'receiver_queue_wait', 65: 'heap_texture_preflight',
    93: 'creation_ahead', 94: 'local_handover', 95: 'local_border', 96: 'commit_cpu',
}
NS = 1_000_000_000
COMPONENTS = ('host', 'metal', 'transport', 'drawable', 'renderer')
SEGMENT_ROWS = 2097152          # Per file; legacy writers stopped here.
TRUNCATED = 63                  # Writer marker: the stream has lost its tail.
CHUNK = 16384 * ROW.size
# Per-buffer rows materialised for buffer_report. Longer intervals are cut short.
BUFFER_ROWS = 1_200_000
REQUEST_PHASES = {
    21: 'renderer_handler', 23: 'wait_first_byte', 24: 'payload_read',
    64: 'receiver_queue_wait', 65: 'heap_texture_preflight',
}


def private(path):
    info = path.lstat()
    if not stat.S_ISDIR(info.st_mode) or info.st_uid != os.geteuid() or info.st_mode & 0o077:
        raise ValueError('expected a private directory owned by the current user (mode 0700)')


def read(path):
    with path.open('rb') as file:
        while chunk := file.read(65536):
            yield from ROW.iter_unpack(chunk[:len(chunk) // ROW.size * ROW.size])


def streams(folder, unfinished=False):
    """List trace segments for one session after the renderer writer has drained.

    An active renderer and a renderer that failed to drain both leave the same marker.
    Raw files can be inspected live, but reports require a completed renderer stream,
    unless the caller accepts one whose process ended without closing it.
    """
    if not unfinished and any(folder.glob('renderer-*.rnp-incomplete')):
        raise ValueError('incomplete renderer trace: writer is still active or did not finish cleanly')
    found = {}
    for path in sorted(folder.glob('*.rnp')):
        if path.is_symlink() or not path.is_file():
            raise ValueError('invalid trace component')
        match = re.fullmatch(r'(.*?)(?:\.([1-9][0-9]*))?', path.stem, re.S)
        name, segment = match[1], int(match[2] or 0)
        component = name.rsplit('-', 1)[0]
        if component not in COMPONENTS:
            continue
        stream = found.setdefault(component, (name, {}))
        if stream[0] != name:
            raise ValueError('Use one session per directory')
        stream[1][segment] = path
    for name, segments in found.values():
        if sorted(segments) != list(range(len(segments))):
            raise ValueError('missing trace segment')
    return {k: [v[1][i] for i in range(len(v[1]))] for k, v in found.items()}


def blocks(path, limit=None):
    """Yield (bytes, little-endian u64 view) of whole rows, at most `limit` rows."""
    left = limit
    with path.open('rb') as file:
        while left is None or left > 0:
            data = file.read(CHUNK if left is None else min(CHUNK, left * ROW.size))
            data = data[:len(data) // ROW.size * ROW.size]
            if not data:
                return
            if left is not None:
                left -= len(data) // ROW.size
            yield data, memoryview(data).cast('Q')


def coverage(rows, start, end):
    """Union of clipped intervals. Do not double-count concurrent callers."""
    edge = start
    total = 0
    for row in sorted(rows, key=lambda x: x[1]):
        right = min(end, row[2])
        total += max(0, right - max(edge, row[1]))
        edge = max(edge, right)
    return total


def percentile(ordered, q):
    """Inclusive linear interpolation over an already sorted sequence."""
    position = q * (len(ordered) - 1)
    low = int(position)
    high = min(low + 1, len(ordered) - 1)
    return ordered[low] + (ordered[high] - ordered[low]) * (position - low)


class Tally:
    """Exact partial sums of a summary. Adjacent windows can be added in time order."""

    def __init__(self):
        self.events = {}            # kind: [started, union_ns, sum_ns]
        self.n = collections.Counter()
        self.ops = {}               # opcode: [count, posted, bytes, caller_ns]
        self.request_phases = {}    # (opcode, kind): [started, union_ns, sum_ns, depth_max]
        self.frames = array.array('Q')
        self.frame_ids = set()
        self.payloads = array.array('Q')
        self.max_depth = 0

    def add(self, other):
        for target, source in ((self.events, other.events), (self.ops, other.ops)):
            for key, values in source.items():
                mine = target.setdefault(key, [0] * len(values))
                for i, value in enumerate(values):
                    mine[i] += value
        for key, (started, union, spans, depth) in other.request_phases.items():
            mine = self.request_phases.setdefault(key, [0, 0, 0, 0])
            mine[0] += started
            mine[1] += union
            mine[2] += spans
            mine[3] = max(mine[3], depth)
        self.n.update(other.n)
        self.frames.extend(other.frames)
        self.frame_ids |= other.frame_ids
        self.payloads.extend(other.payloads)
        self.max_depth = max(self.max_depth, other.max_depth)


def tally(rows, start, end):
    result = Tally()
    clipped = [x for x in rows if x[1] < end and x[2] >= start]
    grouped = collections.defaultdict(list)
    for row in clipped:
        grouped[row[0]].append(row)
    for kind, group in grouped.items():
        spans = [min(end, x[2]) - max(start, x[1]) for x in group]
        result.events[kind] = [sum(r[1] >= start for r in group), coverage(group, start, end), sum(spans)]
    requests = collections.defaultdict(list)
    for row in clipped:
        if row[0] in REQUEST_PHASES and (row[0] != 65 or row[3] == 28):
            requests[row[3], row[0]].append(row)
    for key, group in requests.items():
        started = [row for row in group if start <= row[1] < end]
        spans = sum(min(end, row[2]) - max(start, row[1]) for row in group)
        depth = max((row[6] for row in started), default=0) if key[1] == 64 else 0
        result.request_phases[key] = [len(started), coverage(group, start, end), spans, depth]
    groups = collections.defaultdict(list)
    for row in clipped:
        if start <= row[1] < end:
            groups[row[0]].append(row)
            if row[0] == 20:
                op = result.ops.setdefault(row[3], [0, 0, 0, 0])
                op[0] += 1
                op[1] += row[5] == 2
                op[2] += row[4]
                op[3] += row[2] - row[1]
    def field(kind, index):
        return sum(x[3 + index] for x in groups[kind])
    def durations(kind, field_index):
        return sum(max(0, x[field_index] - x[1]) for x in groups[kind] if x[1] <= x[field_index] <= x[2])
    result.frames.extend(sorted(x[1] for x in groups[1]))
    result.frame_ids.update(x[3] for x in groups[1])
    result.payloads.extend(x[6] for x in sorted(groups[5], key=lambda x: x[1]))
    result.max_depth = max((x[5] for x in groups[31]), default=0)
    result.n.update(dict(
        present_calls=len(groups[3]), displayed_timestamps=sum(x[4] > 0 for x in groups[4]),
        packet_bytes=field(1, 1),
        decode_ns=sum(x[2]-x[5] for x in groups[1] if x[1] <= x[5] <= x[2]),
        drawable_wait_ns=durations(6, 4),
        captures=len(groups[10]), eligible=field(19, 0), deferred_uploads=field(19, 1),
        needs_readback=field(19, 2), targets=field(19, 3),
        visited=field(10, 0), mapped=field(10, 1), logical_bytes=field(10, 2),
        changed_buffers=field(10, 3), draws=field(37, 0), dispatches=field(37, 1),
        passes=field(37, 2), records=field(37, 3),
        requests=len(groups[20]), ring_sync=sum(x[5] == 1 for x in groups[20]),
        posted=sum(x[5] == 2 for x in groups[20]), socket=sum(x[5] == 0 for x in groups[20]),
        send_lock_ns=field(20, 3), renderer_errors=field(21, 3),
        gpu_timestamp_ns=sum(field(k, 0) for k in (34, 35, 36)),
        gpu_samples=sum(x[3] > 0 for k in (34, 35, 36) for x in groups[k]),
        twin_records=field(50, 0), twin_ranges=field(50, 1), twin_bytes=field(50, 2),
        twin_unbound_writes=field(51, 0), twin_early_bytes=field(50, 3),
        early_ranges=field(52, 0), early_bytes=field(52, 1), early_batches=field(52, 2),
        early_batches_running=field(52, 3)))
    return result


def finish(total, start, end):
    n, frames, payloads = total.n, total.frames, total.payloads
    intervals = [(b-a)/1e6 for a, b in zip(frames, frames[1:])]
    ordered = sorted(intervals)
    edges = [start, *frames, end]
    pauses = array.array('Q', map(operator.sub, edges[1:], edges[:-1]))
    events = {NAMES.get(kind, str(kind)): dict(started=started, union_ms=round(union/1e6, 4),
                                              sum_ms=round(spans/1e6, 4))
              for kind, (started, union, spans) in sorted(total.events.items())}
    requests = collections.defaultdict(dict)
    for (op, kind), (started, union, spans, depth) in sorted(total.request_phases.items()):
        phase = dict(started=started, union_ms=round(union / 1e6, 4), sum_ms=round(spans / 1e6, 4))
        if kind == 64:
            phase['depth_max'] = depth
        requests[str(op)][REQUEST_PHASES[kind]] = phase
    return dict(duration_s=round((end-start)/NS, 6), received=len(frames),
                received_per_s=round(len(frames)*NS/(end-start), 4),
                median_gap_ms=round(statistics.median(ordered), 4) if ordered else None,
                max_gap_ms=round(ordered[-1], 4) if ordered else None,
                present_calls=n['present_calls'], displayed_timestamps=n['displayed_timestamps'],
                packet_bytes=n['packet_bytes'],
                decode_ms=round(n['decode_ns']/1e6, 4),
                drawable_wait_ms=round(n['drawable_wait_ns']/1e6, 4),
                **{key: n[key] for key in (
                    'captures', 'eligible', 'deferred_uploads', 'needs_readback', 'targets',
                    'visited', 'mapped', 'logical_bytes', 'changed_buffers', 'draws', 'dispatches',
                    'passes', 'records', 'requests', 'ring_sync', 'posted', 'socket',
                    'twin_records', 'twin_ranges', 'twin_bytes', 'twin_unbound_writes',
                    'twin_early_bytes', 'early_ranges', 'early_bytes', 'early_batches',
                    'early_batches_running')},
                send_lock_sum_ms=round(n['send_lock_ns']/1e6, 4),
                renderer_errors=n['renderer_errors'], max_depth=total.max_depth,
                gpu_timestamp_sum_ms=round(n['gpu_timestamp_ns']/1e6, 4),
                gpu_samples=n['gpu_samples'],
                by_opcode={str(k): dict(count=count, posted=posted, bytes=size,
                                       caller_sum_ms=round(caller/1e6, 4))
                           for k, (count, posted, size, caller) in sorted(total.ops.items())},
                renderer_requests_by_opcode=dict(requests),
                events=events,
                distinct_received=len(total.frame_ids), produced=len(payloads),
                payload_hashes=len(payloads) - payloads.count(0),
                distinct_payloads=len(set(payloads) - {0}),
                repeated_payloads=sum(a == b != 0 for a, b in zip(payloads, payloads[1:])),
                average_fps=round(len(total.frame_ids)*NS/(end-start), 4),
                p95_gap_ms=round(percentile(ordered, .95), 4) if ordered else None,
                p99_gap_ms=round(percentile(ordered, .99), 4) if ordered else None,
                pauses_over_100ms=sum(x > 100_000_000 for x in pauses),
                pauses_over_250ms=sum(x > 250_000_000 for x in pauses),
                longest_pause_ms=round(max(pauses)/1e6, 4),
                presents_confirmed=n['displayed_timestamps'])


def summarize(rows, start, end):
    return finish(tally(rows, start, end), start, end)


def binding_role(op, detail):
    stage, value = divmod(detail, 1 << 32)
    if op == 6:
        name = {0: 'compute', 1: 'vertex', 2: 'fragment'}.get(stage, 'other')
        return f'{name}[{value}]'
    if op == 27:
        return 'declared_' + '_'.join(name for bit, name in [(1, 'read'), (2, 'write'), (4, 'sample')] if value & bit)
    if op == 28:
        return {0: 'heap_compute', 1: 'heap_vertex', 2: 'heap_fragment', 3: 'heap_render'}.get(detail, 'heap')
    if op == 12:
        return 'copy_destination' if detail else 'copy_source'
    return {11: 'index', 13: 'fill', 14: 'from_texture', 15: 'to_texture', 31: 'visibility',
            60: 'write_candidate', 38: 'dispatch_indirect', 39: 'draw_indirect', 40: 'indexed_indirect'}.get(op, 'other')


def buffer_report(rows, start, end):
    """Match the worker's snapshot to the enclosing capture and its Metal bindings.

    Use the whole trace for bindings, even if they precede the selected window.
    Timings are elapsed ns on parallel workers. Sums are not a frame-time budget.
    """
    pairs = collections.defaultdict(dict)
    roles = collections.defaultdict(set)
    captures = {}
    for kind, t0, t1, a, b, c, d, thread in rows:
        if kind == 44:
            roles[a, b].add(binding_role(c, d))
        elif kind == 43:
            captures[a] = (b, c, t0, t1)
        elif kind in (40, 41, 42, 45) and start <= t0 < end:
            pairs[a, t0, t1, thread][kind] = b, c, d
    if not pairs:
        return {}
    buffers = collections.defaultdict(list)
    batches = collections.defaultdict(list)
    incomplete = 0
    for (bid, t0, t1, _), parts in sorted(pairs.items()):
        if not {40, 41, 42}.issubset(parts):
            incomplete += 1
            continue
        heap, length, flags = parts[40]
        changed, prepared, spans = parts[41]
        cap, a, b = parts[42]
        if (not t0 <= a <= b <= t1 or prepared > length or
                (changed != (1 << 64)-1 and changed > prepared)):
            raise ValueError('inconsistent buffer timing or byte counts')
        cost = parts.get(45, (0, 0, 0))[1]
        entry = (t0, t1, heap, length, flags, changed, prepared, spans, cap, a, b, cost)
        buffers[bid].append(entry)
        if cap:
            batches[cap].append((bid, entry))
    last = collections.Counter()
    tail = collections.Counter()
    complete = 0
    for cap, members in batches.items():
        if cap not in captures or len(members) != captures[cap][1]:
            continue
        complete += 1
        ordered = sorted(members, key=lambda x: x[1][1])
        bid, (t0, t1, *_) = ordered[-1]
        last[bid] += 1
        # The final worker's unshared tail, not a predicted speedup.
        tail[bid] += max(0, t1 - max(t0, ordered[-2][1][1] if len(ordered) > 1 else t0))
    stats = []
    for bid, items in buffers.items():
        _, _, heap, length, flags = items[0][:5]
        if any(x[2:4] != (heap, length) or (x[4] & 3) != (flags & 3) for x in items):
            raise ValueError('inconsistent session-local buffer identity')
        role_counts = collections.Counter()
        clean = longest = unchanged = unknown = modified = exact = payload = total_spans = 0
        clean_ns = exact_ns = scan_ns = span_ns = idle_ns = 0
        alias = exported = managed = False
        for t0, t1, _, _, flags, delta, prepared, spans, cap, a, b, cost in items:
            span_ns += t1-t0
            scan_ns += b-a
            idle_ns += a-t0
            exact_ns += cost
            payload += prepared
            total_spans += spans
            alias |= bool(flags & 16)
            exported |= bool(flags & 8)
            managed |= bool(flags & 32)
            if delta == 0:
                unchanged += 1
                clean += 1
                longest = max(longest, clean)
                clean_ns += t1-t0
            else:
                clean = 0
                if delta == (1 << 64)-1:
                    unknown += 1
                else:
                    modified += 1
                    exact += delta
            if cap in captures:
                cmd = captures[cap][0]
                role_counts.update(roles.get((cmd, bid), ()))
                if heap:
                    role_counts.update(roles.get((cmd, heap), ()))
        stats.append(dict(id=bid, heap=heap or None, bytes=length,
                          storage=('shared', 'managed', 'private', 'other')[flags & 3],
                          external=bool(flags & 4), indirect_target=exported, linear_view=alias,
                          managed_notifications=managed, captures=len(items), unchanged=unchanged,
                          changed=modified, baseline_unknown=unknown, longest_unchanged=longest,
                          changes_per_s=round(modified*NS/(end-start), 4), changed_bytes=exact,
                          prepared_bytes=payload, spans=total_spans,
                          worker_ms=round(span_ns/1e6, 5), before_scan_ms=round(idle_ns/1e6, 5),
                          scan_ms=round(scan_ns/1e6, 5), counting_ms=round(exact_ns/1e6, 5),
                          unchanged_ms=round(clean_ns/1e6, 5), last_finished=last[bid],
                          final_tail_ms=round(tail[bid]/1e6, 5), bindings=dict(sorted(role_counts.items()))))
    return dict(incomplete_rows=incomplete, complete_captures=complete,
                partial_captures=len(batches)-complete,
                buffers=sorted(stats, key=lambda x: -x['worker_ms']))


def scan(parts):
    """First pass: validate every row and keep only running extremes."""
    info = dict(first=None, begin=None, last=0, ring=False, streams={})
    for component, paths in parts.items():
        records = latest = 0
        marked = False
        limits = []
        for path in paths:
            count = 0
            for data, words in blocks(path):
                kinds, t0 = words[0::8].tolist(), words[1::8].tolist()
                t1 = words[2::8].tolist()
                count += len(kinds)
                if 0 in t0 or any(map(operator.lt, t1, t0)):
                    raise ValueError('invalid timing record')
                if TRUNCATED in kinds:
                    # The async renderer stores its lost-row count in B. Older segment
                    # rollover markers have B=0 and retain the original capped report.
                    if component == 'renderer' and any(
                            kind == TRUNCATED and dropped for kind, dropped in zip(kinds, words[4::8])):
                        raise ValueError('incomplete renderer trace: writer reported dropped rows')
                    marked = True
                    keep = [i for i, kind in enumerate(kinds) if kind != TRUNCATED]
                    records -= len(kinds) - len(keep)
                    if not keep:
                        continue
                    kinds = [kinds[i] for i in keep]
                    t0 = [t0[i] for i in keep]
                    t1 = [t1[i] for i in keep]
                low = min(t0)
                if info['begin'] is None or low < info['begin']:
                    info['begin'] = low
                latest = max(latest, max(t1))
                if 1 in kinds:
                    low = min(t for kind, t in zip(kinds, t0) if kind == 1)
                    if info['first'] is None or low < info['first']:
                        info['first'] = low
                if 22 in kinds:
                    info['ring'] |= any(kind == 22 and a for kind, a in zip(kinds, words[3::8].tolist()))
            # A live writer may append between passes: later passes stop here.
            limits.append(count)
            records += count
        info['last'] = max(info['last'], latest)
        legacy = len(paths) == 1 and limits[0] >= SEGMENT_ROWS
        info['streams'][component] = dict(records=records, latest=latest, truncated=marked or legacy,
                                          files=list(zip(paths, limits)))
    return info


def partition(info, start, end):
    """Second pass: raw summary rows per second, and per-buffer rows for a bounded interval."""
    bins = collections.defaultdict(bytearray)
    detail = collections.defaultdict(bytearray)
    held, cutoff = 0, end
    final = (end-1-start)//NS
    for component, stream in info['streams'].items():
        metal = component == 'metal'
        for path, limit in stream['files']:
            for data, words in blocks(path, limit):
                for i, (kind, t0, t1) in enumerate(zip(words[0::8].tolist(), words[1::8].tolist(),
                                                       words[2::8].tolist())):
                    if (kind < 40 or kind in (49, 50, 51, 52)
                            or (component == 'renderer' and kind in (64, 65))):
                        low = (t0-start)//NS
                        high = (t1-start)//NS
                        if low < 0:
                            low = 0
                        if high > final:
                            high = final
                        if low <= high:
                            row = data[i*64:i*64+64]
                            for k in range(low, high+1):
                                bins[k] += row
                    elif metal and start <= t0 < cutoff and (kind <= 42 or kind == 45):
                        detail[(t0-start)//NS] += data[i*64:i*64+64]
                        held += 1
                        # Over budget: drop whole seconds from the tail, keeping at least one.
                        while held > BUFFER_ROWS and len(detail) > 1:
                            second = max(detail)
                            held -= len(detail.pop(second)) // ROW.size
                            cutoff = start + second*NS
    return bins, detail, cutoff


def buffer_rows(info, detail):
    """Collect the rows buffer_report needs: the pairs, their captures and bindings."""
    rows = [row for second in sorted(detail) for row in ROW.iter_unpack(detail.pop(second))]
    if not rows:
        return rows
    wanted = {row[4] for row in rows if row[0] == 42}
    buffers = {row[3] for row in rows}
    buffers |= {row[4] for row in rows if row[0] == 40 and row[4]}
    files = info['streams']['metal']['files']

    def matching(kind):
        for path, limit in files:
            for data, words in blocks(path, limit):
                kinds = words[0::8].tolist()
                if kind in kinds:
                    for i, found in enumerate(kinds):
                        if found == kind:
                            yield ROW.unpack_from(data, i*64)

    captures = [row for row in matching(43) if row[3] in wanted]
    commands = {row[4] for row in captures}
    # Bindings may precede the window: use the whole trace, once per distinct binding.
    bindings = {(44, 0, 0, row[3], row[4], row[5], row[6], 0)
                for row in matching(44) if row[3] in commands and row[4] in buffers}
    rows += captures
    rows += bindings
    return rows


def report(folder, seconds=None, offset=0, sensors=None, unfinished=False):
    private(folder)
    # A renderer inside a game ends with it. Its trace may stop in the middle of a write, after the measured interval.
    cut = unfinished and any(folder.glob('renderer-*.rnp-incomplete'))
    info = scan(streams(folder, cut))
    if not sum(x['records'] for x in info['streams'].values()):
        raise ValueError('no profile data')
    first = info['first']
    if seconds is not None and (first is None or not math.isfinite(seconds) or not 0 < seconds <= 3600):
        raise ValueError('a decoded PyroWave frame and a positive duration up to 3600 seconds are required')
    if offset and (seconds is None or not math.isfinite(offset) or not 0 <= offset < seconds):
        raise ValueError('offset must be nonnegative and below --seconds')
    start = first if seconds is not None else info['begin']
    end = start + int(seconds * NS) if seconds is not None else info['last']
    start += round(offset * NS)
    if end - start > 24 * 3600 * NS:
        raise ValueError('unsupported span over 24 hours')
    if end <= start:
        raise ValueError('empty interval')
    if cut and info['streams'].get('renderer', dict(latest=0))['latest'] < end:
        raise ValueError('the renderer trace was cut before the end of the interval')
    bins, detail, cutoff = partition(info, start, end)
    total, per_second = Tally(), []
    for k in range((end-start+NS-1)//NS):
        low, high = start+k*NS, min(start+(k+1)*NS, end)
        part = tally(list(ROW.iter_unpack(bins.pop(k, b''))), low, high)
        total.add(part)
        per_second.append(dict(second=k, **finish(part, low, high)))
    details = buffer_report(buffer_rows(info, detail), start, cutoff)
    if cutoff < end:
        details['analyzed_s'] = round((cutoff-start)/NS, 6)
    doc = dict(schema=2, offset_s=offset, buffer_profile=details, origin='first_packet' if seconds is not None else 'first_event',
               ring_negotiated=info['ring'],
               streams={k: dict(records=v['records'], capped=v['truncated'],
                                last_ms=round(((v['latest'] or start)-start)/1e6, 4),
                                truncated=v['truncated'])
                        for k, v in info['streams'].items()},
               summary=finish(total, start, end),
               seconds=per_second)
    if cut:
        # Rows lost under load are only counted when the writer closes.
        doc['streams']['renderer'].update(unfinished=True, dropped_rows='unknown')
    if sensors is not None:
        doc['sensors'] = gpu_sensors(sensors, start, end)
        samples = read_sensors(sensors)
        for k, entry in enumerate(per_second):
            entry['busy_pct'] = busy_mean(samples, start+k*NS, min(start+(k+1)*NS, end))
    return doc


SENSOR_PEAKS = ('core_mhz', 'memory_mhz', 'power_w', 'vram_used_mib', 'gtt_used_mib',
                'pcie_gen', 'pcie_width', 'pcie_host_to_gpu_mib_s', 'pcie_gpu_to_host_mib_s')


def read_sensors(csv_path, limit_ns=None):
    """Return (median interval, intervals) with sorted, disjoint (left, right, values).

    Unreadable files and rows are treated as missing data, never as an error.
    """
    raw = []
    try:
        with open(csv_path, newline='', errors='replace') as file:
            for row in csv.DictReader(file):
                try:
                    right = int(row['publish_uptime_ns'])
                    left = int(row['previous_publish_uptime_ns'])
                except (KeyError, TypeError, ValueError):
                    continue
                if not 0 < left < right:
                    continue
                values = {}
                for key in ('busy_pct',) + SENSOR_PEAKS:
                    try:
                        value = float(row.get(key) or '')
                    except ValueError:
                        continue
                    if math.isfinite(value):
                        values[key] = value
                raw.append((left, right, values))
    except (OSError, csv.Error, ValueError):
        return None, []
    if not raw:
        return None, []
    median = statistics.median(right-left for left, right, _ in raw)
    limit = 3*median if limit_ns is None else limit_ns
    intervals, edge = [], 0
    for left, right, values in sorted(raw, key=lambda x: (x[1], x[0])):
        # A long publication gap is a hole, not a long sample.
        if right - left <= limit and right > edge:
            intervals.append((max(left, edge), right, values))
            edge = right
    return median, intervals


def clipped_samples(samples, start, end):
    intervals = samples[1]
    index = bisect.bisect_right(intervals, start, key=lambda x: x[1])
    while index < len(intervals) and intervals[index][0] < end:
        left, right, values = intervals[index]
        yield min(right, end) - max(left, start), values
        index += 1


def read_inside(samples, start, end):
    """Busy mean and duration of the samples also read before the interval ended.

    A sample stands for the second before it was read, but the card's firmware
    looks at a shorter time. One read after the end can describe the idle card.
    """
    found = [(min(right, end)-max(left, start), v['busy_pct']) for left, right, v in samples[1]
             if start < right <= end and 'busy_pct' in v]
    weight = sum(w for w, _ in found)
    return (round(sum(w*v for w, v in found)/weight, 4), weight) if weight else (None, 0)


def busy_mean(samples, start, end):
    found = [(w, v['busy_pct']) for w, v in clipped_samples(samples, start, end) if 'busy_pct' in v]
    weight = sum(w for w, _ in found)
    return round(sum(w*v for w, v in found)/weight, 4) if weight else None


def weighted_percentile(ordered, total, q):
    """Smallest value whose cumulative duration reaches q of the total."""
    seen = 0
    for value, weight in ordered:
        seen += weight
        if seen >= q*total:
            return value
    return ordered[-1][0]


def gpu_sensors(csv_path, start_ns, end_ns, limit_ns=None):
    """Duration-weighted GPU sensor statistics over [start_ns, end_ns)."""
    samples = read_sensors(csv_path, limit_ns)
    found = list(clipped_samples(samples, start_ns, end_ns))
    busy = sorted((v['busy_pct'], w) for w, v in found if 'busy_pct' in v)
    covered = sum(w for _, w in busy)
    if not covered:
        return dict(samples=0, coverage=0)
    histogram = [0] * 10
    for value, weight in busy:
        histogram[max(0, min(9, int(value//10)))] += weight
    result = dict(
        samples=len(busy), covered_s=round(covered/NS, 6),
        coverage=round(covered/(end_ns-start_ns), 6),
        median_interval_ms=round(samples[0]/1e6, 4),
        busy_pct=dict(
            mean=round(sum(v*w for v, w in busy)/covered, 4), peak=busy[-1][0],
            p5=weighted_percentile(busy, covered, .05), p50=weighted_percentile(busy, covered, .5),
            p95=weighted_percentile(busy, covered, .95),
            share_at_least_99=round(sum(w for v, w in busy if v >= 99)/covered, 6),
            share_at_least_95=round(sum(w for v, w in busy if v >= 95)/covered, 6),
            histogram_s=[round(x/NS, 6) for x in histogram]))
    mean, weight = read_inside(samples, start_ns, end_ns)
    result['busy_pct'].update(mean_read_inside=mean, coverage_read_inside=round(weight/(end_ns-start_ns), 6))
    for key in SENSOR_PEAKS:
        present = [(w, v[key]) for w, v in found if key in v]
        if present:
            result[key] = dict(mean=round(sum(w*v for w, v in present)/sum(w for w, _ in present), 4),
                               peak=max(v for _, v in present))
    return result


def compact(doc):
    """The few numbers a controller prints for one window."""
    summary, sensors = doc['summary'], doc.get('sensors') or {}
    result = {key: summary.get(key) for key in (
        'average_fps', 'distinct_received', 'distinct_payloads', 'median_gap_ms', 'p95_gap_ms',
        'p99_gap_ms', 'longest_pause_ms', 'renderer_errors')}
    if not summary.get('payload_hashes'):
        result['distinct_payloads'] = None      # unknown, not "no different picture"
    result['gpu_busy_mean'] = sensors.get('busy_pct', {}).get('mean')
    result['gpu_busy_coverage'] = sensors.get('coverage')
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__,
        epilog='Reports require the renderer trace writer to finish. Active or unclean renderer traces are refused.')
    parser.add_argument('action', choices=['init', 'pause', 'resume', 'report'])
    parser.add_argument('directory', type=Path)
    parser.add_argument('--seconds', type=float, help='measure from first accepted PyroWave packet')
    parser.add_argument('--offset', type=float, default=0, help='skip initial seconds within the selected window')
    parser.add_argument('--sensors', type=Path, help='GPU sensor CSV on the same uptime clock')
    args = parser.parse_args()
    folder = args.directory.absolute()
    if args.action == 'init':
        folder.mkdir(mode=0o700, parents=True)
    private(folder)
    marker = folder/'pause'
    if args.action == 'init':
        print(f'READY_NATIVE_PROFILE_DIR={folder}')
    elif args.action == 'pause':
        with marker.open('xb'):
            pass
    elif args.action == 'resume':
        marker.unlink(missing_ok=True)
    else:
        print(json.dumps(report(folder, args.seconds, args.offset, args.sensors), indent=2, allow_nan=False))


if __name__ == '__main__':
    try:
        main()
    except (ValueError, OSError) as exc:
        sys.exit(str(exc))
