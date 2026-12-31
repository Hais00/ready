# SPDX-License-Identifier: GPL-3.0-only
"""Test opt-in, live pause, partial last record and overlapping time spans."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

import native_profile

ROOT = Path(__file__).resolve().parents[1]


class NativeProfileTests(unittest.TestCase):
    def test_parallel_buffers(self):
        rows = [(44, 1, 1, 11, 42, 6, 2, 1), (44, 1, 1, 11, 91, 28, 0, 1)]
        for i, t in enumerate([100, 300, 500]):
            cap = 11 + i
            rows.append((43, t, t+100, cap, 11, 2, 1, 1))
            for bid, dt in ((42, 80), (43, 40)):
                n = 1 if bid == 42 and i == 2 else 0
                rows.extend([(40, t, t+dt, bid, 91, 65536, 0, bid),
                             (41, t, t+dt, bid, n, n*8, n, bid),
                             (42, t, t+dt, bid, cap, t+1, t+dt-1, bid)])
        p = native_profile.buffer_report(rows, 100, 700)
        self.assertEqual(p['complete_captures'], 3)
        one, two = p['buffers']
        self.assertEqual(one['id'], 42)
        self.assertEqual(one['longest_unchanged'], 2)
        self.assertEqual(one['changed_bytes'], 1)
        self.assertEqual(one['prepared_bytes'], 8)
        self.assertEqual(one['bindings'], {'compute[2]': 3, 'heap_compute': 3})
        self.assertEqual(one['last_finished'], 3)
        self.assertEqual(one['final_tail_ms'], .00012)
        self.assertEqual(two['last_finished'], 0)
        self.assertEqual(native_profile.buffer_report(rows[:-1], 300, 700)['incomplete_rows'], 1)

    def test_trace(self):
        with tempfile.TemporaryDirectory() as work:
            folder = Path(work)
            probe = folder / 'profile'
            subprocess.run(['xcrun', 'clang', '-O2', '-Werror', '-Wall', '-Wextra',
                            ROOT / 'Tests/NativeBench/ProfileTests.c', '-o', probe], check=True)
            env = dict(os.environ)
            env.pop('READY_NATIVE_PROFILE_DIR', None)
            subprocess.run([probe], env=env, check=True)
            self.assertFalse(list(folder.glob('*.rnp')))
            env['READY_NATIVE_PROFILE_DIR'] = str(folder)
            subprocess.run([probe], env=env, check=True)
            data = native_profile.report(folder, 1.0)
            s = data['summary']
            self.assertEqual(len(data['seconds']), 1)
            self.assertEqual(s['received'], 2)
            self.assertEqual(s['packet_bytes'], 12288)
            self.assertEqual(s['changed_buffers'], 3)
            self.assertEqual(s['visited'], 55)
            self.assertEqual(s['posted'], 1)
            self.assertEqual(s['events']['capture']['union_ms'], .075)
            self.assertEqual(s['events']['capture']['sum_ms'], .1)
            trace, = folder.glob('*.rnp')
            with trace.open('ab') as out:
                out.write(b'partial')
            self.assertEqual(native_profile.report(folder, 1.0), data)
            folder.chmod(0o755)
            with self.assertRaises(ValueError):
                native_profile.report(folder)
            folder.chmod(0o700)


if __name__ == '__main__':
    unittest.main()
