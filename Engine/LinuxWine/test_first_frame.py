#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Test the synthetic guest progress diagnostic without launching a GPU owner."""
from pathlib import Path
import tempfile
import unittest

from test_titles import FirstFrameDiagnostic


class FirstFrame(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        self.watcher = FirstFrameDiagnostic(Path(work.name), seconds=60)
        self.addCleanup(self.watcher.close)

    def test_no_request_after_progress(self):
        self.watcher.observe('READY_LINUX_LAYOUT page=4096')
        self.assertIsNone(self.watcher.timer)
        for marker in ('READY_LINUX_FRAME owner=1 renderer=1 frame=1 elapsed_us=0',
                       'READY_DISPLAY_LIBRARY linux-first-frame test', 'READY_LINUX_TITLE pid=1 status=42'):
            self.watcher.observe('READY_WINE_SLOT child=accepted linux_pid=1')
            self.assertTrue(self.watcher.timer.is_alive())
            self.watcher.observe(marker)
            self.assertIsNone(self.watcher.timer)
            self.assertFalse(self.watcher.request.exists())

    def test_stalled_guest_and_next_launch(self):
        self.watcher.seconds = 0
        self.watcher.observe('READY_WINE_SLOT child=accepted linux_pid=1')
        self.watcher.timer.join()
        self.assertTrue(self.watcher.request.is_file())
        self.watcher.seconds = 60
        self.watcher.observe('READY_WINE_SLOT child=accepted linux_pid=2')
        self.assertFalse(self.watcher.request.exists())
        self.assertTrue(self.watcher.timer.is_alive())


if __name__ == '__main__':
    unittest.main()
