#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Check every outcome of Timer.c against simulated processes. No GPU, no Ready.

--real-time also runs the production Build/timer (about 100 s).
"""
import os
from pathlib import Path
import re
import shutil
import signal
import struct
import subprocess as sp
import sys
import tempfile
import threading
import time

ROOT = Path(__file__).resolve().parent
TOLERANCE = .005
os.umask(0o077)


def check(ok, message):
    if not ok:
        raise AssertionError(message)


def valid(r):
    return r[0] == 1 and r[1] > 0 and r[2] >= r[1] and r[4] >= 8 and r[1] <= r[5] <= r[2]


class Run:
    def __init__(self, sim, timer, full=False, hook=None, limit=20, **settings):
        traces = Path(tempfile.mkdtemp(prefix='traces-', dir=sim['dir']))
        env = dict(os.environ, SIM_HOST=str(sim['host']), SIM_GAME=str(sim['game']),
                   SIM_TRACES=str(traces), **{'SIM_' + k.upper(): str(v) for k, v in settings.items()})
        command = [timer, sim['game'], sim['engine'], traces, sim['host']] + (['--full'] if full else [])
        guard = sp.Popen(command, stdout=sp.PIPE, text=True)
        engine = None
        watchdog = threading.Timer(limit, guard.kill)
        watchdog.start()
        try:
            check(guard.stdout.readline() == 'armed\n', 'timer did not arm')
            engine = sp.Popen([sim['engine']], env=env, start_new_session=True)
            before = hook(guard) if hook else ''
            self.out = before + guard.stdout.read()
            self.code = guard.wait()
            self.outlived = engine.poll() is None
            engine.wait(timeout=10)
            try:
                os.killpg(engine.pid, 0)
                raise AssertionError('a simulated process is still alive')
            except ProcessLookupError:
                pass
        finally:
            watchdog.cancel()
            guard.kill()
            guard.wait()
            if engine:
                try:
                    os.killpg(engine.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
                engine.wait()
        data = b''.join(p.read_bytes() for p in traces.glob('host-*.rnp'))
        self.rows = list(struct.iter_unpack('<8Q', data[:len(data) // 64 * 64]))
        self.valid = [r[1] for r in self.rows if valid(r)]

    def expect(self, code, *present, absent=()):
        check(self.code == code, f'status {self.code}, expected {code}\n{self.out}')
        for word in present:
            check(re.search('^' + word, self.out, re.M), f'missing "{word}"\n{self.out}')
        for word in absent:
            check(not re.search('^' + word, self.out, re.M), f'unexpected "{word}"\n{self.out}')
        return self

    def value(self, pattern):
        return float(re.search(pattern, self.out, re.M)[1])

    def stop(self):
        return int(re.search(r'^stop clock (\d+)', self.out, re.M)[1])


def prepare(folder):
    binary = folder / 'simulation'
    sp.run(['/usr/bin/make', '-s', 'Build/timer', 'Build/timer-sim'], cwd=ROOT, check=True)
    shutil.copy2(ROOT / 'Build/timer-sim', binary)
    sim = {'dir': folder,
           'engine': folder / 'Ready.app/Contents/MacOS/ReadyEngine',
           'host': folder / 'ReadySessionHost',
           'game': folder / 'macOS/Cyberpunk2077.app/Contents/MacOS/Cyberpunk2077'}
    for path in (sim['engine'], sim['host'], sim['game']):
        path.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(binary, path)
        sp.run(['/usr/bin/codesign', '--force', '--sign', '-', path], check=True, capture_output=True)
    return sim


def variant(folder, name, **seconds):
    out = folder / name
    sp.run(['/usr/bin/clang', '-arch', 'arm64', '-O2', '-Wall', '-Wextra', '-Werror',
            *[f'-D{k}_NS={int(v * 1e9)}ull' for k, v in seconds.items()], ROOT / 'Timer.c', '-o', out],
           check=True)
    sp.run([out, '--test'], check=True, capture_output=True)
    return out


def complete(run, window, rows):
    run.expect(0, 'game', 'first', 'stop clock', 'closed', absent=('incomplete', 'stalled'))
    first = run.valid[0]
    after = (run.stop() - first) / 1e9
    check(window <= after <= window + TOLERANCE, f'stopped {after:.6f} s after the first frame')
    early = run.rows[:next(i for i, r in enumerate(run.rows) if valid(r))]
    check(len(early) == 6 and {r[0] for r in early} == {1, 2} and all(r[1] < first for r in early),
          'ignored rows are not ahead of the window')
    check(int(re.search(r'^first (\d+)', run.out, re.M)[1]) == first, 'wrong first row')
    inside = sum(first <= t <= first + window * 1e9 for t in run.valid)
    check(inside >= rows, f'only {inside} rows inside the window')
    print(f'complete: status 0, stop {after:.6f} s after first row '
          f'(+{(after - window) * 1000:.3f} ms), {inside} rows in the window')


def fast(sim):
    folder = sim['dir']
    short = variant(folder, 'timer-short', WINDOW=.6, SAFETY=3)
    tight = variant(folder, 'timer-tight', WINDOW=.6, SAFETY=1.5)
    stall = variant(folder, 'timer-stall', WINDOW=.6, SAFETY=1, STALL=1)

    complete(Run(sim, short, delay_ms=300, rate=200), .6, 115)

    run = Run(sim, tight, delay_ms=1200).expect(72, 'first', 'stop clock', 'closed', 'incomplete window')
    after = run.value(r'after_start ([\d.]+)')
    covered = run.value(r'^incomplete window (\d+\.\d{6})$')
    check(1.5 <= after <= 1.5 + TOLERANCE and 0 < covered < .6, run.out)
    print(f'safety cut: status 72, stop {after:.6f} s after start, window {covered:.6f} s')

    run = Run(sim, tight, delay_ms=200, valid_ms=0).expect(71, 'stop clock', 'closed', absent=('first',))
    check(len(run.rows) == 6, 'expected only ignored rows')
    print(f"no frame: status 71, stop {run.value(r'after_start ([0-9.]+)'):.6f} s after start")

    run = Run(sim, short, delay_ms=200, life_ms=600).expect(2, 'first', 'covered window', absent=('stop',))
    covered = run.value(r'^covered window ([\d.]+)')
    check(.3 < covered < .45, run.out)
    print(f'early exit: status 2, window covered {covered:.6f} s')

    Run(sim, short, valid_ms=0, life_ms=400).expect(2, 'guest already closed',
                                                    absent=('first', 'covered', 'stop'))
    print('early exit without frame: status 2')

    # The timer is suspended while the frames arrive and the game closes.
    def asleep(guard):
        line = guard.stdout.readline()
        guard.send_signal(signal.SIGSTOP)
        time.sleep(1.2)
        guard.send_signal(signal.SIGCONT)
        return line

    for full, code, last in ((False, 2, 'covered window'), (True, 0, 'finished')):
        Run(sim, short, full, asleep, delay_ms=200, life_ms=600).expect(code, 'first', last, absent=('stop',))
        print(f"first frame found after exit{' (full)' if full else ''}: status {code}")

    run = Run(sim, stall, True, delay_ms=200, life_ms=2500, host_linger_ms=1000)
    run.expect(0, 'first', 'finished', absent=('stop', 'stalled', 'incomplete'))
    check(run.outlived, 'the timer waited for the host')
    after = run.value(r'^finished ([\d.]+) s after first frame$')
    check(2.2 < after < 2.4, run.out)
    print(f'full natural end: status 0, finished {after:.6f} s after first frame, host still running')

    run = Run(sim, stall, True, delay_ms=200, valid_ms=600).expect(73, 'first', 'stalled', 'stop clock', 'closed')
    idle = (run.stop() - run.valid[-1]) / 1e9
    check(1 <= idle <= 1.15, f'stalled after {idle:.6f} s')
    print(f'full stall: status 73, stop {idle:.6f} s after the last row')

    Run(sim, stall, True, valid_ms=0, life_ms=500).expect(71, 'guest already closed',
                                                          absent=('first', 'finished', 'stop'))
    print('full exit without frame: status 71')


def real(sim):
    timer = ROOT / 'Build/timer'
    text = sp.check_output([timer, '--test'], text=True)
    check('window 30.000000 safety 59.500000 stall 300.000000' in text, text)
    complete(Run(sim, timer, limit=80, delay_ms=3000, rate=60), 30, 1790)
    run = Run(sim, timer, limit=80, delay_ms=35000, rate=60)
    run.expect(72, 'first', 'stop clock', 'closed', 'incomplete window')
    after = run.value(r'after_start ([\d.]+)')
    covered = run.value(r'^incomplete window ([\d.]+)')
    check(59.5 <= after <= 59.5 + TOLERANCE, run.out)
    print(f'safety cut: status 72, stop {after:.6f} s after start, window {covered:.6f} s')


def main():
    check(sys.argv[1:] in ([], ['--real-time']), 'usage: test_timer.py [--real-time]')
    (ROOT / 'tmp').mkdir(exist_ok=True)
    os.environ['TMPDIR'] = str(ROOT / 'tmp') + '/'
    with tempfile.TemporaryDirectory(prefix='timer-', dir=ROOT / 'tmp') as temp:
        sim = prepare(Path(temp).resolve())
        print('fast variants', flush=True)
        fast(sim)
        if sys.argv[1:]:
            print('production Build/timer', flush=True)
            real(sim)
    print('timer: all checks passed')


if __name__ == '__main__':
    sys.stdout.reconfigure(line_buffering=True)
    main()
