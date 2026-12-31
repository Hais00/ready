# SPDX-License-Identifier: GPL-3.0-only
"""Processes.c against programs of this test that only have the names of the real ones."""
import csv
import os
from pathlib import Path
import shutil
import signal
import subprocess as sp
import sys
import tempfile
import time
import unittest

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from common import line_of

# Uses the processor for a known time in a named thread, then sleeps. A second argument starts a child.
PROGRAM = '''
#include <pthread.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
static long long want;
static unsigned long long own(void) { return clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID); }
static void *work(void *name) { pthread_setname_np(name); while (own() < want * 1000000ull) {} pause(); return 0; }
int main(int c, char **v) {
    const char *use = getenv("USE_MS");
    want = use ? atoi(use) : 0;
    if (want) { pthread_t t; pthread_create(&t, 0, work, "busy, first"); }
    puts("up"); fflush(stdout);
    pause();
}
'''


class Watch(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        folder = tempfile.TemporaryDirectory()
        cls.addClassCleanup(folder.cleanup)
        cls.top = Path(folder.name).resolve()
        (cls.top/'program.c').write_text(PROGRAM)
        sp.run(['/usr/bin/clang', '-O1', '-w', cls.top/'program.c', '-o', cls.top/'program'], check=True)
        cls.tool = cls.top/'watch'
        sp.run(['/usr/bin/clang', '-arch', 'arm64', '-std=gnu17', '-O2', '-Wall', '-Wextra', '-Werror', HERE/'Processes.c', '-o', cls.tool], check=True)

    def setUp(self):
        self.out = Path(tempfile.mkdtemp(dir=self.top))
        self.started = []

    def tearDown(self):
        for process in self.started:
            if process.poll() is None:
                process.kill()
            process.wait()
            process.stdout.close()

    def start(self, name, *arguments, use=0):
        place = self.top/name
        if not place.exists():
            place.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(self.top/'program', place)     # A hard link would answer with either name.
        process = sp.Popen([place, *arguments], stdout=sp.PIPE, env=dict(os.environ, USE_MS=str(use)))
        self.started.append(process)
        self.assertTrue(line_of(process.stdout, b'up', 5))
        return process

    def watch(self, seconds, action=lambda: None):
        watcher = sp.Popen([self.tool, self.top/'Title', self.out, '50'], stdout=sp.PIPE)
        self.started.append(watcher)
        self.assertTrue(line_of(watcher.stdout, b'watching', 5))
        action()
        time.sleep(seconds)
        watcher.send_signal(signal.SIGTERM)
        self.assertEqual(watcher.wait(timeout=5), 0)
        with (self.out/'processes.csv').open(newline='') as file:
            rows = list(csv.DictReader(file))
        with (self.out/'cpu.csv').open(newline='') as file:
            return rows, list(csv.DictReader(file))

    def test_roles_and_end(self):
        title = self.start('Title')
        service = self.start('a/ReadyGPUOwner', '--service', '/socket')
        envoy = self.start('a/ReadyGPUOwner', '--join', '/socket', 'title')
        self.start('a/ReadyGPU')
        late = []

        def later():
            time.sleep(.15)
            late.append(self.start('a/ReadyNativeGPU'))
            time.sleep(.15)
            late[0].kill()
            late[0].wait()
        rows, _ = self.watch(.2, later)
        found = {int(row['pid']): row for row in rows}
        self.assertEqual({p.pid: found[p.pid]['role'] for p in (title, service, envoy, *late)},
                         {title.pid: 'title', service.pid: 'service', envoy.pid: 'envoy', late[0].pid: 'renderer'})
        self.assertNotIn('ReadyGPU', {Path(row['path']).name for row in rows}, 'another program was taken for one of the route')
        self.assertEqual(rows[-1]['role'], 'complete')
        # The one that came and went was seen for its own time only.
        self.assertLess(int(found[late[0].pid]['last_ns']), int(found[title.pid]['last_ns']))
        self.assertEqual(int(found[title.pid]['parent']), os.getpid())

    def test_processor_time_is_the_kernels(self):
        title = self.start('Title', use=300)
        renderer = self.start('a/ReadyNativeGPU', use=100)
        time.sleep(.5)
        _, cpu = self.watch(.3)
        for process, wanted in ((title, .3), (renderer, .1)):
            mine = [row for row in cpu if int(row['pid']) == process.pid]
            threads = [row for row in mine if row['name'] == 'busy  first']
            self.assertTrue(threads, mine[:4])
            used = (int(threads[-1]['user_ns'])+int(threads[-1]['system_ns']))/1e9
            self.assertAlmostEqual(used, wanted, delta=.02)
            whole = [row for row in mine if row['thread'] == '0'][-1]
            self.assertGreaterEqual((int(whole['user_ns'])+int(whole['system_ns']))/1e9, used-.001)

    def test_it_writes_nothing_over(self):
        (self.out/'cpu.csv').touch()
        done = sp.run([self.tool, self.top/'Title', self.out], stdout=sp.DEVNULL)
        self.assertEqual(done.returncode, 73)


if __name__ == '__main__':
    unittest.main()
