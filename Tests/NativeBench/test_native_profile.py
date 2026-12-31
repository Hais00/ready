#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Check the numeric profile writers and reader with synthetic traces. Never opens a GPU.

    python3 Tests/NativeBench/test_native_profile.py
    python3 Tests/NativeBench/test_native_profile.py --scale scratch [--rows 20000000]
"""
import argparse
import collections
import json
import os
from pathlib import Path
import random
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import unittest

LAB = Path(__file__).resolve().parents[2]
sys.dont_write_bytecode = True
sys.path.insert(0, str(LAB/'Scripts'))
import native_profile as profile  # noqa: E402

NS = profile.NS
MS = 1_000_000
T0 = 1000 * NS


def row(kind, start, end=None, a=0, b=0, c=0, d=0, thread=1):
    return (kind, start, start if end is None else end, a, b, c, d, thread)


def pack(rows):
    return b''.join(profile.ROW.pack(*x) for x in rows)


def buffer_rows(start, frames, step):
    """Captures of two buffers, with their bindings, as the Metal client writes them."""
    for i in range(frames):
        t, cmd, cap = start + i*step, 500 + i, 900 + i
        yield row(44, t - 2*MS, None, cmd, 7, 6, 1 << 32)
        yield row(44, t - 2*MS, None, cmd, 3, 28, 1)
        yield row(44, t - 2*MS, None, cmd, 8, 12, 0)
        for n, bid in enumerate((7, 8)):
            key = dict(start=t + n*MS, end=t + (3 + n)*MS, a=bid)
            yield row(40, **key, b=3 if bid == 7 else 0, c=4096, d=0)
            yield row(41, **key, b=0 if i % 3 else 16, c=16, d=1)
            yield row(42, **key, b=cap, c=t + n*MS + 10, d=t + n*MS + 500)
            yield row(45, **key, c=100)
        yield row(43, t, t + 5*MS, cap, cmd, 2)


class Folder(unittest.TestCase):
    def setUp(self):
        self.work = tempfile.TemporaryDirectory(prefix='profile-test.')
        self.addCleanup(self.work.cleanup)
        self.folder = Path(self.work.name).resolve()

    def put(self, name, rows):
        (self.folder/name).write_bytes(pack(rows))


class Reader(Folder):
    def test_segments_join_in_numeric_order(self):
        # Eleven segments: a lexical order would read .10 before .2.
        for i in range(11):
            name = 'drawable-5.rnp' if not i else f'drawable-5.{i}.rnp'
            self.put(name, [row(5, T0 + i*MS, a=i, d=1 + i//2)])
        self.put('host-4.rnp', [row(1, T0, T0 + NS, a=1)])
        self.put('lab-5.rnp', [row(50, T0)])
        self.put('lab-6.rnp', [row(50, T0)])
        paths = profile.streams(self.folder)['drawable']
        self.assertEqual([next(profile.read(p))[3] for p in paths], list(range(11)))
        doc = profile.report(self.folder)
        self.assertEqual(doc['streams']['drawable']['records'], 11)
        self.assertEqual(doc['summary']['repeated_payloads'], 5)
        self.assertFalse(doc['streams']['drawable']['truncated'])
        self.assertNotIn('lab', doc['streams'])

    def test_two_sessions_and_missing_segment(self):
        self.put('metal-1.rnp', [row(1, T0)])
        self.put('metal-2.1.rnp', [row(1, T0)])
        with self.assertRaisesRegex(ValueError, 'one session'):
            profile.report(self.folder)
        (self.folder/'metal-2.1.rnp').unlink()
        self.put('metal-1.2.rnp', [row(1, T0)])
        with self.assertRaisesRegex(ValueError, 'missing trace segment'):
            profile.report(self.folder)

    def test_truncation_marker_and_legacy_cap(self):
        self.put('metal-1.rnp', [row(1, T0, T0 + MS, a=1), row(1, T0 + MS, T0 + 2*MS, a=2)])
        self.put('metal-1.1.rnp', [row(63, T0 + 900*NS, a=2)])
        doc = profile.report(self.folder)
        self.assertEqual(doc['streams']['metal'], dict(records=2, capped=True, last_ms=2.0, truncated=True))
        self.assertEqual(doc['summary']['duration_s'], .002)     # the marker is not an event
        (self.folder/'metal-1.1.rnp').unlink()
        self.assertFalse(profile.report(self.folder)['streams']['metal']['truncated'])
        previous, profile.SEGMENT_ROWS = profile.SEGMENT_ROWS, 2
        try:
            self.assertTrue(profile.report(self.folder)['streams']['metal']['truncated'])
            self.put('metal-1.1.rnp', [row(1, T0 + 2*MS, a=3)])  # rotated: a full file is normal
            self.assertFalse(profile.report(self.folder)['streams']['metal']['truncated'])
        finally:
            profile.SEGMENT_ROWS = previous

    def test_renderer_incomplete_marker_requires_writer_shutdown(self):
        self.put('renderer-1.rnp', [row(21, T0, T0 + MS, a=12)])
        marker = self.folder/'renderer-1.rnp-incomplete'
        marker.touch()
        with self.assertRaisesRegex(ValueError, 'writer is still active or did not finish cleanly'):
            profile.streams(self.folder)
        with self.assertRaisesRegex(ValueError, 'incomplete renderer trace'):
            profile.report(self.folder)
        marker.unlink()
        state = profile.report(self.folder)['streams']['renderer']
        self.assertEqual(state['records'], 1)
        self.assertFalse(state['truncated'])

    def test_renderer_that_ended_with_its_game_is_reported_up_to_the_cut(self):
        self.put('host-1.rnp', [row(1, T0, T0 + MS, a=1), row(1, T0 + 900*MS, T0 + 901*MS, a=2)])
        self.put('renderer-1.rnp', [row(21, T0, T0 + MS, a=12), row(21, T0 + 1200*MS, T0 + 1201*MS, a=12)])
        (self.folder/'renderer-1.rnp-incomplete').touch()
        with self.assertRaisesRegex(ValueError, 'incomplete renderer trace'):
            profile.report(self.folder, 1)
        doc = profile.report(self.folder, 1, unfinished=True)
        self.assertEqual(doc['summary']['received'], 2)
        self.assertEqual((doc['streams']['renderer']['unfinished'], doc['streams']['renderer']['dropped_rows']), (True, 'unknown'))
        with self.assertRaisesRegex(ValueError, 'cut before the end of the interval'):
            profile.report(self.folder, 2, unfinished=True)
        # A finished trace is not touched by the permission.
        (self.folder/'renderer-1.rnp-incomplete').unlink()
        self.assertNotIn('unfinished', profile.report(self.folder, 2, unfinished=True)['streams']['renderer'])

    def test_renderer_drops_are_refused_and_older_truncation_stays_reportable(self):
        completed = row(21, T0, T0 + MS, a=12)
        self.put('renderer-1.rnp', [completed, row(63, T0 + 2*MS, a=1, b=9)])
        with self.assertRaisesRegex(ValueError, 'writer reported dropped rows'):
            profile.report(self.folder)
        self.put('renderer-1.rnp', [completed, row(63, T0 + 2*MS, a=1)])
        doc = profile.report(self.folder)
        self.assertTrue(doc['streams']['renderer']['truncated'])
        self.assertTrue(doc['streams']['renderer']['capped'])
        self.assertEqual(doc['streams']['renderer']['records'], 1)
        self.assertEqual(doc['summary']['duration_s'], .001)

    def test_invalid_row_and_partial_tail(self):
        (self.folder/'host-1.rnp').write_bytes(pack([row(1, T0, T0 + MS)]) + b'half')
        self.assertEqual(profile.report(self.folder)['summary']['received'], 1)
        self.put('host-1.rnp', [row(1, T0, T0 - 1)])
        with self.assertRaisesRegex(ValueError, 'invalid timing'):
            profile.report(self.folder)

    def test_receiver_queue_partitions_time_and_depth(self):
        self.put('host-1.rnp', [row(1, T0, T0 + MS, a=1)])
        self.put('renderer-2.rnp', [
            row(23, T0, T0 + MS, a=27, c=1),
            row(24, T0 + MS, T0 + 2*MS, a=27, c=1),
            row(65, T0 + 950*MS, T0 + 1050*MS, a=28, b=64, c=123, d=1),
            row(64, T0 + 900*MS, T0 + 1100*MS, a=27, c=1, d=3),
            row(21, T0 + 1100*MS, T0 + 1200*MS, a=27, c=1),
        ])
        result = profile.report(self.folder, seconds=2)
        name = 'receiver_queue_wait'
        queue = result['summary']['renderer_requests_by_opcode']['27'][name]
        self.assertEqual(queue, dict(started=1, union_ms=200, sum_ms=200, depth_max=3))
        self.assertEqual(result['seconds'][0]['events'][name]['union_ms'], 100)
        self.assertEqual(result['seconds'][1]['events'][name]['union_ms'], 100)
        self.assertEqual(result['seconds'][1]['events'][name]['started'], 0)
        preflight = result['summary']['renderer_requests_by_opcode']['28']['heap_texture_preflight']
        self.assertEqual(preflight, dict(started=1, union_ms=100, sum_ms=100))

    def test_new_summary_keys(self):
        starts = [200, 210, 230, 330, 600]                       # ms; gaps 10, 20, 100, 270
        rows = [row(1, T0 + t*MS, a=i if i != 4 else 3) for i, t in enumerate(starts)]
        hashes = [11, 11, 0, 0, 11, 22, 22, 22]
        rows += [row(5, T0 + i*MS, d=h) for i, h in enumerate(hashes)]
        rows += [row(4, T0, b=0), row(4, T0, b=5), row(4, T0, b=6)]
        s = profile.summarize(rows, T0, T0 + NS)
        self.assertEqual((s['received'], s['distinct_received'], s['average_fps']), (5, 4, 4.0))
        self.assertEqual((s['produced'], s['payload_hashes'], s['distinct_payloads'], s['repeated_payloads']),
                         (8, 6, 2, 3))
        self.assertEqual((s['median_gap_ms'], s['p95_gap_ms'], s['p99_gap_ms']), (60.0, 244.5, 264.9))
        # Lead 200 ms and tail 400 ms count as pauses; exactly 100 ms does not exceed 100 ms.
        self.assertEqual((s['pauses_over_100ms'], s['pauses_over_250ms'], s['longest_pause_ms']), (3, 2, 400.0))
        self.assertEqual(s['presents_confirmed'], 2)
        empty = profile.summarize([], T0, T0 + NS)
        self.assertEqual((empty['longest_pause_ms'], empty['pauses_over_250ms'], empty['p95_gap_ms']),
                         (1000.0, 1, None))

    def test_twin_and_early_rows(self):
        self.put('host-1.rnp', [row(1, T0, T0 + MS)])
        # A graphics pass, bytes a twin sent early, and the runtime's own count.
        self.put('renderer-1.rnp', [row(50, T0, a=3, b=2, c=96), row(50, T0, d=4096),
                                    row(52, T0, a=5, b=8192, c=2, d=1), row(52, T0, a=1, b=4, c=1)])
        # The lab's receipt is a row of kind 50 too, in a stream of its own.
        self.put('lab-1.rnp', [row(50, T0, a=1, d=1)])
        s = profile.report(self.folder)['summary']
        self.assertEqual((s['twin_records'], s['twin_ranges'], s['twin_bytes'], s['twin_early_bytes']),
                         (3, 2, 96, 4096))
        self.assertEqual((s['early_ranges'], s['early_bytes'], s['early_batches'], s['early_batches_running']),
                         (6, 8196, 3, 1))

    def test_report_equals_direct_summary(self):
        """The per-second accumulation must add up to one pass over all rows."""
        random.seed(5)
        rows = []
        for i in range(6000):
            kind = random.choice([1, 3, 4, 5, 6, 10, 19, 20, 21, 31, 34, 37])
            t = T0 + random.randrange(0, 8*NS, 1000)
            if i % 50 == 0:
                t = T0 + random.randrange(1, 8)*NS                # exactly on a boundary
            length = random.choice([0, 1000, 5*MS, 3*NS if i % 97 == 0 else MS])
            rows.append(row(kind, t, t + length, random.randrange(40), random.randrange(3),
                            t + length//2, random.randrange(4)))
        rows.append(row(1, T0, T0 + MS))
        rows.append(row(22, T0, a=1))
        rows += buffer_rows(T0 + MS, 200, 35*MS)
        parts = dict(host=rows[::3], metal=rows[1::3], renderer=rows[2::3])
        parts['metal'] += [x for name in ('host', 'renderer') for x in parts[name] if x[0] >= 40]
        for name in ('host', 'renderer'):
            parts[name] = [x for x in parts[name] if x[0] < 40]
        for name, part in parts.items():
            self.put(f'{name}-1.rnp', part[:len(part)//2])
            self.put(f'{name}-1.1.rnp', part[len(part)//2:])
        joined = [x for name in sorted(parts) for x in parts[name]]
        for args in [(), (5,), (5, 2.5), (60,), (.25,)]:
            doc = profile.report(self.folder, *args)
            # Without --seconds the trace starts at its first row of any kind.
            start = T0 + round((args[1] if len(args) > 1 else 0)*NS) if args else min(x[1] for x in joined)
            end = T0 + int(args[0]*NS) if args else max(x[2] for x in joined)
            small = [x for x in joined if x[0] < 40]
            self.assertEqual(json.dumps(doc['summary']), json.dumps(profile.summarize(small, start, end)))
            for k, entry in enumerate(doc['seconds']):
                expected = profile.summarize(small, start + k*NS, min(start + (k+1)*NS, end))
                self.assertEqual(entry, dict(second=k, **expected))
            expected = profile.buffer_report(parts['metal'], start, end)
            self.assertTrue(expected['buffers'] and expected['buffers'][0]['bindings'])
            self.assertEqual(json.dumps(doc['buffer_profile']), json.dumps(expected))
            self.assertTrue(doc['ring_negotiated'])

    def test_buffer_rows_are_bounded(self):
        rows = [row(1, T0)] + list(buffer_rows(T0, 100, 40*MS))   # 200 pair rows per second
        self.put('metal-1.rnp', rows)
        previous, profile.BUFFER_ROWS = profile.BUFFER_ROWS, 450
        try:
            doc = profile.report(self.folder, 4)
            limited = doc['buffer_profile']
            self.assertEqual(limited.pop('analyzed_s'), 2.0)
            self.assertEqual(limited, profile.buffer_report(rows, T0, T0 + 2*NS))
        finally:
            profile.BUFFER_ROWS = previous
        self.assertNotIn('analyzed_s', profile.report(self.folder, 4)['buffer_profile'])


HEADER = ('publish_uptime_ns,previous_publish_uptime_ns,read_uptime_ns,busy_pct,core_mhz,'
          'vram_used_mib,pcie_host_to_gpu_mib_s\n')


class Sensors(Folder):
    def write(self, samples):
        path = self.folder/'amd.csv'
        path.write_text(HEADER + ''.join(
            f'{right},{left},{right},{busy},{mhz},,\n' for left, right, busy, mhz in samples))
        return path

    def test_weighting_holes_and_missing_cells(self):
        ms = lambda t: T0 + t*MS
        path = self.write([(ms(0), ms(100), 100, 1000), (ms(100), ms(200), 100, ''),
                           (ms(200), ms(300), 50, 2000), (ms(300), ms(900), 0, 9999),   # hole: > 3 x median
                           (ms(900), ms(1000), '', 3000), (ms(950), ms(1050), 95, 1500)])
        s = profile.gpu_sensors(path, ms(50), ms(1050))
        self.assertEqual((s['samples'], s['median_interval_ms']), (4, 100.0))
        # 50 ms of 100, 100 ms of 100, 100 ms of 50, then 50 ms of 95 after the overlap.
        self.assertEqual((s['covered_s'], s['coverage']), (.3, .3))
        busy = s['busy_pct']
        self.assertEqual((busy['mean'], busy['peak']), (82.5, 100))
        self.assertEqual((busy['p5'], busy['p50'], busy['p95']), (50, 95, 100))
        self.assertEqual((busy['share_at_least_99'], busy['share_at_least_95']), (.5, round(2/3, 6)))
        self.assertEqual(busy['histogram_s'], [0, 0, 0, 0, 0, .1, 0, 0, 0, .2])
        self.assertEqual(s['core_mhz'], dict(mean=round((50*1000 + 100*2000 + 100*3000 + 50*1500)/300, 4),
                                             peak=3000))
        self.assertNotIn('vram_used_mib', s)
        longer = profile.gpu_sensors(path, ms(50), ms(1050), limit_ns=NS)
        self.assertEqual((longer['coverage'], longer['busy_pct']['peak']), (.9, 100))

    def test_no_samples_never_raises(self):
        empty = dict(samples=0, coverage=0)
        self.assertEqual(profile.gpu_sensors(self.folder/'absent.csv', T0, T0 + NS), empty)
        for text in ('', HEADER, 'nonsense\n1,2\n', HEADER + 'x,y,z\n,,,\n'):
            (self.folder/'bad.csv').write_text(text)
            self.assertEqual(profile.gpu_sensors(self.folder/'bad.csv', T0, T0 + NS), empty, text)
        (self.folder/'bad.csv').write_bytes(b'\xff\x00\xfe' * 100)
        self.assertEqual(profile.gpu_sensors(self.folder/'bad.csv', T0, T0 + NS), empty)
        path = self.write([(T0, T0 + MS, 10, 1)])
        self.assertEqual(profile.gpu_sensors(path, T0 + NS, T0 + 2*NS), empty)

    def test_command_line_and_compact(self):
        self.put('host-1.rnp', [row(1, T0, T0 + MS, a=1), row(1, T0 + 1500*MS, a=2)])
        path = self.write([(T0 + i*100*MS, T0 + (i+1)*100*MS, 80 if i < 10 else 40, 1) for i in range(15)])
        output = subprocess.check_output(
            [sys.executable, '-B', LAB/'Scripts/native_profile.py', 'report', self.folder,
             '--seconds', '3', '--offset', '1', '--sensors', path])
        doc = json.loads(output)
        self.assertEqual([x['busy_pct'] for x in doc['seconds']], [40, None])
        self.assertEqual(doc['sensors']['coverage'], .25)
        short = profile.compact(doc)
        self.assertEqual((short['gpu_busy_mean'], short['gpu_busy_coverage'], short['distinct_received']),
                         (40, .25, 1))
        self.assertIsNone(short['distinct_payloads'])
        plain = profile.report(self.folder, 3)
        self.assertNotIn('sensors', plain)
        self.assertIsNone(profile.compact(plain)['gpu_busy_coverage'])
        self.assertEqual(set(short), {
            'average_fps', 'distinct_received', 'distinct_payloads', 'median_gap_ms', 'p95_gap_ms',
            'p99_gap_ms', 'longest_pause_ms', 'renderer_errors', 'gpu_busy_mean', 'gpu_busy_coverage'})


WRITER = r'''
#define RNP_COMPONENT "host"
#include "ReadyNativeProfile.h"
static int total;
static void *run(void *arg) {
    uint64_t id = (uintptr_t)arg;
    for (int i = 0; i < total; ++i) {
        uint64_t now = RNPClock();
        RNPRecord(30, now, now + 1, id * 1000000 + i, 0, 0, 0);
    }
    return NULL;
}
int main(int argc, char **argv) {
    int threads = atoi(argv[1]);
    total = atoi(argv[2]);
    if (!RNPNow()) return 2;
    if (argc > 3) {   // Occupy the second segment name.
        char name[64];
        snprintf(name, sizeof(name), "host-%d.1.rnp", getpid());
        close(openat(rnpDir, name, O_WRONLY | O_CREAT | O_EXCL, 0600));
    }
    pthread_t t[16];
    for (int i = 0; i < threads; ++i) pthread_create(&t[i], NULL, run, (void *)(uintptr_t)i);
    for (int i = 0; i < threads; ++i) pthread_join(t[i], NULL);
    for (uint32_t kind = 39; kind <= 46; ++kind) RNPRecord(kind, 5, 6, kind, 0, 0, 0);
    if (rnpSegment && !(fcntl(fileno(rnpStream), F_GETFD) & FD_CLOEXEC)) return 3;
    return 0;
}
'''


class Writer(Folder):
    @classmethod
    def setUpClass(cls):
        cls.build = tempfile.TemporaryDirectory(prefix='profile-writer.')
        work = Path(cls.build.name)
        (work/'writer.c').write_text(WRITER)
        cls.binary = {}
        for rows in (7, 1000):
            cls.binary[rows] = work/f'writer{rows}'
            subprocess.run(['/usr/bin/clang', '-std=gnu11', '-O2', '-Wall', '-Wextra', '-Werror',
                            f'-DRNP_SEGMENT_ROWS={rows}', '-I', LAB/'NativeEmbedding',
                            work/'writer.c', '-o', cls.binary[rows]], check=True)

    @classmethod
    def tearDownClass(cls):
        cls.build.cleanup()

    def run_writer(self, rows, *args, detail=None):
        env = dict(os.environ, READY_NATIVE_PROFILE_DIR=str(self.folder))
        env.pop('READY_NATIVE_PROFILE_DETAIL', None)
        if detail is not None:
            env['READY_NATIVE_PROFILE_DETAIL'] = detail
        subprocess.run([self.binary[rows], *map(str, args)], env=env, check=True)
        paths = profile.streams(self.folder)['host']
        for path in paths:
            self.assertEqual(path.stat().st_mode & 0o777, 0o600)
        return [list(profile.read(path)) for path in paths]

    def test_rotation_loses_and_duplicates_nothing(self):
        segments = self.run_writer(1000, 8, 3000)
        total = 8*3000 + 8
        self.assertEqual([len(x) for x in segments], [1000]*(total//1000) + [total % 1000])
        ids = collections.Counter(x[3] for part in segments for x in part if x[0] == 30)
        self.assertEqual(ids, collections.Counter(t*1000000 + i for t in range(8) for i in range(3000)))

    def test_hard_limit_ends_with_one_marker(self):
        segments = self.run_writer(7, 4, 500)
        self.assertEqual([len(x) for x in segments], [7]*63 + [8])
        rows = [x for part in segments for x in part]
        self.assertEqual([(x[0], x[3]) for x in rows if x[0] == 63], [(63, 64)])
        self.assertEqual(rows[-1][0], 63)
        self.assertEqual(len({x[3] for x in rows[:-1]}), 64*7)

    def test_exactly_full_is_not_truncated(self):
        segments = self.run_writer(7, 1, 64*7 - 8)
        self.assertEqual([len(x) for x in segments], [7]*64)
        self.assertNotIn(63, [x[0] for part in segments for x in part])

    def test_blocked_next_segment_only_disables(self):
        segments = self.run_writer(7, 2, 50, 'block')
        self.assertEqual([len(x) for x in segments], [8, 0])
        self.assertEqual((segments[0][-1][0], segments[0][-1][3]), (63, 1))

    def test_detail_switch(self):
        for detail, kept in ((None, range(39, 47)), ('1', range(39, 47)), ('0', (39, 46))):
            shutil.rmtree(self.folder)
            self.folder.mkdir(mode=0o700)
            segments = self.run_writer(1000, 0, 0, detail=detail)
            self.assertEqual([x[0] for x in segments[0]], list(kept), detail)


def generate(folder, total, seconds, detail_share):
    """A trace of `total` rows over `seconds`, mostly per-buffer rows like a real one."""
    frames = seconds*60
    per_frame = total//frames
    step = seconds*NS//frames
    pairs = int(per_frame*detail_share) * 3//10 // 4        # 40, 41, 42, 45
    bindings = int(per_frame*detail_share) - pairs*4 - 1    # 44, then one 43
    others = per_frame - pairs*4 - bindings - 1
    kinds = (10, 14, 18, 20, 21, 23, 24, 37)
    files = {}
    written = collections.Counter()
    pending = collections.defaultdict(bytearray)

    def flush(name, force=False):
        data = pending[name]
        while len(data) >= 1 << 20 or (force and data):
            index = written[name]//profile.SEGMENT_ROWS
            room = (profile.SEGMENT_ROWS - written[name] % profile.SEGMENT_ROWS)*64
            chunk = data[:min(room, len(data))]
            del data[:len(chunk)]
            key = (name, index)
            if key not in files:
                files[key] = (folder/(f'{name}-1.{index}.rnp' if index else f'{name}-1.rnp')).open('wb')
            files[key].write(chunk)
            written[name] += len(chunk)//64

    put = profile.ROW.pack
    for f in range(frames):
        t, cap = T0 + f*step, 1 << 40 | f
        pending['host'] += put(1, t, t + MS, f, 90000, t + 10, 2, 1)
        pending['drawable'] += put(5, t, t + 2*MS, f, 90000, t, f//2 + 1, 1)
        metal = pending['metal']
        for i in range(pairs):
            bid, a, b = i % 900 + 1, t + i*1000, t + i*1000 + 800
            metal += put(40, a, b, bid, 0, 65536, 0, 2)
            metal += put(41, a, b, bid, i % 4*16, 64, 1, 2)
            metal += put(42, a, b, bid, cap, a + 10, a + 500, 2)
            metal += put(45, a, b, bid, 0, 100, 0, 2)
        for i in range(bindings):
            metal += put(44, t, t, f % 4000, i % 900 + 1, 6, i % 31, 2)
        metal += put(43, t, t + 3*MS, cap, f % 4000, pairs, 0, 2)
        for i in range(others - 2):
            a = t + i*(step//max(1, others))
            pending['renderer' if i % 2 else 'metal'] += put(kinds[i % 8], a, a + 5000, i % 50, 100,
                                                            a + 100, 0, 3)
        for name in list(pending):
            flush(name)
    for name in list(pending):
        flush(name, True)
    for file in files.values():
        file.close()
    return sum(written.values())


def scale(scratch, rows, seconds, share):
    scratch.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='scale.', dir=scratch) as work:
        folder = Path(work).resolve()
        count = generate(folder, rows, seconds, share)
        size = sum(p.stat().st_size for p in folder.glob('*.rnp'))
        before = time.monotonic()
        with (folder/'report.json').open('wb') as out:
            run = subprocess.run(['/usr/bin/time', '-l', sys.executable, '-B', LAB/'Scripts/native_profile.py',
                                  'report', folder, '--seconds', str(seconds)],
                                 stdout=out, stderr=subprocess.PIPE, text=True, check=True)
        elapsed = time.monotonic() - before
        # The footprint counts compressed pages, which the resident size leaves out.
        memory = {name: int(re.search(rf'(\d+)\s+{name}', run.stderr)[1])/2**30
                  for name in ('maximum resident set size', 'peak memory footprint')}
        doc = json.loads((folder/'report.json').read_text())
        print(f'{count} rows, {size/2**30:.2f} GiB, {seconds} s, per-buffer share {share:.0%}: '
              f"{elapsed:.1f} s, peak RSS {memory['maximum resident set size']:.2f} GiB, "
              f"footprint {memory['peak memory footprint']:.2f} GiB, "
              f"buffers {len(doc['buffer_profile'].get('buffers', []))}, "
              f"analyzed_s {doc['buffer_profile'].get('analyzed_s')}, "
              f"fps {doc['summary']['average_fps']}, requests {doc['summary']['requests']}")


if __name__ == '__main__':
    parser = argparse.ArgumentParser(add_help=False)
    parser.add_argument('--scale', type=Path)
    parser.add_argument('--rows', type=int, default=20_000_000)
    parser.add_argument('--seconds', type=int, default=300)
    parser.add_argument('--detail', type=float, default=.95)
    args, rest = parser.parse_known_args()
    if args.scale:
        scale(args.scale, args.rows, args.seconds, args.detail)
    else:
        unittest.main(argv=sys.argv[:1] + rest)
