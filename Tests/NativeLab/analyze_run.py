#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Summarize GPU coverage, request intake and allocation waits in a completed lab run."""
import argparse
from bisect import bisect_left, bisect_right
from collections import Counter, defaultdict
import json
import math
from pathlib import Path
import re
import struct
from typing import NamedTuple

ROW = struct.Struct('<8Q')
NS = 1_000_000_000
MS = 1_000_000
ALLOCATION_OPS = (3, 26, 27, 28)
GAP_BINS = ('under_0_1_ms', '0_1_to_1_ms', 'over_1_ms')
GAP_OVERLAPS = ('encode', 'input_wait', 'receiver_queue', 'present', 'drawable',
                'heap_buffer', 'heap_texture', 'heap_texture_preflight', 'other_handler')
ALLOCATION_PHASES = ('caller', 'send_lock', 'before_first_byte', 'payload_and_pre_handler',
                     'payload_read', 'read_to_enqueue', 'receiver_queue_wait',
                     'handler_envelope', 'after_handler')
REQUEST_PHASES = ('wait_first_byte', 'payload_read', 'read_to_enqueue', 'receiver_queue_wait',
                  'renderer_handler', 'encode', 'handler_other')
WORK_GROUPS = ('total', 'draw_only', 'dispatch_only', 'mixed', 'pass_without_draws',
               'no_draw_dispatch_or_pass', 'at_least_64_dispatches', 'gpu_under_50_us')

INPLACE_KINDS = ('other', 'compute', 'render', 'blit', 'compute_chunk', 'reordered')
INPLACE_OUTCOMES = ('complete', 'below_dispatch_threshold', 'stride_skip', 'invalid_framing',
                    'encode_failed', 'required_mark_refused', 'mark_cap',
                    'unavailable_or_invalid_timestamps', 'commit_or_completion_failed',
                    'tail_unavailable')
INPLACE_BARRIERS = ('barriers', 'dispatch_hazard_barriers', 'pass_home_barriers',
                    'pass_start_barriers', 'blit_barriers')
INPLACE_MARK_CAP = 64
INPLACE_ROW_LIMIT = (INPLACE_MARK_CAP - 1) * 5 + 3

# Independent logical counters. The early twin lane contributes to runtime early copies,
# and the renderer and decoder can count opposite ends of the same packet.
TRANSFER_ROWS = {
    ('metal', 49): ('twin_collection', ('regions', 'ranges', 'collected_bytes', 'tracker_faults')),
    ('renderer', 50): ('twin_refresh', ('normal_records', 'normal_ranges', 'normal_copy_bytes',
                                        'early_twin_queued_bytes')),
    ('renderer', 51): ('twin_unbound_writes', ('unbound_writes',)),
    ('renderer', 52): ('runtime_early_copy', ('ranges', 'copy_bytes', 'batches_recorded',
                                             'batches_incomplete_at_consumer_submission')),
    ('renderer', 27): ('present_produced', (None, 'packet_bytes')),
    ('host', 1): ('present_received', (None, 'packet_bytes')),
}
TRANSFER_FIELDS = {name: fields for name, fields in TRANSFER_ROWS.values()}
TRANSFER_WAITS = {
    ('metal', 49): 'twin_collection',
    ('renderer', 26): 'present_submit_to_fence',
    ('renderer', 27): 'present_fence_to_packet',
    ('renderer', 32): 'session_drain',
    ('renderer', 35): 'upload_completion_wait',
    ('renderer', 50): 'twin_refresh_processing',
    ('host', 1): 'host_receive_to_decode_end',
}
TRANSFER_REQUESTS = {
    4: 'buffer_write_handler', 7: 'texture_write_handler', 56: 'buffer_batch_write_handler',
    5: 'buffer_read_handler', 8: 'texture_read_handler', 55: 'mapped_readback_handler',
}

PIPELINE_STAT_NAMES = {
    1: 'instructions', 2: 'code_bytes', 3: 'scalar_registers', 4: 'vector_registers',
    5: 'spilled_scalar_registers', 6: 'spilled_vector_registers', 7: 'lds_bytes',
    8: 'scratch_bytes_per_wave', 9: 'max_waves', 10: 'registers_per_thread',
    11: 'driver_local_memory_bytes', 12: 'max_threads', 13: 'subgroups_per_simd',
    14: 'valu_instructions', 15: 'salu_instructions', 16: 'vmem_instructions',
    17: 'smem_instructions', 18: 'branches', 19: 'copies', 20: 'vmem_clauses',
    21: 'smem_clauses', 22: 'pre_sched_sgprs', 23: 'pre_sched_vgprs',
    24: 'compiler_latency', 25: 'compiler_inverse_throughput',
}
PIPELINE_ISA_NAMES = {
    26: 'instruction_lines', 27: 'vector_alu', 28: 'scalar_alu', 29: 'memory',
    30: 'control', 31: 'synchronization', 32: 'texture_image', 33: 'export', 34: 'other_unknown',
}
PIPELINE_ISA_OUTCOMES = (
    'complete', 'no_recognized_native_text', 'query_or_parse_failed', 'quota_omitted',
    'graphics_link_not_attempted', 'optional_capture_unavailable', 'truncated',
)
PIPELINE_CLASSES = {1: 'compute', 2: 'whole_graphics', 3: 'linked_graphics'}
PIPELINE_STAT_STATUS = {
    0: ('active', 'queried_finals', 'emitted_executable_records'),
    1: ('empty_pipeline_results', 'query_failures', 'quota_omitted_pipelines'),
    2: ('unknown_or_unsupported_stats', 'heavy_successful_finals_uncaptured', 'capture_creation_fallbacks'),
    3: ('successful_finals', 'negotiation_reason'),
    4: ('implausible_driver_local_memory_values_dropped',),
}


class TraceError(ValueError):
    """An error safe to print without filenames or captured data."""


class Spans:
    """Union of positive intervals, with logarithmic overlap queries."""

    def __init__(self, intervals=()):
        merged = []
        for start, stop in sorted(intervals):
            if start >= stop:
                continue
            if merged and start <= merged[-1][1]:
                merged[-1] = merged[-1][0], max(stop, merged[-1][1])
            else:
                merged.append((start, stop))
        self.intervals = merged
        self.starts = [start for start, _ in merged]
        self.stops = [stop for _, stop in merged]
        self.prefix = [0]
        for start, stop in merged:
            self.prefix.append(self.prefix[-1] + stop - start)

    def overlap(self, start, stop):
        if start >= stop:
            return 0
        first = bisect_right(self.stops, start)
        last = bisect_left(self.starts, stop)
        if first >= last:
            return 0
        return (self.prefix[last] - self.prefix[first]
                - max(0, start - self.starts[first]) - max(0, self.stops[last - 1] - stop))

    def gaps(self, start, stop):
        first = bisect_right(self.stops, start)
        last = bisect_left(self.starts, stop)
        for a, b in self.intervals[first:last]:
            if start < a:
                yield start, a
            start = max(start, b)
        if start < stop:
            yield start, stop


def clip(span, window):
    return max(span[0], window[0]), min(span[1], window[1])


def milliseconds(ns):
    return round(ns / MS, 4)


def rows(raw, component):
    segments = []
    for path in raw.glob(f'{component}-*.rnp'):
        match = re.fullmatch(rf'{component}-(\d+)(?:\.([1-9]\d*))?\.rnp', path.name)
        if not match or path.is_symlink() or not path.is_file():
            raise TraceError('Invalid trace segment')
        segments.append((int(match[1]), int(match[2] or 0), path))
    if not segments:
        return
    segments.sort()
    if any(pid != segments[0][0] or index != expected
           for expected, (pid, index, _) in enumerate(segments)):
        raise TraceError('Trace components must come from one process with consecutive segments')
    for _, _, path in segments:
        with path.open('rb') as stream:
            while data := stream.read(1024 * ROW.size):
                if len(data) % ROW.size:
                    raise TraceError('Incomplete trace row')
                for row in ROW.iter_unpack(data):
                    if row[0] == 63:
                        raise TraceError('Trace contains a truncation marker')
                    if (row[0] not in (78, 79, 80, 81, 82, 83, 84, 85, 86, 87, 88, 89, 90, 91)
                            and not 0 < row[1] <= row[2]):
                        raise TraceError('Invalid trace timestamp')
                    yield row


