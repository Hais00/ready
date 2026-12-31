#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
import unittest

from profile_report import summarize


class Profile(unittest.TestCase):
    row = ('READY_LINUX_VK_COST op=CmdDraw calls=4 elapsed_ns=100 contended=1 lock_ns=20'
           ' copies=0 bytes=0 copy_ns=0 heap_blocks=0 resolutions=1 resolve_ns=1 translations=4'
           ' translate_ns=11 driver_ns=40 owner_wait_ns=5 owner_work_ns=45\n')

    def test_multiple_states(self):
        rows = [self.row, 'READY_DISPLAY_PROBE ' + self.row,
                self.row.replace('CmdDraw', 'CmdDrawIndexed'),
                self.row.replace('CmdDraw', 'WaitForFences'), 'other line']
        summary = summarize(rows)
        self.assertEqual(summary['total']['elapsed_ns'], 400)
        self.assertEqual(summary['commands']['CmdDraw']['calls'], 8)
        self.assertEqual(summary['classes']['draw']['resolutions'], 3)
        self.assertEqual(summary['classes']['sync']['owner_work_ns'], 45)

    def test_bad_rows(self):
        for row in ['unrelated', self.row[:-5], self.row.replace('calls=4', 'calls=0')]:
            with self.assertRaises(ValueError):
                summarize([row])


if __name__ == '__main__':
    unittest.main()
