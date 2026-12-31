#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Offline tests for the presentation log reader."""
from pathlib import Path
import tempfile
import unittest

from compare_direct import sample


class DirectRun(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.log = Path(folder.name) / 'frames.log'
        self.lines = [
            'READY_DISPLAY_LIBRARY acquired=1234:5678 pid=22',
            'READY_WINE_SLOT child=accepted linux_pid=1',
            'READY_DISPLAY_PROBE READY_DISPLAY_LIBRARY linux-mode 1920 1080 60000',
            'READY_LINUX_KMS registered=3 extent=1920x1080 format=50 async=1',
            'READY_LINUX_KMS completed=1 overlay=0 handoff=1',
            'READY_LINUX_KMS submitted=120 overlay=0 handoff=0',
            *[f'READY_LINUX_FRAME owner=22 renderer=22 frame={i+1} elapsed_us={i*10000}' for i in range(8001)],
            'READY_LINUX_DIRECT owner=22 draws=10000 submits=10001 presents=8001 outstanding=0 failures=0',
            'READY_LINUX_MEMORY shared=12 shared_bytes=40960 staged=1 staged_bytes=20',
            'READY_LINUX_TITLE pid=22 status=137 release=0',
            'READY_LINUX_GPU openpci_released=1',
        ]

    def test_intervals(self):
        self.log.write_text('\n'.join(self.lines))
        stats = sample(self.log)
        self.assertEqual(stats['guest_status'], 137)
        self.assertEqual(stats['maps'][0]['staged_bytes'], 20)
        self.assertEqual(stats['fps'], 100)
        self.assertEqual(stats['low_1pct'], 100)
        self.assertEqual(stats['p99_ms'], 10)
        with self.assertRaises(ValueError):
            sample(self.log, immediate=True)

    def test_sampling_and_immediate(self):
        for interval in (2.4, .5):
            lines = list(self.lines)
            lines.insert(4, 'READY_LINUX_KMS vsync=off immediate=accepted')
            for index in reversed(range(5)):
                lines.insert(3100 + index * 200, f'READY_NVML t={index * interval} temp=52 power_w=98.1 util=73/20')
            self.log.write_text('\n'.join(lines))
            if interval == 2.4:
                stats = sample(self.log, immediate=True, nvml=True)
                self.assertEqual(stats['sensors']['gpu_percent']['median'], 73)
            else:
                with self.assertRaises(ValueError):
                    sample(self.log, immediate=True, nvml=True)

    def test_pipeline(self):
        lines = [*self.lines, 'READY_LINUX_KMS pipeline queued=7999 completed=7999 owner_wait_ns=33']
        lines.insert(4, 'READY_LINUX_KMS vsync=off immediate=accepted')
        self.log.write_text('\n'.join(lines))
        self.assertEqual(sample(self.log, immediate=True)['pipelines'][0]['completed'], 7999)
        for error in ('completed=7998', 'completed=0'):
            self.log.write_text('\n'.join(lines).replace('completed=7999', error))
            with self.assertRaises(ValueError):
                sample(self.log, immediate=True)

    def test_teardown(self):
        for old, new in (('presents=8001', 'presents=8000'), ('release=0', 'release=-1'),
                         ('pid=22 status=', 'pid=33 status='), ('shared_bytes=', 'incomplete=')):
            self.log.write_text('\n'.join(self.lines).replace(old, new))
            with self.assertRaises(ValueError):
                sample(self.log)
        self.log.write_text('\n'.join(self.lines[:104] + ['READY_DISPLAY_LIBRARY linux-texture overlay=1 frame=100']
                                      + self.lines[104:]))
        with self.assertRaises(ValueError):
            sample(self.log)

    def test_invalid_route(self):
        for extra in ('READY_LINUX_KMS Qt composition overlay=1',
                      'READY_LINUX_KMS vsync=on fallback=driver-rejected',
                      'READY_LINUX_VK_COST op=CmdDraw', 'READY_LINUX_KMS_TIME phase=blocking', 'READY_NVML t=20',
                      'READY_LINUX_FRAME owner=22 renderer=23 frame=1 elapsed_us=0'):
            self.log.write_text('\n'.join(self.lines[:3000] + [extra] + self.lines[3000:]))
            with self.assertRaises(ValueError):
                sample(self.log)


if __name__ == '__main__':
    unittest.main()