class Call(NamedTuple):
    locked: int
    start: int
    stop: int
    key: tuple


class Handler(NamedTuple):
    start: int
    stop: int
    received: int | None
    failed: bool
    key: tuple
    read_end: int | None = None
    enqueued: int | None = None


class Request(NamedTuple):
    key: tuple
    read_start: int
    received: int
    read_end: int
    enqueued: int | None
    start: int
    stop: int
    depth: int | None


def pair_calls(calls, handlers):
    """Match synchronous calls by FIFO only when an entire cluster is consistent."""
    calls = sorted(calls)
    left = right = 0
    while left < len(calls):
        tail = left + 1
        end = calls[left].stop
        while tail < len(calls) and calls[tail].locked <= end:
            end = max(end, calls[tail].stop)
            tail += 1
        while right < len(handlers) and handlers[right].start < calls[left].locked:
            right += 1
        scan = right
        while scan < len(handlers) and handlers[scan].start <= end:
            scan += 1
        if scan - right == tail - left:
            cluster = list(zip(calls[left:tail], handlers[right:scan]))
            unique_order = len({call.locked for call, _ in cluster}) == len(cluster)
            if unique_order and all(
                call.key == handler.key and handler.received is not None
                and call.locked <= handler.received <= handler.start <= handler.stop <= call.stop
                for call, handler in cluster
            ):
                yield from cluster
        left, right = tail, scan


class PipelineStats:
    """A teardown inventory. Numeric pipeline identifiers never appear in the report."""

    def __init__(self):
        self.status = {}
        self.executables = {}
        self.stats = defaultdict(dict)
        self.isa_status = {}
        self.isa_observed = False
        self.integrity = Counter()
        self.observed = False

    def record(self, component, kind, start, stop, a, b, c, d):
        self.observed = True
        self.isa_observed |= kind == 85 or (kind == 84 and c in PIPELINE_ISA_NAMES)
        if component != 'renderer' or not 0 < start == stop:
            self.integrity['invalid_source_or_timestamp_rows'] += 1
            return
        if kind == 82:
            if (a not in PIPELINE_STAT_STATUS or (a == 0 and b not in (0, 1))
                    or (a == 3 and (c not in (0, 1, 2, 3) or d))
                    or (a == 4 and (c or d))):
                self.integrity['invalid_status_rows'] += 1
            elif a in self.status:
                self.status[a] = None
                self.integrity['duplicate_status_rows'] += 1
            else:
                self.status[a] = (b, c, d)
            return
        key = (a, b)
        pipeline_class, ordinal = divmod(b, 1 << 32)
        if not a or pipeline_class not in PIPELINE_CLASSES or ordinal >= 64:
            self.integrity['invalid_executable_key_rows'] += 1
        elif kind == 83:
            if c >= 1 << 32 or d >= 1 << 32:
                self.integrity['invalid_executable_metadata_rows'] += 1
            elif key in self.executables:
                self.executables[key] = None
                self.integrity['duplicate_executable_metadata_rows'] += 1
            else:
                self.executables[key] = (c, d)
        elif kind == 85:
            if key in self.isa_status:
                self.isa_status[key] = None
                self.integrity['duplicate_disassembly_status_rows'] += 1
            elif c >= len(PIPELINE_ISA_OUTCOMES) or (c == 0) != (d > 0):
                self.isa_status[key] = None
                self.integrity['invalid_disassembly_status_rows'] += 1
            else:
                self.isa_status[key] = (c, d)
        elif c not in PIPELINE_STAT_NAMES and c not in PIPELINE_ISA_NAMES:
            self.integrity['invalid_stat_code_rows'] += 1
        elif c in self.stats[key]:
            self.stats[key][c] = None
            self.integrity['duplicate_stat_rows'] += 1
        else:
            self.stats[key][c] = d

    def disassembly(self, key, stats):
        """Refuse partial or inconsistent category bundles, including duplicate stat codes."""
        if key not in self.isa_status:
            return 'missing_status', {}
        result = self.isa_status[key]
        if result is None:
            return 'invalid_status', {}
        outcome, expected = result
        observed = {code: stats[code] for code in PIPELINE_ISA_NAMES if code in stats}
        if outcome != 0:
            return ('unexpected_counts_for_unavailable_text' if observed
                    else PIPELINE_ISA_OUTCOMES[outcome]), {}
        if (len(observed) != len(PIPELINE_ISA_NAMES) or None in observed.values()
                or observed[26] != expected
                or sum(observed[code] for code in PIPELINE_ISA_NAMES if code != 26) != expected):
            return 'invalid_or_incomplete_counts', {}
        return 'complete', {PIPELINE_ISA_NAMES[code]: value for code, value in observed.items()}

    def report(self):
        def read_stat(values):
            values.sort()
            middle = len(values) // 2
            median = values[middle] if len(values) % 2 else (values[middle - 1] + values[middle]) / 2
            return {'count': len(values), 'nonzero_count': sum(value != 0 for value in values),
                    'sum': sum(values), 'min': values[0], 'median': median,
                    'p95': values[math.ceil(.95 * len(values)) - 1], 'max': values[-1]}

        status = {}
        for tag, values in sorted(self.status.items()):
            if values is not None:
                status.update(zip(PIPELINE_STAT_STATUS[tag], values))
        integrity = dict(self.integrity)
        orphan = sum(len(values) for key, values in self.stats.items() if not self.executables.get(key))
        if orphan:
            integrity['stat_entries_without_unique_executable'] = orphan
        orphan_isa = sum(not self.executables.get(key) for key in self.isa_status)
        if orphan_isa:
            integrity['disassembly_status_without_unique_executable'] = orphan_isa

        groups = {}
        for (pipeline, packed), metadata in self.executables.items():
            if metadata is None:
                continue
            stage_mask, subgroup = metadata
            group = groups.setdefault((PIPELINE_CLASSES[packed >> 32], stage_mask), {
                'executables': 0, 'pipelines': set(), 'reported_subgroup_sizes': Counter(),
                'stats': defaultdict(list), 'isa_outcomes': Counter(), 'isa_counts': defaultdict(list),
            })
            group['executables'] += 1
            group['pipelines'].add(pipeline)
            group['reported_subgroup_sizes'][subgroup] += 1
            key = (pipeline, packed)
            values = self.stats.get(key, {})
            for code, value in values.items():
                if code in PIPELINE_STAT_NAMES and value is not None:
                    group['stats'][PIPELINE_STAT_NAMES[code]].append(value)
            if self.isa_observed:
                outcome, counts = self.disassembly(key, values)
                group['isa_outcomes'][outcome] += 1
                for name, value in counts.items():
                    group['isa_counts'][name].append(value)

        aggregated = [
            {'pipeline_class': kind, 'stage_mask': mask, 'executables': group['executables'],
             'pipelines': len(group['pipelines']),
             'reported_subgroup_sizes': dict(sorted(group['reported_subgroup_sizes'].items())),
             'stats': {name: read_stat(values) for name, values in sorted(group['stats'].items())},
             **({'native_disassembly': {
                 'outcomes': dict(sorted(group['isa_outcomes'].items())),
                 'categories': {name: read_stat(values)
                                for name, values in sorted(group['isa_counts'].items())},
             }} if self.isa_observed else {})}
            for (kind, mask), group in sorted(groups.items())
        ]
        metadata_count = sum(group['executables'] for group in aggregated)
        expected = status.get('emitted_executable_records')
        return {'observed': self.observed, 'native_disassembly_observed': self.isa_observed,
                'status': status, 'integrity': integrity,
                'status_executable_count_matches': None if expected is None else metadata_count == expected,
                'groups': aggregated}


