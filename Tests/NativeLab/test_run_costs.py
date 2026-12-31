# SPDX-License-Identifier: GPL-3.0-only
"""Costs per frame and the comparison of two runs, on synthetic files with known sums."""
import contextlib
import io
import json
import os
from pathlib import Path
import struct
import sys
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
sys.path[:0] = [str(HERE), str(HERE/'Scripts' if (HERE/'Scripts').exists() else HERE.parents[1]/'Scripts')]
import run_costs

os.umask(0o077)
S = 1_000_000_000
MS = 1_000_000
FIRST, FRAMES = 100*S, 100
TITLE, RENDERER, OWNER = 50, 60, 70


def row(kind, start, length, a=0, b=0, c=0, d=0, thread=1):
    return struct.pack('<8Q', kind, start, start+length, a, b, c, d, thread)


def make(root, in_process, **changes):
    """100 frames in 2 s, from 1 s after the first picture. What lies outside must not count."""
    root.mkdir()
    for sub in ('raw', 'processes'):
        (root/sub).mkdir()
    guest = TITLE
    begin = FIRST+S
    traces = {f'metal-{guest}': b'', f'transport-{guest}': b'', f'drawable-{guest}': b'', f'renderer-{guest if in_process else RENDERER}': b'', 'host-9': b''}
    for i in range(-20, FRAMES+20):
        t = begin+i*20*MS
        traces[f'metal-{guest}'] += row(18, t, 2*MS, thread=501)+row(15, t+2*MS, MS, 40, 2048, i+21, 1, thread=501)
        if in_process:
            traces[f'metal-{guest}'] += row(96, t, 3*MS, MS, MS//2, 0, 0, thread=501)
        traces[f'transport-{guest}'] += row(20, t, MS, 12, 4096, 2, 0)+row(20, t, MS, 3, 0, 1, 0)
        traces[f'drawable-{guest}'] += row(6, t, 5*MS, i+21, t+3*MS)
        render = next(name for name in traces if name.startswith('renderer'))
        traces[render] += row(30, t, 4*MS, 40)+row(31, t+4*MS, MS)+row(52, t, 0, 2, 8192)+row(64, t, 6*MS, 12)
        if in_process:
            traces[render] += row(94, t, 9*MS, i+21, MS, 4*MS, 4096)+row(95, t, 0, 100, 200, 1024, 2*MS)
        traces['host-9'] += row(1, t, MS, i+21, 10240)
    for name, data in traces.items():
        (root/f'raw/{name}.rnp').write_bytes(data)
    (root/'run.json').write_text(json.dumps(dict(
        mode='benchmark', card='1002:687f', pcie=False, route='in-process' if in_process else 'separate', markers=['submit-clock'],
        environment=dict(READY_ENGINE_ENV='READY_NATIVE_PROFILE_DETAIL=0;READY_NATIVE_TWIN='+changes.get('twin', '1'),
                         **({'READY_NATIVE_IN_PROCESS': '1'} if in_process else {})))))
    (root/'timer.log').write_text(f'game {guest} host 8 ready 9 start 1\nfirst {FIRST} delay 1.0\n')
    data = dict(averageFps=50.0+in_process, minFps=1, maxFps=2, time=2.0, frameNumber=FRAMES, gpuName='x', renderWidth=changes.get('width', 1920), presetName='Low')
    (root/'summary.json').write_text(json.dumps(dict(Data=data)))
    (root/'frames.csv').write_text('n,ms\n'+''.join(f'{i},20\n' for i in range(FRAMES)))
    summary = dict(duration_s=2.0, longest_pause_ms=21, renderer_errors=0)
    (root/'benchmark.json').write_text(json.dumps(dict(offset_s=1.0, summary=summary, sensors=dict(busy_pct=dict(mean=90.0)))))
    roles = [(TITLE, 'title'), (OWNER, 'service'), (9, 'launcher')]+([] if in_process else [(RENDERER, 'renderer')])
    (root/'processes/processes.csv').write_text('pid,parent,started_us,first_ns,last_ns,samples,role,path\n'+''.join(f'{p},1,1,1,2,9,{r},"/x"\n' for p, r in roles))
    lines = ['time_ns,pid,thread,user_ns,system_ns,name']
    render_pid = TITLE if in_process else RENDERER
    for i in range(9):     # One look every half second, from the first picture. Use grows evenly.
        t = FIRST+i*S//2
        for pid, thread, per_second, name in ((TITLE, 0, 900+200*in_process, ''), (TITLE, 501, 500, 'main'), (TITLE, 502, 100, 'jobs'), (OWNER, 0, 50, ''),
                                              (render_pid, 601, 200, 'ready-native-local' if in_process else 'ready-intake'), (render_pid, 602, 40, '[vkrt] Analysis'),
                                              *([] if in_process else [(RENDERER, 0, 260, '')])):
            lines.append(f'{t},{pid},{thread},{per_second*MS*i//2},0,{name}')
    # A thread that came inside the interval, and one that was over before it.
    lines += [f'{FIRST+2*S},{TITLE},700,{20*MS},0,short', f'{FIRST},{TITLE},701,{999*MS},0,before']
    (root/'processes/cpu.csv').write_text('\n'.join(lines)+'\n')
    if in_process:
        (root/'drivers.json').write_text(json.dumps(dict(libraries=1, translated=0, prepare_ms=20.0, translation_s=3.0,
                                                         modules=[dict(patched=8965, thread_pointers=12, sequences_bytes=2048)])))
    return root


class Costs(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name).resolve()

    def test_sums_are_those_of_the_interval(self):
        c = run_costs.costs(make(self.root/'a', True))
        cpu = c['measured']['cpu_ms']
        self.assertAlmostEqual(cpu['title_process'], 22, places=2)          # 1100 ms a second, 50 frames a second
        self.assertAlmostEqual(cpu['title.render_thread'], 4, places=2)
        self.assertAlmostEqual(cpu['title.driver_threads'], .8, places=2)
        self.assertAlmostEqual(cpu['title.threads_that_commit'], 10, places=2)
        self.assertAlmostEqual(cpu['title.other_threads'], 2.2, places=2)     # jobs, and the short thread whole
        self.assertAlmostEqual(cpu['title_renderer_and_owner'], 23, places=2)
        self.assertNotIn('renderer_process', cpu)
        m = c['measured']
        self.assertAlmostEqual(m['frontend_commit_cpu_ms'], 1.5, places=3)
        self.assertAlmostEqual(m['render_thread_submission_cpu_ms'], 4, places=3)
        self.assertAlmostEqual(m['waits']['drawable.acquire']['ms'], 3, places=3)    # Until the reply, not until the return.
        self.assertAlmostEqual(m['waits']['title.room_in_queue']['ms'], 2, places=3)
        self.assertAlmostEqual(m['transfers']['early_copies_kib'], 8, places=2)
        self.assertAlmostEqual(m['transfers']['lent_to_renderer_kib'], 1, places=2)
        self.assertAlmostEqual(m['transfers']['pictures_received_kib'], 10, places=2)
        self.assertNotIn('requests_over_the_wire_kib', m['transfers'])
        self.assertEqual((m['counts']['submissions'], m['counts']['requests'], m['counts']['requests_waited_for']), (1, 2, 1))
        self.assertEqual(c['translation']['instructions_replaced'], 8965)
        self.assertAlmostEqual(c['estimated']['driver_submit_ms'], 1, places=3)
        self.assertNotIn('driver_submit_ms', c['measured'])

    def test_another_ready_is_not_the_launcher_of_the_run(self):
        """The benchmark may run beside the idle window of another copy of Ready."""
        run = make(self.root/'a', True)
        with (run/'processes/processes.csv').open('a') as file:
            file.write('11,1,1,1,2,9,launcher,"/x"\n')
        with (run/'processes/cpu.csv').open('a') as file:
            for pid, per_second in ((9, 30), (11, 700)):
                file.writelines(f'{FIRST+i*S//2},{pid},0,{per_second*MS*i//2},0,\n' for i in range(9))
        self.assertAlmostEqual(run_costs.costs(run)['measured']['cpu_ms']['launcher_process'], .6, places=2)

    def test_a_run_that_lost_rows_is_not_compared(self):
        a, b = make(self.root/'a', False), make(self.root/'b', True)
        document = json.loads((b/'benchmark.json').read_text())
        document['streams'] = dict(metal=dict(truncated=False), renderer=dict(truncated=True))
        (b/'benchmark.json').write_text(json.dumps(document))
        with self.assertRaisesRegex(RuntimeError, 'b lost rows of its renderer trace'):
            run_costs.compare(a, b)

    def test_a_separate_run_and_an_old_one_say_what_they_lack(self):
        run = make(self.root/'a', False)
        c = run_costs.costs(run)
        self.assertAlmostEqual(c['measured']['cpu_ms']['renderer_process'], 5.2, places=2)
        self.assertAlmostEqual(c['measured']['cpu_ms']['renderer.render_thread'], 4, places=2)
        self.assertAlmostEqual(c['measured']['transfers']['requests_over_the_wire_kib'], 4, places=2)
        self.assertNotIn('frontend_commit_cpu_ms', c['measured'])
        (run/'processes/processes.csv').unlink()
        c = run_costs.costs(run)
        self.assertNotIn('cpu_ms', c['measured'])
        self.assertTrue(any('before the watch' in line for line in c['not_visible']))

    def test_comparison_shows_both_routes_and_keeps_estimates_apart(self):
        a, b = make(self.root/'a', False), make(self.root/'b', True)
        with contextlib.redirect_stdout(io.StringIO()) as text:
            run_costs.compare(a, b)
        text = text.getvalue()
        line = next(x for x in text.splitlines() if x.startswith('frames per second'))
        self.assertEqual(line.split()[3:6], ['fps', '50.000', '51.000'])
        self.assertLess(text.index('cpu title renderer and owner'), text.index('Estimated from wall-clock spans'))
        self.assertGreater(text.index('driver, span of the submit calls'), text.index('Estimated from wall-clock spans'))
        self.assertIn('-', next(x for x in text.splitlines() if x.startswith('requests over the wire')))

    def test_different_settings_are_refused_and_named(self):
        a = make(self.root/'a', False)
        for i, (change, reason) in enumerate((({'width': 2560}, 'game renderWidth: 1920 and 2560'), ({'twin': '0'}, 'option READY_NATIVE_TWIN: 1 and 0'))):
            with self.subTest(reason), self.assertRaisesRegex(RuntimeError, reason):
                run_costs.compare(a, make(self.root/str(i), True, **change))
        other = make(self.root/'b', True)
        document = json.loads((other/'run.json').read_text())
        for key, value, reason in (('card', '10de:1e07', 'card: 1002:687f and 10de:1e07'), ('markers', [], r"diagnostics: \['submit-clock'\] and \[\]"),
                                   ('mode', 'video', 'not a finished benchmark')):
            (other/'run.json').write_text(json.dumps(dict(document, **{key: value})))
            with self.subTest(reason), self.assertRaisesRegex(RuntimeError, reason):
                run_costs.compare(a, other)


if __name__ == '__main__':
    unittest.main()
