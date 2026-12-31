#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Synthetic rows for Scripts/gpu_encoders.py."""
from pathlib import Path
import sys
import tempfile
import unittest

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parents[2]/'Scripts'))
import gpu_encoders
import native_profile

MS = 1_000_000
T = 1_000_000_000


def row(kind, start, end, a=0, b=0, c=0, d=0):
    return native_profile.ROW.pack(kind, start, end, a, b, c, d, 0)


def work(kind, draws=0, dispatches=0):
    return kind | draws << 24 | dispatches << 44


def part(serial, index, start, end, packed, pipeline, gpu=True):
    key = serial << 16 | index
    rows = row(46, start-MS, end+MS, key, end-start, packed, pipeline)
    return rows + (row(48, start, end, key) if gpu else b'')


class Encoders(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.run_dir = Path(self.temp.name)
        self.raw = self.run_dir/'raw'
        self.raw.mkdir()

    def tearDown(self):
        self.temp.cleanup()

    def write(self, name, data):
        (self.raw/name).write_bytes(data)

    def test_a_cut_trace_is_read_only_for_a_renderer_inside_the_game(self):
        self.write('host-1.rnp', row(1, T, T))
        self.write('renderer-7.rnp', part(1, 0, T, T+MS, work(1, dispatches=1), 5))
        self.write('renderer-7.rnp-incomplete', b'')
        with self.assertRaisesRegex(ValueError, 'incomplete renderer trace'):
            gpu_encoders.load(self.run_dir)
        for route, readable in (('separate', False), ('in-process', True)):
            (self.run_dir/'run.json').write_text('{"route": "%s"}' % route)
            if readable:
                self.assertEqual(len(gpu_encoders.load(self.run_dir)[0]), 1)
            else:
                with self.assertRaises(ValueError):
                    gpu_encoders.load(self.run_dir)

    def test_classes_timeline_and_rotation(self):
        self.write('host-1.rnp', row(1, T, T)+row(1, T+20*MS, T+20*MS))
        self.write('renderer-7.rnp',
                   row(47, T, T, 5, 0xabc, 0, 1) + row(47, T, T, 6, 0xdef, 0, 2) +
                   part(1, 0, T, T+2*MS, work(1, dispatches=5), 5) +
                   # Starts inside the one before it: 1 ms overlap.
                   part(1, 1, T+MS, T+4*MS, work(2, draws=1), 6))
        # The next segment holds a part 3 ms later, one without row 48 and a torn row.
        self.write('renderer-7.1.rnp',
                   part(2, 0, T+7*MS, T+8*MS, work(1, dispatches=4), 5) +
                   part(2, 1, T+8*MS, T+9*MS, work(3), 0, gpu=False) + b'torn')
        self.write('pipelines-7.txt', b'compute\t5\t0abc\tblur\tmax_threads=1\nthreadgroup\t5\t8x8x1\n'
                   b'threadgroup\t5\t4x4x1\nrender\t6\t0def\tvs+fs\tcolor=[]\nthreadgroup\t')
        parts, frames, labels = gpu_encoders.load(self.run_dir)
        result = gpu_encoders.summarize(parts, frames, labels)
        self.assertEqual((result['frames'], result['parts'], result['untimed']), (2, 4, 1))
        classes = dict(result['classes'])
        self.assertEqual(classes['compute', 'blur [8x8x1 4x4x1]', '4-7'], [2, 3*MS, 3*MS])
        self.assertEqual(classes['render', 'vs+fs', '1'], [1, 3*MS, 2*MS])
        self.assertEqual(classes['blit', '-', '-'], [1, MS, MS])
        line = result['timeline']
        self.assertEqual((line['span'], line['busy'], line['overlap']), (8*MS, 5*MS, MS))
        self.assertEqual(line['gaps'][3], [1, 3*MS])
        self.assertIn('2 frames', gpu_encoders.text(result, 1))
        self.assertIn('2 more classes', gpu_encoders.text(result, 1))

    def test_whole_submissions_window_and_frames(self):
        # The normal profile has row 48 only, and a serial repeats across sessions.
        self.write('renderer-7.rnp', row(48, T, T+MS, 1 << 16) + row(48, T+2000*MS, T+2002*MS, 1 << 16))
        parts, frames, labels = gpu_encoders.load(self.raw)
        with self.assertRaises(ValueError):
            gpu_encoders.summarize(parts, frames, labels)
        result = gpu_encoders.summarize(parts, frames, labels, 1, 3, given_frames=4)
        self.assertEqual(result['classes'], [(('submission', '-', '-'), [1, 2*MS, 2*MS])])
        self.assertEqual(result['timeline']['span'], 2*MS)

    def test_missing_rows(self):
        self.write('renderer-7.rnp', row(46, T, T+MS, 1 << 16, MS, work(1, dispatches=1), 9))
        result = gpu_encoders.summarize(*gpu_encoders.load(self.raw), given_frames=1)
        self.assertEqual(result['classes'], [(('compute', '#9', '1'), [1, MS, MS])])
        self.assertIn('No row 48', gpu_encoders.text(result, 5))
        (self.raw/'renderer-7.rnp').write_bytes(b'')
        self.assertEqual(gpu_encoders.summarize(*gpu_encoders.load(self.raw), given_frames=1)['parts'], 0)


if __name__ == '__main__':
    unittest.main()