class Trace:
    def __init__(self, run):
        self.frames = []
        self.first = self.last = None
        self.starts = defaultdict(set)
        self.commits = defaultdict(list)
        self.gpu_by_serial = {}
        self.diagnostic_serials = set()
        self.inplace_rows = defaultdict(list)
        self.frame_costs = []
        self.invalid_frame_cost_rows = 0
        self.descriptor_costs = []
        self.render_optimization_rows = []
        self.invalid_render_optimization_rows = 0
        self.descriptor_version_rows = []
        self.invalid_descriptor_version_rows = 0
        self.invalid_descriptor_cost_rows = 0
        self.transfer_clock_samples = []
        self.transfer_clock_status = []
        self.invalid_transfer_clock_rows = 0
        self.pipeline_stats = PipelineStats()
        self.pipeline_times = defaultdict(list)
        self.invalid_pipeline_time_rows = 0
        self.calls = []
        self.handlers = []
        self.requests = []
        self.preflights = []
        self.transfers = defaultdict(list)
        self.transfer_waits = defaultdict(list)
        self.metal_transfer_trace = False
        self.order_valid = True
        self.intake_fifo_valid = None
        self.intake_rows = 0
        spans = defaultdict(list)
        raw = run / 'raw'
        if not raw.is_dir() or any(raw.glob('renderer-*.rnp-incomplete')):
            raise TraceError('Missing raw directory or renderer writer did not finish')
        for component in ('host', 'drawable', 'transport', 'renderer'):
            header = payload = admission = None
            previous_handler_end = previous_enqueue = previous_read_end = 0
            queued_matches = 0
            queue_started = malformed = False
            for kind, start, stop, a, b, c, d, w in rows(raw, component):
                self.transfer_row(component, kind, start, stop, a, b, c, d)
                if kind == 78:
                    if component == 'renderer' and 0 < start < stop:
                        self.frame_costs.append((start, stop, a, b, c, d))
                    else:
                        self.invalid_frame_cost_rows += 1
                    continue
                if kind == 91:
                    if component == 'renderer' and 0 < start < stop:
                        valid = w == 0 and b <= d
                        self.render_optimization_rows.append((start, stop, a, b, c, d, valid))
                        self.invalid_render_optimization_rows += not valid
                    else:
                        self.invalid_render_optimization_rows += 1
                    continue
                if kind in (86, 87):
                    if component == 'renderer' and 0 < start < stop:
                        valid = w == 0 and (kind == 86 or c == d == 0)
                        self.descriptor_version_rows.append((kind, start, stop, (a, b, c, d), valid))
                        self.invalid_descriptor_version_rows += not valid
                    else:
                        self.invalid_descriptor_version_rows += 1
                    continue
                if kind == 79:
                    if component == 'renderer' and 0 < start < stop:
                        valid = b <= a and c == d == 0
                        self.descriptor_costs.append((start, stop, a, b, valid))
                        self.invalid_descriptor_cost_rows += not valid
                    else:
                        self.invalid_descriptor_cost_rows += 1
                    continue
                if kind in (80, 81):
                    valid = component == 'renderer' and 0 < start <= stop
                    if kind == 80:
                        valid = valid and a > 0
                        if component == 'renderer':
                            self.transfer_clock_samples.append((start, stop, a, b, c, d, valid))
                    else:
                        valid = valid and a in (0, 1, 2)
                        if valid:
                            self.transfer_clock_status.append((start, stop, a, b, c, d))
                    self.invalid_transfer_clock_rows += not valid
                    continue
                if kind in (82, 83, 84, 85):
                    self.pipeline_stats.record(component, kind, start, stop, a, b, c, d)
                    continue
                if kind in (88, 89, 90):
                    if component == 'renderer' and a > 0 and 0 < start == stop:
                        self.pipeline_times[a].append((kind, start, b, c, d))
                    else:
                        self.invalid_pipeline_time_rows += 1
                    continue
                self.first = start if self.first is None else min(self.first, start)
                self.last = stop if self.last is None else max(self.last, stop)
                if component == 'host' and kind == 1:
                    self.frames.append(start)
                elif (component, kind) in (('host', 2), ('drawable', 6)):
                    spans['drawable'].append((start, stop))
                elif component == 'transport' and kind == 20 and a in ALLOCATION_OPS and c in (0, 1):
                    self.calls.append(Call(start + d, start, stop, (a, b, c)))
                elif component == 'renderer':
                    interval = (start, stop)
                    key = (a, b, c)
                    if kind == 23:
                        malformed |= header is not None
                        header, payload, admission = (key, start, stop), None, None
                        spans['input_wait'].append(interval)
                    elif kind == 24:
                        malformed |= header is None or payload is not None
                        payload = (key, start, stop)
                    elif kind == 64:
                        queue_started = True
                        self.intake_rows += 1
                        malformed |= admission is not None or payload is None or d == 0
                        admission = (key, start, stop, d)
                    elif kind == 21:
                        malformed |= queue_started and admission is None
                        self.order_valid &= previous_handler_end <= start
                        previous_handler_end = stop
                        received = read_end = enqueued = depth = None
                        aligned = (header and payload and header[0] == payload[0] == key
                                   and header[2] == payload[1])
                        if aligned:
                            if admission is None:
                                aligned = payload[2] == start
                            else:
                                aligned = (admission[0] == key and payload[2] <= admission[1]
                                           and admission[2] == start and admission[3] > 0
                                           and previous_enqueue <= admission[1]
                                           and previous_read_end <= header[1])
                        malformed |= not aligned
                        if aligned:
                            received, read_end = payload[1:]
                            previous_read_end = read_end
                            if admission is not None:
                                enqueued, _, depth = admission[1:]
                                previous_enqueue = enqueued
                                queued_matches += 1
                                spans['receiver_queue'].append((enqueued, start))
                            self.requests.append(Request(key, header[1], received, read_end,
                                                         enqueued, start, stop, depth))
                        if a in ALLOCATION_OPS and c in (0, 1):
                            self.handlers.append(Handler(start, stop, received, bool(d), key,
                                                         read_end, enqueued))
                        if a in (27, 28):
                            spans['heap_buffer' if a == 27 else 'heap_texture'].append(interval)
                        elif a not in (0, 12):
                            spans['other_handler'].append(interval)
                        header = payload = admission = None
                    elif kind == 30:
                        spans['encode'].append(interval)
                    elif kind == 65 and a == 28:
                        # The reader can preflight an upcoming request while the
                        # worker still handles the preceding one.
                        self.preflights.append((start, stop, bool(d)))
                        spans['heap_texture_preflight'].append(interval)
                    elif kind in (25, 26):
                        spans['present'].append(interval)
                    elif kind == 36 and c:
                        self.commits[c].append((start, stop, d, bool(b)))
                        if b == 0:
                            spans['async_attempt'].append(interval)
                    elif kind == 46:
                        self.diagnostic_serials.add(a >> 16)
                    elif 70 <= kind <= 77:
                        sample = self.inplace_rows[a]
                        if len(sample) <= INPLACE_ROW_LIMIT:
                            sample.append((kind, b, c, d))
                    elif kind == 48:
                        serial, part = divmod(a, 1 << 16)
                        if part:
                            self.diagnostic_serials.add(serial)
                        else:
                            # Keep at most one interval per serial. A duplicate makes it ambiguous.
                            self.gpu_by_serial[serial] = None if serial in self.gpu_by_serial else interval
                        if start < stop:
                            self.starts[start].add(serial)
                            spans['gpu'].append(interval)
            if component == 'renderer' and self.intake_rows:
                self.intake_fifo_valid = (self.order_valid and not malformed and header is None
                                          and payload is None and admission is None
                                          and queued_matches == self.intake_rows)
                if not self.intake_fifo_valid:
                    spans.pop('receiver_queue', None)
        # Older renderer analyses did not require a complete Metal client stream.
        # Its absence or truncation still leaves the renderer and host reports usable.
        if any(raw.glob('metal-*.rnp')):
            try:
                for kind, start, stop, a, b, c, d, _ in rows(raw, 'metal'):
                    if kind == 49:
                        self.transfer_row('metal', kind, start, stop, a, b, c, d)
                self.metal_transfer_trace = True
            except (OSError, TraceError):
                self.transfers.pop('twin_collection', None)
                self.transfer_waits.pop('twin_collection', None)
        self.spans = defaultdict(Spans, {name: Spans(items) for name, items in spans.items()})

    def transfer_row(self, component, kind, start, stop, a, b, c, d):
        counter = TRANSFER_ROWS.get((component, kind))
        if counter is not None:
            self.transfers[counter[0]].append((start, a, b, c, d))
        wait = TRANSFER_WAITS.get((component, kind))
        if component == 'renderer' and kind == 21:
            wait = TRANSFER_REQUESTS.get(a)
        if wait is not None:
            self.transfer_waits[wait].append((start, stop))
        if component == 'host' and kind == 1 and start <= c <= stop:
            self.transfer_waits['host_decode_call'].append((c, stop))

    def window(self, run):
        frames = sorted(self.frames)
        if self.first is None or self.last == self.first:
            raise TraceError('Trace contains no measurable interval')
        report = run / 'benchmark.json'
        if frames and not report.is_file():
            candidates = [(int(path.stem[:-1]), path) for path in run.glob('*s.json')
                          if re.fullmatch(r'\d+s', path.stem)]
            if candidates:
                _, report = max(candidates)
        if report.is_file():
            doc = json.loads(report.read_text())
            if not frames:
                raise TraceError('Host decode anchor missing from reported run')
            offset = doc.get('offset_s', 0)
            duration = doc['summary']['duration_s']
            start = frames[0] + round(offset * NS)
            stop = start + round(duration * NS)
            if start >= stop:
                raise TraceError('Report has no measurable interval')
            return start, stop
        return self.first, self.last


def gap_metrics(trace, window):
    gpu = trace.spans['gpu']
    categories = defaultdict(list)
    for (_, low), (high, _) in zip(gpu.intervals, gpu.intervals[1:]):
        start, stop = clip((low, high), window)
        if start >= stop:
            continue
        duration = high - low
        size = GAP_BINS[0 if duration < 100_000 else 1 if duration <= MS else 2]
        ids = trace.starts[high]
        matches = [[row for row in trace.commits.get(serial, ()) if not row[3]] for serial in ids]
        categories['bracketed', size].append((start, stop))
        if any(len(rows) != 1 for rows in matches):
            categories['unmatched', size].append((start, stop))
            continue
        next_calls = [rows[0] for rows in matches]
        began = min(call[0] for call in next_calls)
        if began > high:
            categories['commit_after_gpu_start', size].append((start, stop))
            continue
        categories['before_commit', size].append((start, min(stop, began)))
        categories['after_commit', size].append((max(start, began), stop))
        if all(call[0] <= call[2] <= call[1] for call in next_calls):
            returned = min(call[2] for call in next_calls)
            categories['commit_to_submit_return', size].append((max(start, began), min(stop, returned)))
            categories['after_submit_return', size].append((max(start, returned), stop))
        else:
            categories['no_submit_return_stamp', size].append((max(start, began), stop))
    output = {}
    for name in ('bracketed', 'before_commit', 'after_commit', 'unmatched', 'commit_after_gpu_start',
                 'commit_to_submit_return', 'after_submit_return', 'no_submit_return_stamp'):
        output[name] = {}
        for size in GAP_BINS:
            parts = [(a, b) for a, b in categories[name, size] if a < b]
            output[name][size] = {
                'count': len(parts),
                'ms': milliseconds(sum(b - a for a, b in parts)),
                'overlap_ms': {key: milliseconds(sum(trace.spans[key].overlap(a, b) for a, b in parts))
                               for key in GAP_OVERLAPS},
            }
    return output


def allocation_metrics(trace, window, pairs):
    output = {}
    for op in ALLOCATION_OPS:
        phases = defaultdict(list)
        matches = errors = 0
        for call, handler in pairs:
            if call.key[0] != op or max(call.start, window[0]) >= min(call.stop, window[1]):
                continue
            matches += 1
            errors += handler.failed
            intervals = {
                'caller': (call.start, call.stop), 'send_lock': (call.start, call.locked),
                'before_first_byte': (call.locked, handler.received),
                'payload_and_pre_handler': (handler.received, handler.start),
                'payload_read': (handler.received, handler.read_end),
                'read_to_enqueue': (handler.read_end, handler.enqueued or handler.read_end),
                'receiver_queue_wait': (handler.enqueued or handler.start, handler.start),
                'handler_envelope': (handler.start, handler.stop),
                'after_handler': (handler.stop, call.stop),
            }
            for name, span in intervals.items():
                span = clip(span, window)
                if span[0] < span[1]:
                    phases[name].append(span)
        encode = trace.spans['encode']
        waits = phases['before_first_byte']
        output[op] = {
            'matched': matches,
            'errors': errors,
            'phase_ms': {name: {'sum': milliseconds(sum(b - a for a, b in phases[name])),
                                'union': milliseconds(Spans(phases[name]).overlap(*window))}
                         for name in ALLOCATION_PHASES},
            'before_first_byte_with_encode_ms': {
                'sum': milliseconds(sum(encode.overlap(a, b) for a, b in waits)),
                'union': milliseconds(sum(encode.overlap(a, b) for a, b in Spans(waits).intervals)),
            },
        }
    return output


def request_metrics(trace, window):
    """Match read and handler spans by FIFO before attributing worker time to each opcode."""
    if not trace.order_valid or trace.intake_fifo_valid is False:
        return {}
    by_opcode = defaultdict(lambda: defaultdict(list))
    counts = defaultdict(int)
    depths = defaultdict(int)
    encode = trace.spans['encode']
    for request in trace.requests:
        if request.read_start >= window[1] or request.stop <= window[0]:
            continue
        op = request.key[0]
        if window[0] <= request.start < window[1]:
            counts[op] += 1
        if request.enqueued is not None and window[0] <= request.enqueued < window[1]:
            depths[op] = max(depths[op], request.depth)
        spans = by_opcode[op]
        enqueue = request.enqueued if request.enqueued is not None else request.read_end
        intervals = {
            'wait_first_byte': (request.read_start, request.received),
            'payload_read': (request.received, request.read_end),
            'read_to_enqueue': (request.read_end, enqueue),
            'receiver_queue_wait': (enqueue, request.start),
            'renderer_handler': (request.start, request.stop),
        }
        for phase, interval in intervals.items():
            left, right = clip(interval, window)
            if left < right:
                spans[phase].append((left, right))
        left, right = clip(intervals['renderer_handler'], window)
        if left < right:
            spans['handler_other'].extend(encode.gaps(left, right))
    output = {}
    for op, spans in sorted(by_opcode.items()):
        phases = {name: {'sum': milliseconds(sum(b - a for a, b in spans[name])),
                         'union': milliseconds(Spans(spans[name]).overlap(*window))}
                  for name in REQUEST_PHASES if name != 'encode'}
        phases['encode'] = {
            'sum': milliseconds(sum(encode.overlap(a, b) for a, b in spans['renderer_handler'])),
            'union': milliseconds(sum(encode.overlap(a, b)
                                      for a, b in Spans(spans['renderer_handler']).intervals)),
        }
        output[op] = {'worker_started': counts[op], 'queue_depth_max': depths.get(op),
                      'phase_ms': phases}
    return output


def preflight_metrics(trace, window):
    started = [valid for start, _, valid in trace.preflights if window[0] <= start < window[1]]
    elapsed = sum(max(0, min(stop, window[1]) - max(start, window[0]))
                  for start, stop, _ in trace.preflights)
    return {
        'started': len(started),
        'valid_started': sum(started),
        'invalid_started': len(started) - sum(started),
        'sum_ms': milliseconds(elapsed),
        'union_ms': milliseconds(trace.spans['heap_texture_preflight'].overlap(*window)),
    }


def submission_requests(raw):
    """Retain at most one encode and workload row between serial worker request records."""
    encode = shape = None
    duplicate = False
    for kind, start, stop, a, b, c, d, _ in rows(raw, 'renderer'):
        if kind == 30:
            duplicate |= encode is not None
            encode = (start, stop, a, b, c)
        elif kind == 37:
            duplicate |= shape is not None
            shape = (start, stop, a, b, c, d)
        elif kind == 21:
            if a == 12:
                yield start, stop, b, c, bool(d), encode, shape, duplicate
            encode = shape = None
            duplicate = False


def inplace_sample(rows, draws, dispatches):
    """Validate all ranges independently of the optional paired barrier measurement."""
    single = {}
    ranges = defaultdict(dict)
    duplicate = False
    for kind, a, b, c in rows:
        if kind >= 75:
            if kind in single:
                single[kind] = None
            else:
                single[kind] = (a, b, c)
        else:
            duplicate |= kind in ranges[a]
            ranges[a][kind] = (b, c)
    outcome = single.get(75)
    pair = single.get(76)
    valid_pair = pair[:2] if pair is not None and pair[2] == 1 else None
    invalid_pair = 76 in single and valid_pair is None
    if not rows:
        return 'no_sample_row', [], (), None, False
    if (outcome is None or outcome[0] >= len(INPLACE_OUTCOMES)
            or outcome[1] != dispatches or len(rows) > INPLACE_ROW_LIMIT):
        return 'invalid_sample_rows', [], (), None, 76 in single
    reason, _, expected = outcome
    status = INPLACE_OUTCOMES[reason]
    if status == 'tail_unavailable' and expected == 0:
        if ranges or 77 in single:
            return 'invalid_sample_rows', [], (), valid_pair, invalid_pair
        return status, [], (0, 0, 0), valid_pair, invalid_pair
    if reason and status != 'tail_unavailable':
        if ranges or 77 in single or expected > 1:
            return 'invalid_sample_rows', [], (), valid_pair, invalid_pair
        return status, [], (expected, 0, 0), valid_pair, invalid_pair
    coverage = single.get(77)
    if (duplicate or not 1 <= expected < INPLACE_MARK_CAP or len(ranges) != expected
            or coverage is None or coverage[2] != expected + 1):
        return 'invalid_sample_rows', [], (), valid_pair, invalid_pair

    seen_draws = seen_dispatches = crossings = 0
    last_end = 0
    last_segment = None
    decoded = []
    for ordinal, (packed, group) in enumerate(sorted(ranges.items(), key=lambda item: item[0] & 0xFFFF)):
        kind = packed >> 16
        if packed & 0xFFFF != ordinal or kind >= len(INPLACE_KINDS) or len(group) != 5:
            return 'invalid_sample_rows', [], (), valid_pair, invalid_pair
        range_draws, range_dispatches = group[70]
        start, end = group[71]
        total, segment_pair = group[72]
        first_segment, end_segment = divmod(segment_pair, 1 << 32)
        causes = (*group[73], *group[74])
        if (start != last_end or end < start or end_segment < first_segment
                or (last_segment is not None and first_segment != last_segment)
                or any(cause > total for cause in causes)):
            return 'invalid_sample_rows', [], (), valid_pair, invalid_pair
        last_end, last_segment = end, end_segment
        seen_draws += range_draws
        seen_dispatches += range_dispatches
        crossing = first_segment != end_segment
        crossings += crossing
        decoded.append((INPLACE_KINDS[kind], crossing, end - start,
                        range_draws, range_dispatches, total, *causes))
    if seen_draws > draws or seen_dispatches > dispatches or crossings != coverage[1]:
        return 'invalid_sample_rows', [], (), valid_pair, invalid_pair
    return status, decoded, (0, coverage[0], coverage[2]), valid_pair, invalid_pair


def distribution(values):
    if not values:
        return {'count': 0, 'sum_ms': 0, 'median_ms': None, 'p95_ms': None}
    values.sort()

    # Paired GPU timestamps can differ by a few nanoseconds.
    def precise_ms(ns):
        return round(ns / MS, 6)

    def quantile(fraction):
        at = (len(values) - 1) * fraction
        low, high = math.floor(at), math.ceil(at)
        return precise_ms(values[low] + (values[high] - values[low]) * (at - low))

    return {'count': len(values), 'sum_ms': precise_ms(sum(values)),
            'median_ms': quantile(.5), 'p95_ms': quantile(.95)}


def pipeline_time_metrics(rows, window):
    """Match complete diagnostic rows using submission serial, never queue adjacency."""
    counts = Counter()
    groups = defaultdict(lambda: {'samples': [], 'attempts': 0, 'work_weight': 0, 'weighted_ns': 0})
    totals = Counter()
    for items in rows.values():
        populations = [r for r in items if r[0] == 88]
        in_window = lambda r: window[0] <= r[1] < window[1]
        if len(populations) != 1:
            if any(in_window(r) for r in (populations or items)):
                counts['ambiguous_or_missing_population'] += 1
            continue
        _, at, draw_counts, dispatch_counts, selected = populations[0]
        indirect_draws, draws = divmod(draw_counts, 1 << 32)
        indirect_dispatches, dispatches = divmod(dispatch_counts, 1 << 32)
        if not window[0] <= at < window[1]:
            continue
        counts['submissions'] += 1
        outcomes = [r for r in items if r[0] == 89]
        timings = [r for r in items if r[0] == 90]
        candidates = draws + dispatches
        if selected in (0, 1) and not (draw_counts or dispatch_counts or outcomes or timings):
            counts['stride_skip' if selected == 0 else 'bad_framing'] += 1
            continue
        if selected != 2:
            counts['invalid'] += 1
            continue
        counts['selected_submissions'] += 1
        totals['draw'] += draws
        totals['compute'] += dispatches
        totals['indirect_draw'] += indirect_draws
        totals['indirect_compute'] += indirect_dispatches
        if candidates == 0 and not outcomes and not timings:
            counts['empty_selection'] += 1
            continue
        if candidates == 0 or len(outcomes) != 1:
            counts['missing_or_duplicate_outcome'] += 1
            continue
        _, finished, stage, alias, status = outcomes[0]
        if (finished < at or status not in range(7)
                or (stage == 0 and (alias or status not in (3, 4)))
                or stage not in (0, 1, 2)
                or (stage == 1 and not dispatches) or (stage == 2 and not draws)
                or (status == 1 and alias) or (status in (0, 2, 5, 6) and not alias)):
            counts['invalid'] += 1
            continue
        if status == 0:
            if len(timings) != 1 or timings[0][1] != finished or timings[0][3:] != (0, 0):
                counts['missing_or_duplicate_timing'] += 1
                continue
        elif timings:
            counts['unexpected_timing'] += 1
            continue
        outcomes_by_status = ('measured', 'no_alias', 'no_single_encoded_launch', 'encode_failed',
                              'submission_failed', 'retired_without_pair', 'pool_or_arm_refused')
        counts[outcomes_by_status[status]] += 1
        if not alias:
            continue
        group = groups[(stage, alias)]
        group['attempts'] += 1
        # Uniform selection inside each sampled submission. The 1/32 submission
        # factor cancels when computing shares of the observed candidate population.
        group['work_weight'] += candidates
        if status == 0:
            ns = timings[0][2]
            group['samples'].append(ns)
            group['weighted_ns'] += ns * candidates

    ranked = {}
    for stage, name in ((1, 'compute'), (2, 'draw')):
        candidates = [(alias, g) for (kind, alias), g in groups.items() if kind == stage]
        weight = sum(g['work_weight'] for _, g in candidates)
        candidates.sort(key=lambda item: (-item[1]['weighted_ns'], -len(item[1]['samples']), item[0]))
        measured = [(alias, g) for alias, g in candidates if g['samples']]
        ranked[name] = [{
            'rank_by_candidate_weighted_delta': rank,
            'run_local_alias': alias,
            'known_selected_ops': group['attempts'],
            'estimated_direct_ops_in_selected_submissions': group['work_weight'],
            'estimated_share_of_identified_stage_direct_ops_pct':
                round(100 * group['work_weight'] / weight, 4),
            'candidate_weighted_measured_delta_ms': round(group['weighted_ns'] / MS, 6),
            'completion_frontier_delta': distribution(group['samples']),
        } for rank, (alias, group) in enumerate(measured[:20], 1)]
    return {'coverage': dict(counts), 'selected_ops_by_stage': dict(totals),
            'ranked_anonymous_pipelines': ranked,
            'scope': 'one direct operation per sampled async submission, target stride 32',
            'interpretation': ('same-primary bottom timestamp deltas include overlap and completion effects; '
                               'weighted rank corrects for selection within a submission; losses may be biased; '
                               'small samples are noisy and do not estimate exclusive GPU occupancy')}


class InplaceWindow:
    def __init__(self):
        self.by_kind = defaultdict(lambda: [0] * 9)
        self.by_ordinal = defaultdict(lambda: [0] * 9)
        self.outcomes = Counter()
        self.coverage = Counter()
        self.sampled = []
        self.unsampled = []
        self.failed = []
        self.partial = []
        self.prefix = Counter()
        self.barrier_controls = []
        self.barrier_brackets = []
        self.barrier_deltas = []
        self.invalid_pairs = 0
        self.excluded_pairs = 0

    def add(self, sample, draws, dispatches, gpu_ns):
        status, ranges, marks, pair, invalid_pair = sample
        self.outcomes[status] += 1
        self.invalid_pairs += invalid_pair
        if status == 'tail_unavailable':
            self.partial.append(gpu_ns)
            self.excluded_pairs += pair is not None
            self.prefix['with_ranges' if ranges else 'without_ranges'] += 1
            self.prefix['range_count'] += len(ranges)
            self.prefix['span_sum_ns'] += sum(row[2] for row in ranges)
            self.prefix['cross_segment_ranges'] += sum(row[1] for row in ranges)
            self.prefix['reordered_ranges'] += sum(row[0] == 'reordered' for row in ranges)
            _, coalesced, accepted = marks
            self.prefix['accepted_marks'] += accepted
            self.prefix['coalesced_optional_marks'] += coalesced
            return
        if status != 'complete':
            group = self.unsampled if status in ('no_sample_row', 'stride_skip') else self.failed
            group.append(gpu_ns)
            self.excluded_pairs += pair is not None
            if marks:
                self.coverage['omitted_required_marks'] += marks[0]
            return
        self.sampled.append(gpu_ns)
        if pair is not None:
            control, bracket = pair
            self.barrier_controls.append(control)
            self.barrier_brackets.append(bracket)
            self.barrier_deltas.append(bracket - control)
        _, coalesced, accepted = marks
        self.coverage['coalesced_optional_marks'] += coalesced
        self.coverage['accepted_marks'] += accepted
        self.coverage['unrepresented_draws'] += draws - sum(row[3] for row in ranges)
        self.coverage['unrepresented_dispatches'] += dispatches - sum(row[4] for row in ranges)
        for ordinal, (kind, crossing, elapsed, draws, dispatches, *barriers) in enumerate(ranges):
            self.coverage['cross_segment_ranges' if crossing else 'same_segment_ranges'] += 1
            if kind == 'reordered':
                self.coverage['reordered_ranges'] += 1
                self.coverage['reordered_cross_segment_ranges'] += crossing
                grouped = 'reordered_cross_segment' if crossing else kind
                values = (1, elapsed)
            else:
                grouped = 'cross_segment' if crossing else kind
                values = (1, elapsed, draws, dispatches, *barriers)
            counts = self.by_kind[grouped]
            position = self.by_ordinal[ordinal, kind, crossing]
            for i, value in enumerate(values):
                counts[i] += value
                position[i] += value

    def report(self):
        def measured(kind, counts):
            count, elapsed, draws, dispatches, *barriers = counts
            result = {'range_count': count, 'gpu_sum_ms': milliseconds(elapsed)}
            if kind not in ('reordered', 'reordered_cross_segment'):
                result.update(draws=draws, dispatches=dispatches,
                              **dict(zip(INPLACE_BARRIERS, barriers)))
            return result

        return {
            'outcomes': dict(sorted(self.outcomes.items())),
            'ranges_by_kind': {kind: measured(kind, counts)
                               for kind, counts in sorted(self.by_kind.items())},
            'ranges_by_ordinal': [
                {'ordinal': ordinal, 'kind': kind, 'cross_segment': crossing, **measured(kind, counts)}
                for (ordinal, kind, crossing), counts in sorted(
                    self.by_ordinal.items(), key=lambda item: (-item[1][1], item[0]))
            ],
            'coverage': {key: self.coverage[key] for key in (
                'accepted_marks', 'coalesced_optional_marks', 'omitted_required_marks',
                'same_segment_ranges', 'cross_segment_ranges', 'reordered_ranges',
                'reordered_cross_segment_ranges', 'unrepresented_draws', 'unrepresented_dispatches')},
            'incomplete_prefix': {
                **{key: self.prefix[key] for key in (
                    'with_ranges', 'without_ranges', 'range_count', 'cross_segment_ranges',
                    'reordered_ranges', 'accepted_marks', 'coalesced_optional_marks')},
                'span_sum_ms': milliseconds(self.prefix['span_sum_ns']),
            },
            'whole_gpu_at_least_64_dispatches': {
                'sampled': distribution(self.sampled), 'unsampled': distribution(self.unsampled),
                'sample_failed': distribution(self.failed),
                'incomplete_prefix': distribution(self.partial),
            },
            'dispatch_barrier_pairs': {
                'control': distribution(self.barrier_controls),
                'bracket': distribution(self.barrier_brackets),
                'bracket_minus_control': distribution(self.barrier_deltas),
                'invalid_pairs': self.invalid_pairs, 'excluded_with_sample': self.excluded_pairs,
            },
        }


def work_mix(trace, raw, windows):
    """Join work shape to a unique in-request commit and its calibrated GPU serial."""
    commits = sorted((row[0], serial, len(records) != 1 or row[3])
                     for serial, records in trace.commits.items() for row in records)
    totals = [{group: [0, 0, 0] for group in WORK_GROUPS} for _ in windows]
    rejected = [Counter() for _ in windows]
    inplace = [InplaceWindow() for _ in windows]
    joined_inplace_serials = set()
    for request_start, request_end, size, mode, failed, encode, shape, duplicate in submission_requests(raw):
        reason = None
        gpu = None
        if not trace.order_valid:
            reason = 'overlapping_worker_requests'
        elif failed or mode not in (0, 1, 2):
            reason = 'not_successful_async_request'
        elif duplicate or encode is None or shape is None:
            reason = 'missing_or_ambiguous_encode_shape'
        else:
            encode_start, encode_end, count, encode_size, encode_mode = encode
            shape_start, shape_end, draws, dispatches, passes, shape_count = shape
            # The worker's encode mode identifies async submits. The wire mode
            # only says how the request arrived and whether it needs a reply.
            if encode_mode != 2:
                reason = 'not_successful_async_request'
            elif (not request_start <= encode_start <= encode_end <= request_end
                  or (encode_start, encode_end, count) != (shape_start, shape_end, shape_count)
                  or encode_size != size or draws + dispatches + passes > count):
                reason = 'encode_shape_does_not_match_request'
            else:
                first = bisect_left(commits, (request_start,))
                last = bisect_left(commits, (request_end,))
                if last - first != 1:
                    reason = 'missing_or_ambiguous_commit'
                else:
                    commit, serial, bad_commit = commits[first]
                    if bad_commit or commit < encode_end:
                        reason = 'invalid_commit'
                    elif serial in trace.diagnostic_serials:
                        reason = 'diagnostic_split'
                    else:
                        gpu = trace.gpu_by_serial.get(serial)
                        if gpu is None:
                            reason = 'missing_or_ambiguous_gpu_span'
        if reason is not None:
            for window, counts in zip(windows, rejected):
                if window[0] <= request_start < window[1]:
                    counts[reason] += 1
            continue

        gpu_start, gpu_end = gpu
        if draws and dispatches:
            group = 'mixed'
        elif draws:
            group = 'draw_only'
        elif dispatches:
            group = 'dispatch_only'
        elif passes:
            group = 'pass_without_draws'
        else:
            group = 'no_draw_dispatch_or_pass'
        groups = ['total', group]
        if serial in trace.inplace_rows:
            joined_inplace_serials.add(serial)
        if dispatches >= 64:
            groups.append('at_least_64_dispatches')
            sample = inplace_sample(trace.inplace_rows.get(serial, ()), draws, dispatches)
            for window, report in zip(windows, inplace):
                if window[0] <= gpu_start < window[1]:
                    report.add(sample, draws, dispatches, gpu_end - gpu_start)
        if gpu_end - gpu_start < 50_000:
            groups.append('gpu_under_50_us')
        for window, total in zip(windows, totals):
            left, right = clip(gpu, window)
            if left >= right and not (gpu_start == gpu_end and window[0] <= gpu_start < window[1]):
                continue
            host_left, host_right = clip((encode_start, encode_end), window)
            for name in groups:
                result = total[name]
                result[0] += 1
                result[1] += right - left
                result[2] += max(0, host_right - host_left)
    return [
        {'groups': {group: {'count': count, 'gpu_sum_ms': milliseconds(gpu_ns),
                            'encode_sum_ms': milliseconds(encode_ns)}
                    for group, (count, gpu_ns, encode_ns) in total.items()},
         'rejected_by_request_start': dict(sorted(reasons.items()))}
        for total, reasons in zip(totals, rejected)
    ], [report.report() for report in inplace], len(trace.inplace_rows.keys() - joined_inplace_serials)


FRAME_COST_NAMES = ('terminal_blit_barriers_folded', 'buffer_sets_previous',
                    'buffer_sets_written', 'bound_dispatches')


def frame_cost_intervals(rows):
    """Reject every member of an overlapping cluster rather than choosing a winner."""
    ordered = sorted(rows)
    accepted, rejected = [], []
    first = 0
    while first < len(ordered):
        end = ordered[first][1]
        following = first + 1
        while following < len(ordered) and ordered[following][0] < end:
            end = max(end, ordered[following][1])
            following += 1
        if following == first + 1:
            accepted.append(ordered[first])
        else:
            rejected.extend(ordered[first:following])
        first = following
    return accepted, rejected


def frame_cost_metrics(accepted, rejected, window):
    """Aggregate only complete intervals. Unrecorded time is never extrapolated."""
    start, stop = window
    totals = [0] * len(FRAME_COST_NAMES)
    complete = partial = covered = 0
    for a, b, *delta in accepted:
        if a >= stop or b <= start:
            continue
        if a < start or b > stop:
            partial += 1
            continue
        complete += 1
        covered += b - a
        for index, value in enumerate(delta):
            totals[index] += value
    return {
        'complete_intervals': complete,
        'partial_intervals_excluded': partial,
        'overlapping_intervals_excluded': sum(a < stop and b > start for a, b, *_ in rejected),
        'covered_ms': milliseconds(covered),
        'delta': dict(zip(FRAME_COST_NAMES, totals)) if complete else None,
    }


def frame_companion_intervals(rows, accepted_frame_costs):
    """Match each row of one companion kind to an exact, uniquely accepted row 78."""
    frame_intervals = {(start, stop) for start, stop, *_ in accepted_frame_costs}
    descriptor_intervals = {}
    for start, stop, *values, valid in rows:
        key = (start, stop)
        if key in descriptor_intervals:
            descriptor_intervals[key] = (None, 'duplicate_intervals_excluded')
        elif not valid:
            descriptor_intervals[key] = (None, 'malformed_intervals_excluded')
        elif key not in frame_intervals:
            descriptor_intervals[key] = (None, 'unpaired_intervals_excluded')
        else:
            descriptor_intervals[key] = (values, None)
    return descriptor_intervals


DESCRIPTOR_WRITE_NAMES = ('descriptor_slots_written', 'descriptor_encodings_skipped')
RENDER_OPTIMIZATION_NAMES = ('indexed_rebases_avoiding_bind', 'repeated_render_clears_elided',
                             'terminal_pass_home_barriers_folded', 'renderings_joined')
DESCRIPTOR_VERSION_NAMES = (
    'cold_or_layout_misses', 'uniform_offset_or_range_misses', 'inline_slice_misses',
    'other_or_mixed_misses', 'older_version_hits', 'address_only_dispatches',
    'immediately_previous_hits', 'sets_written', 'bound_dispatches',
)


def descriptor_version_intervals(rows, accepted_frame_costs):
    """Match one row of each kind with a unique, accepted row 78 at the same timestamps."""
    frames = {(a, b): (previous, written, bound)
              for a, b, _, previous, written, bound in accepted_frame_costs}
    paired = defaultdict(lambda: {86: [], 87: []})
    for kind, a, b, values, valid in rows:
        paired[a, b][kind].append((values, valid))
    intervals = {}
    for key, kinds in paired.items():
        misses, dispatches = kinds[86], kinds[87]
        if len(misses) > 1 or len(dispatches) > 1:
            intervals[key] = (None, 'duplicate_intervals_excluded')
        elif any(not valid for _, valid in misses + dispatches):
            intervals[key] = (None, 'malformed_intervals_excluded')
        elif not misses or not dispatches or key not in frames:
            intervals[key] = (None, 'unpaired_intervals_excluded')
        else:
            reasons = misses[0][0]
            older, address, _, _ = dispatches[0][0]
            previous, written, bound = frames[key]
            if sum(reasons) != written or written + previous + older > bound:
                # The producer's independently loaded atomic counts can straddle publication.
                intervals[key] = (None, 'inconsistent_intervals_excluded')
            else:
                intervals[key] = ((*reasons, older, address, previous, written, bound), None)
    return intervals


def descriptor_cost_metrics(intervals, window, fields=DESCRIPTOR_WRITE_NAMES):
    start, stop = window
    counts = dict(complete_intervals=0, partial_intervals_excluded=0, duplicate_intervals_excluded=0,
                  malformed_intervals_excluded=0, unpaired_intervals_excluded=0)
    if fields == DESCRIPTOR_VERSION_NAMES:
        counts['inconsistent_intervals_excluded'] = 0
    covered = 0
    totals = [0] * len(fields)
    for (a, b), (delta, exclusion) in intervals.items():
        if a >= stop or b <= start:
            continue
        if exclusion is not None:
            counts[exclusion] += 1
        elif a < start or b > stop:
            counts['partial_intervals_excluded'] += 1
        else:
            counts['complete_intervals'] += 1
            covered += b - a
            for index, value in enumerate(delta):
                totals[index] += value
    return {**counts, 'covered_ms': milliseconds(covered),
            'coverage_pct': round(100 * covered / (stop - start), 4),
            'delta': dict(zip(fields, totals)) if counts['complete_intervals'] else None}


def transfer_metrics(trace, window, frames):
    """Report observed logical volume and host elapsed spans. These are not GPU idle times."""
    start, stop = window
    decoded = bisect_left(frames, stop) - bisect_left(frames, start)
    seconds = (stop - start) / NS
    counters = {}
    for name, rows in trace.transfers.items():
        fields = TRANSFER_FIELDS[name]
        count = 0
        totals = dict.fromkeys((field for field in fields if field is not None), 0)
        for stamp, *values in rows:
            if start <= stamp < stop:
                count += 1
                for field, value in zip(fields, values):
                    if field is not None:
                        totals[field] += value
        if not count:
            continue
        rates = {field: {'mib_per_s': round(value / (1 << 20) / seconds, 6),
                         'bytes_per_decoded_frame': round(value / decoded, 2) if decoded else None}
                 for field, value in totals.items() if field.endswith('_bytes')}
        counters[name] = {'observations': count, **totals, 'byte_rates': rates}

    def elapsed(intervals):
        included = [(max(a, start), min(b, stop)) for a, b in intervals if a < stop and b > start]
        included = [(a, b) for a, b in included if a < b]
        return {'intervals': len(included), 'sum_ms': milliseconds(sum(b - a for a, b in included)),
                'union_ms': milliseconds(Spans(included).overlap(start, stop))} if included else None

    waits = {name: measured for name, ranges in trace.transfer_waits.items()
             if (measured := elapsed(ranges)) is not None}
    commits = (row for items in trace.commits.values() for row in items)
    wait_for_completion = elapsed((a, b) for a, b, _, failed in commits if not failed)
    if wait_for_completion is not None:
        waits['async_commit_to_completion'] = wait_for_completion
    commits = (row for items in trace.commits.values() for row in items)
    after_callback = elapsed((callback, b) for a, b, callback, failed in commits
                             if not failed and a <= callback <= b)
    if after_callback is not None:
        waits['async_submit_callback_to_completion'] = after_callback

    return {'decoded_frames': decoded, 'metal_transfer_trace_available': trace.metal_transfer_trace,
            'logical_counters': counters, 'host_elapsed': waits}


def transfer_clock_intervals(rows):
    """Consecutive drain intervals are coverage records, not sample-time records."""
    bounds = Counter((start, stop) for start, stop, *_ in rows)
    unique = [row for row in rows if bounds[row[:2]] == 1]
    duration, overlapping = frame_cost_intervals(row for row in unique if row[0] < row[1])
    points = [row for row in unique if row[0] == row[1]]
    rejected = [row for row in rows if bounds[row[:2]] != 1]
    return duration + points, overlapping + rejected


def transfer_clock_metrics(samples, identifiers, statuses, rejected, window):
    start, stop = window
    control, gate, extra, submit_spacing = [], [], [], []
    sampled_bytes = invalid = duplicate = 0
    for copy_submit, main_submit, serial, size, control_ns, gate_ns, valid in samples:
        if not start <= main_submit < stop:
            continue
        if not valid:
            invalid += 1
        elif identifiers[serial] != 1:
            duplicate += 1
        else:
            sampled_bytes += size
            control.append(control_ns)
            gate.append(gate_ns)
            extra.append(gate_ns - control_ns)
            submit_spacing.append(main_submit - copy_submit)

    def intersects(a, b):
        return start <= a < stop if a == b else a < stop and b > start

    counts = defaultdict(lambda: [0, 0, 0, 0])
    covered = partial = 0
    for begin, end, lane, emitted, dropped, refused in statuses:
        if not intersects(begin, end):
            continue
        if begin < start or end > stop:
            partial += 1
            continue
        covered += end - begin
        tally = counts[('off', 'main', 'beside')[lane]]
        tally[0] += 1
        tally[1] += emitted
        tally[2] += dropped
        tally[3] += refused
    return {
        'paired_samples': len(control),
        'malformed_sample_rows': invalid,
        'duplicate_timeline_rows': duplicate,
        'sampled_logical_batch_bytes': sampled_bytes if control else None,
        'gpu_control': distribution(control),
        'gpu_gate_bracket': distribution(gate),
        'gpu_bracket_minus_control': distribution(extra),
        'cpu_copy_to_main_submit_spacing': distribution(submit_spacing),
        'drain_coverage': {
            'covered_ms': milliseconds(covered),
            'coverage_pct': round(100 * covered / (stop - start), 4),
            'partial_intervals_excluded': partial,
            'duplicate_or_overlapping_intervals_excluded':
                sum(intersects(a, b) for a, b, *_ in rejected),
            'by_lane': {
                name: {'complete_status_rows': count, 'samples_emitted_by_drain': emitted,
                       'runtime_selected_samples_dropped': dropped, 'renderer_samples_rejected': refused}
                for name, (count, emitted, dropped, refused) in sorted(counts.items())
            },
        },
    }


def summarize(trace, run, segments):
    start, stop = trace.window(run)
    duration = stop - start
    windows = [(start, stop)]
    for begin, end in segments:
        if not (math.isfinite(begin) and math.isfinite(end) and 0 <= begin < end):
            raise TraceError('Segment bounds must be finite, increasing, nonnegative seconds')
        window = (start + round(begin * NS), start + round(end * NS))
        if window[0] >= window[1] or window[1] > stop:
            raise TraceError('Segment falls outside the measured interval')
        windows.append(window)
    valid_calls = [call for call in trace.calls if call.start <= call.locked <= call.stop]
    can_pair = trace.order_valid and trace.intake_fifo_valid is not False
    pairs = list(pair_calls(valid_calls, trace.handlers)) if can_pair else []
    gpu = trace.spans['gpu']
    mix, inplace, unjoined = work_mix(trace, run / 'raw', windows)
    accepted_costs, rejected_costs = frame_cost_intervals(trace.frame_costs)
    descriptor_costs = frame_companion_intervals(trace.descriptor_costs, accepted_costs)
    render_optimizations = frame_companion_intervals(trace.render_optimization_rows, accepted_costs)
    descriptor_versions = descriptor_version_intervals(trace.descriptor_version_rows, accepted_costs)
    result = []
    frames = sorted(trace.frames)
    clock_identifiers = Counter(row[2] for row in trace.transfer_clock_samples if row[2])
    clock_status, rejected_clock_status = transfer_clock_intervals(trace.transfer_clock_status)
    for window, work, sample in zip(windows, mix, inplace):
        span = window[1] - window[0]
        covered = gpu.overlap(*window)
        observed = bool(gpu.intervals)
        attempts = trace.spans['async_attempt']
        uncovered_without_attempt = None
        if observed and attempts.intervals:
            uncovered_without_attempt = milliseconds(sum(
                b - a - attempts.overlap(a, b) for a, b in gpu.gaps(*window)))
        result.append({
            'from_s': round((window[0] - start) / NS, 9),
            'to_s': round((window[1] - start) / NS, 9),
            'calibrated_coverage_pct': round(100 * covered / span, 4) if observed else None,
            'uncovered_ms': milliseconds(span - covered) if observed else None,
            'uncovered_without_observed_async_attempt_ms': uncovered_without_attempt,
            'uncovered_gap_phases': gap_metrics(trace, window) if observed else {},
            'allocations_by_opcode': allocation_metrics(trace, window, pairs),
            'renderer_requests_by_opcode': request_metrics(trace, window),
            'heap_texture_preflight': preflight_metrics(trace, window),
            'gpu_work_mix': work,
            'inplace_gpu_ranges': sample,
            'pipeline_gpu_samples': pipeline_time_metrics(trace.pipeline_times, window),
            'renderer_frame_costs': frame_cost_metrics(accepted_costs, rejected_costs, window),
            'memory_transfer_and_host_sync': transfer_metrics(trace, window, frames),
            'transfer_clock': transfer_clock_metrics(
                trace.transfer_clock_samples, clock_identifiers, clock_status, rejected_clock_status, window),
            'renderer_descriptor_write_costs': descriptor_cost_metrics(descriptor_costs, window),
            'renderer_render_optimization_hits': descriptor_cost_metrics(
                render_optimizations, window, RENDER_OPTIMIZATION_NAMES),
            'renderer_descriptor_versions': descriptor_cost_metrics(
                descriptor_versions, window, DESCRIPTOR_VERSION_NAMES),
        })
    return {'measured_s': round(duration / NS, 9), 'renderer_request_order_valid': int(trace.order_valid),
            'renderer_intake_fifo_valid': trace.intake_fifo_valid,
            'renderer_intake_queue_rows': trace.intake_rows,
            'allocation_client_calls': len(trace.calls), 'allocation_renderer_handlers': len(trace.handlers),
            'allocation_matched_calls': len(pairs),
            'inplace_serials_without_work_match': unjoined,
            'renderer_frame_cost_invalid_rows': trace.invalid_frame_cost_rows,
            'renderer_descriptor_write_invalid_rows': trace.invalid_descriptor_cost_rows,
            'renderer_render_optimization_invalid_rows': trace.invalid_render_optimization_rows,
            'renderer_descriptor_version_invalid_rows': trace.invalid_descriptor_version_rows,
            'renderer_transfer_clock_invalid_rows': trace.invalid_transfer_clock_rows,
            'renderer_pipeline_time_invalid_rows': trace.invalid_pipeline_time_rows,
            'renderer_pipeline_executable_statistics': trace.pipeline_stats.report(), 'windows': result}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('run', type=Path, help='completed run directory, relative to the current directory')
    parser.add_argument('--segment', type=float, nargs=2, action='append', metavar=('FROM_S', 'TO_S'))
    args = parser.parse_args()
    if args.run.is_absolute():
        parser.error('Use a relative run directory')
    try:
        result = summarize(Trace(args.run), args.run, args.segment or ())
    except TraceError as error:
        parser.exit(1, f'{error}\n')
    except (OSError, ValueError, KeyError, TypeError, AttributeError, OverflowError):
        parser.exit(1, 'Could not read the completed lab run\n')
    print(json.dumps(result, indent=2, allow_nan=False))


if __name__ == '__main__':
    main()
