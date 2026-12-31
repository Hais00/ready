#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""ReadyGPUOwner --service and --join with real processes. No GPU, PCI or Linux kernel.

The service runs its real request code over a simulated resource manager (service_sim.c)
that gives a freed BAR window to the next buffer at once. Its clients (service_client.c)
check every byte they were lent, so a window that went back too early is found.
test_nvidia_lkl.py runs this after its own controls, and the service over the real LKL."""
from __future__ import annotations

import argparse
import os
from pathlib import Path
import signal
import subprocess
import sys
import threading
import time

from test_multiprocess import BACKEND, ENGINE, POLICY, TESTS, ROOT
SHARED = BACKEND / 'SharedLKL'
sys.path.insert(0, str(SHARED))
import build as shared

OFFLINE = POLICY + ' (deny iokit-open) (deny file-read* file-write* (subpath "/Users"))'
GRACE_MS = 1500


class Lines:
    """What a process printed, for callers that wait for one line."""
    def __init__(self, stream):
        self.lines, self.changed, self.closed, self.others = [], threading.Condition(), False, None
        threading.Thread(target=self.read, args=(stream,), daemon=True).start()

    def read(self, stream):
        for line in stream:
            with self.changed:
                self.lines.append(line.rstrip('\n'))
                self.changed.notify_all()
        with self.changed:
            self.closed = True
            self.changed.notify_all()

    def find(self, text):
        return [line for line in self.lines if text in line]

    def wait(self, text, count=1, timeout=30):
        with self.changed:
            self.changed.wait_for(lambda: len(self.find(text)) >= count or self.closed, timeout)
            found = self.find(text)
            assert len(found) >= count, f'{text!r} {len(found)} of {count} times, last lines {self.lines[-5:]} {self.others.lines[-5:] if self.others else ""}'
            return found[-1]


def field(line, name):
    return next(int(part[len(name) + 1:]) for part in line.split() if part.startswith(name + '='))


class Service:
    def __init__(self, work, owner, client, env=None, empty='SIM_LEFT files=0 objects=0 windows=0 video=0 machine=0'):
        self.work, self.owner, self.client, self.empty = work, owner, client, empty
        Service.number = getattr(Service, 'number', 0) + 1
        self.folder = work / f's{Service.number}'  # a socket's path has 104 bytes
        self.folder.mkdir(mode=0o700)
        self.socket = self.folder / 'owner'
        self.env = dict(PATH='/usr/bin:/bin', HOME=str(work), TMPDIR=str(work) + '/', READY_SHARED_QUIET='1',
                        ASAN_OPTIONS='detect_leaks=0', **(env or {}))
        self.process = subprocess.Popen(['/usr/bin/sandbox-exec', '-p', OFFLINE, owner, '--service', self.socket],
                                        cwd=work, env=self.env, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                        stderr=subprocess.PIPE, text=True)
        self.out, self.errors = Lines(self.process.stdout), Lines(self.process.stderr)
        self.out.others = self.errors
        self.out.wait('RK_SERVICE ready', timeout=60)
        self.joined = []

    def join(self, *words, role='game', program=None, owner=None, env=None, wait=False, **options):
        options.setdefault('stdin', subprocess.DEVNULL)
        command = [owner or self.owner, '--join', self.socket, role, program or self.client, *map(str, words)]
        task = subprocess.Popen(command, cwd=options.pop('cwd', self.work), env=dict(self.env, **(env or {})), stdout=subprocess.PIPE,
                                stderr=subprocess.PIPE, text=True, **options)
        task.out, task.errors = Lines(task.stdout), Lines(task.stderr)
        task.out.others = task.errors
        self.joined.append(task)
        return task.wait(timeout=60) if wait else task

    def finish(self, how='eof', code=0):
        """Ends the service with whatever still runs. Nothing may be left in the card."""
        began = time.monotonic()
        if how == 'eof':
            self.process.stdin.close()
        elif how:
            self.process.send_signal(how)
        ended = self.process.wait(timeout=90)
        self.errors.wait('', 0)
        bad = [n for n, line in enumerate(self.errors.lines) if 'Sanitizer' in line or 'runtime error' in line or 'WARNING' in line]
        assert not bad, '\n'.join(self.errors.lines[bad[0]:bad[0] + 60])
        assert ended == code, (ended, self.out.lines[-5:], self.errors.lines[-30:])
        self.out.wait(self.empty)
        if self.empty.startswith('SIM'):  # nothing grows with the number of programs
            line = self.out.wait('SIM_LEFT')
            assert field(line, 'descriptors') == 0 and field(line, 'ports') < 24, (line, len(self.joined))
        assert not self.socket.exists()
        for task in self.joined:
            task.wait(timeout=10)
        assert len(self.out.find('RK_SERVICE program=')) == len(self.out.find('RK_SERVICE ended='))
        assert not any('CLIENT_MISMATCH' in line for task in self.joined for line in task.errors.lines)
        return time.monotonic() - began


def ends(task, code, timeout=60):
    assert task.wait(timeout=timeout) == code, (task.args, task.returncode, task.out.lines[-5:], task.errors.lines[-5:])


def runs(*tasks):
    for task in tasks:
        assert task.poll() is None, (task.args, task.returncode, task.out.lines[-5:], task.errors.lines[-5:])


def gone(pid):
    try:
        os.kill(pid, 0)
        return False
    except ProcessLookupError:
        return True


def programs(start):
    """Programs that never ask for the card, and what they get from whoever asked for them."""
    s = start()
    for path in (s.folder / ('x' * 90) / 'owner', s.work.parent / 'absent/owner', '/private/tmp/owner', s.socket):
        assert subprocess.run([s.owner, '--service', path], stdin=subprocess.DEVNULL, capture_output=True).returncode == 64
    for code in (0, 1, 77, 255):
        assert s.join('plain', code, wait=True) == code
    for number in (signal.SIGTERM, signal.SIGKILL, signal.SIGUSR1):
        assert s.join('signal', int(number), wait=True) == 128 + number
    assert f'status={128 + signal.SIGKILL}' in '\n'.join(s.out.find('RK_SERVICE ended='))
    # Descriptors 0 to 2, one more by its number, the directory, the group and an argument that is not plain text.
    for named in (True, False):
        inner, outer = os.pipe()
        os.dup2(outer, 77)
        role = 'library' if named else 'recorder'
        task = s.join('fds', 77 if named else 2, 'spazio  è "qui"', role=role, cwd=s.folder, stdin=subprocess.PIPE,
                      pass_fds=(77,), env={'READY_JOIN_FDS': '77'} if named else {}, start_new_session=False, process_group=0)
        task.stdin.write('hello')
        task.stdin.close()
        ends(task, 0)
        line = task.out.wait('CLIENT_FDS')
        s.out.wait('role=' + role)
        assert f'cwd={s.folder.resolve()}' in line and f'group={task.pid}' in line and line.endswith('spazio  è "qui"')
        assert task.errors.find('CLIENT_FDS error output')
        os.close(outer)
        os.close(77)
        assert os.read(inner, 99) == (b'hello' if named else b'')
        os.close(inner)
    # Not the service's program, not inside the app, not a role, not a free descriptor.
    other = s.folder / 'copy'
    other.write_bytes(s.client.read_bytes())
    other.chmod(0o700)
    (s.folder / 'sub').mkdir()
    foreign = s.folder / 'owner-copy'
    foreign.write_bytes(s.owner.read_bytes())
    foreign.chmod(0o700)
    assert s.join('plain', 0, program='/usr/bin/true', wait=True) == 69
    assert s.join('plain', 0, program=s.work / 'absent', wait=True) == 69
    assert s.join('plain', 0, owner=foreign, wait=True) == 69
    assert s.join('plain', 0, role='owner', wait=True) == 64
    for numbers in ('3', '4', '1000', 'x', '5,5'):
        assert s.join('plain', 0, env={'READY_JOIN_FDS': numbers}, wait=True) == 64
    # In another session a group signal would not reach the program.
    ends(s.join('plain', 0, start_new_session=True), 71)
    # Signals for the proxy reach the program, whose own way out is what counts.
    task = s.join('until', 12)
    task.out.wait('CLIENT_UNTIL')
    task.send_signal(signal.SIGTERM)
    ends(task, 12)
    # ReadySessionHost signals its whole group: the program is in it, the service is not.
    for number, code in ((signal.SIGTERM, 5), (signal.SIGKILL, -signal.SIGKILL)):
        task = s.join('until', 5, process_group=0)
        pid = field(task.out.wait('CLIENT_UNTIL'), 'pid')
        os.killpg(task.pid, number)
        ends(task, code)
        s.out.wait(f'RK_SERVICE ended={pid} status={5 if code == 5 else 137}')
    s.finish()
    return 'programs'


def together(start, rounds):
    """Two that stay, many that come and go, some of them killed in the middle of their work."""
    s = start()
    library, game = s.join('work', 0, role='library'), s.join('work', 0)
    crashes = 0
    for step in range(rounds):
        short = [s.join('work', 30 + 10 * n) for n in range(3)] + [s.join('plain', 7)]
        victim = s.join('crash', 0)
        pid = field(victim.out.wait('CLIENT_READY'), 'pid')
        os.kill(pid, signal.SIGKILL)
        ends(victim, 137)
        crashes += 1
        for task in short[:-1]:
            ends(task, 0)
        ends(short[-1], 7)
        runs(library, game)
    for task in (library, game):
        task.send_signal(signal.SIGTERM)
        ends(task, 0)
        assert field(task.out.wait('CLIENT_WORK'), 'windows') > 10 * rounds
    s.finish()
    proofs = s.errors.find('RK_WINDOW_PROOF')
    halts = sorted(field(line, 'halted_us') for line in proofs if field(line, 'halted'))
    left = s.out.wait('SIM_LEFT')
    assert field(left, 'reused') > 20 * rounds and len(proofs) >= rounds // 2, (left, proofs)
    return (f'together rounds={rounds} killed={crashes} proofs={len(proofs)} freed={sum(field(p, "freed") for p in proofs)} '
            f'reused={field(left, "reused")} halt_us_median={halts[len(halts) // 2]} halt_us_max={halts[-1]}')


def views_left(start):
    """A view that outlives its client, or its memory, keeps every window from being used again."""
    s = start()
    worker = s.join('work', 0, role='library')
    dead = s.join('fork', 0)
    other = field(dead.out.wait('CLIENT_FORK'), 'pid')
    ends(dead, 137)
    time.sleep(1)
    before = len(s.errors.find('RK_WINDOW_PROOF'))
    ends(s.join('work', 50), 0)  # a new client gets in and works meanwhile
    assert len(s.errors.find('RK_WINDOW_PROOF')) == before, 'proved with a view in an unknown process'
    os.kill(other, signal.SIGKILL)
    s.errors.wait('RK_WINDOW_PROOF', before + 1)
    # A live client that keeps the view of memory it gave back: only that window waits.
    keeper = s.join('keep', 0)
    keeper.out.wait('CLIENT_KEEP')
    for _ in range(6):
        ends(s.join('work', 60), 0)
    line = s.errors.wait('RK_WINDOW_PROOF', before + 3)
    assert field(line, 'waiting') >= 1 and field(line, 'halted') >= 1
    runs(worker, keeper)
    spent = s.finish()
    # With every client gone and views left in a process nobody knows, others still get in. The card stays.
    s = start()
    dead = s.join('fork', 0)
    other = field(dead.out.wait('CLIENT_FORK'), 'pid')
    ends(dead, 137)
    for _ in range(2):
        ends(s.join('work', 40), 0)
    s.process.stdin.close()
    s.out.wait('RK_SERVICE retained=1')
    assert s.process.poll() is None and not s.out.find('SIM_LEFT')
    os.kill(other, signal.SIGKILL)
    s.finish(how=None)
    return f'views_left shutdown_s={spent:.1f}'


def badly_behaved(start):
    """One that hangs, one that never asks for the card, one that asks and does not go on."""
    s = start()
    worker = s.join('work', 0)
    hung, stalled, silent = s.join('hang', 0), s.join('stall', 0), s.join('silent', 0)
    hung_pid = field(hung.out.wait('CLIENT_READY'), 'pid')
    stalled_pid = field(stalled.out.wait('CLIENT_STALL'), 'pid')
    silent.out.wait('CLIENT_SILENT')
    began = time.monotonic()
    for _ in range(5):
        ends(s.join('work', 20), 0)
    spent = time.monotonic() - began
    assert spent < 10, spent
    # TERM does nothing to them. Without their proxy the service ends them.
    hung.kill()
    stalled.kill()
    s.out.wait(f'RK_SERVICE ended={hung_pid} status=137')
    s.out.wait(f'RK_SERVICE ended={stalled_pid} status=137')
    assert gone(hung_pid) and gone(stalled_pid)
    runs(worker)
    silent.send_signal(signal.SIGTERM)
    ends(silent, 0)
    # Ready quits with programs still there, one of them deaf.
    last = s.join('hang', 0)
    last.out.wait('CLIENT_READY')
    spent = s.finish()
    ends(last, 137)
    ends(worker, 0)
    assert GRACE_MS / 1000 <= spent < 20
    return f'badly_behaved shutdown_s={spent:.1f}'


def at_once(start):
    """Joins that arrive together, and the end while they arrive."""
    s = start()
    for _ in range(12):
        for task in [s.join('work', 15) for _ in range(8)]:
            ends(task, 0)
    late = [s.join('work', 0) for _ in range(8)]
    time.sleep(0.05)
    s.finish(signal.SIGTERM)
    codes = sorted({task.returncode for task in late})
    assert set(codes) <= {0, 9, 69, 70, 143}, codes
    return f'at_once late_codes={codes}'


def family(start, rounds):
    """Descendants that the owner never started: children, grandchildren, an orphan, one killed, and two strangers.
    The second has no right of this service at all, so it does not even knock."""
    s = start()
    library, kin = s.join('work', 0, role='library'), s.join('family', rounds, role='family')
    door = kin.out.wait('CLIENT_FAMILY').partition('door=')[2]
    orphan = kin.out.wait('CLIENT_ORPHAN')
    assert field(orphan, 'parent') == 1
    assert s.join('stranger', 0, door, wait=True) == 0
    assert subprocess.run([s.client, 'stranger', '0', door], env=dict(s.env, READY_SHARED_OWNER=str(s.owner)),
                          stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode == 0
    ends(kin, 0)
    pid = field(orphan, 'pid')
    s.out.wait(f'RK_SERVICE left={pid}')  # nothing of a family draws after its program
    assert gone(pid) and len(kin.out.find('CLIENT_KIN')) == 3 * rounds
    runs(library)
    s.finish()
    members, left = s.out.find('RK_SERVICE member='), s.out.find('RK_SERVICE left=')
    assert len(members) == len(left) == 1 + 5 * rounds, (len(members), len(left))
    assert len(s.errors.find('RK_SERVICE_REFUSED')) == 1 + rounds, s.errors.find('RK_SERVICE_REFUSED')
    proofs = s.errors.find('RK_WINDOW_PROOF')
    assert any(field(line, 'halted') > 1 for line in proofs), proofs
    return f'family members={len(members)} proofs={len(proofs)}'


def service_dies(start):
    s = start()
    worker, stalled = s.join('work', 0), s.join('stall', 0)
    worker.out.lines, _ = [], stalled.out.wait('CLIENT_STALL')
    pid = field(stalled.out.find('CLIENT_STALL')[0], 'pid')
    began = time.monotonic()
    service = int(subprocess.check_output(['/bin/ps', '-o', 'ppid=', '-p', str(pid)], text=True))
    os.kill(service, signal.SIGKILL)
    ends(worker, 70, 5)
    ends(stalled, 70, 5)
    assert worker.errors.find('RK_JOIN service_lost') and time.monotonic() - began < 5
    os.kill(pid, signal.SIGKILL)
    s.process.wait(timeout=10)
    assert s.join('plain', 0, wait=True) == 69
    return 'service_dies'


def resources(start):
    """Windows that RM does not take back one by one, the budget, and a full service."""
    s = start(env={'SIM_UNMAP_FAILURES': '3'})
    ends(s.join('work', 400), 0)
    memory = s.join('memory', 40)
    memory.out.wait('CLIENT_MEMORY')
    s.out.wait('RK_SERVICE_DMA charged=41943040', timeout=15)
    s.out.wait('RK_SERVICE_DMA program=')
    assert any('bytes=41943040 peak=41943040' in line for line in s.out.find('RK_SERVICE_DMA program='))
    memory.send_signal(signal.SIGTERM)
    ends(memory, 0)
    many = [s.join('until', 0) for _ in range(16)]
    for task in many:
        task.out.wait('CLIENT_UNTIL')
    assert s.join('plain', 0, wait=True) == 69
    for task in many:
        task.send_signal(signal.SIGTERM)
        ends(task, 0)
    assert s.join('plain', 0, wait=True) == 0
    s.finish()
    return 'resources'


def over_lkl(work, owner, client, icd, rounds=4):
    """The same service over the real Linux kernel, without a card, and the real driver's discovery in each client."""
    s = Service(work, owner, client, empty='RK_SERVICE_OFFLINE status=0')
    began = time.monotonic()
    discovery = lambda: s.join('control', icd)
    for step in range(rounds):
        tasks = [discovery() for _ in range(4)]
        victims = [discovery() for _ in range(2)]
        for n, task in enumerate(victims):
            s.out.wait('RK_SERVICE program=', 6 * step + 5 + n)
            time.sleep(0.02 * (step + n))
            task.kill()  # the proxy: the service ends the program
        for task in tasks:
            ends(task, 0)
    running = [discovery() for _ in range(3)]
    s.out.wait('RK_SERVICE program=', 6 * rounds + 3)
    s.finish()
    whole = s.errors.find('RK_SERVICE_PROGRAM')
    assert len(whole) >= 4 * rounds and all('whole=1' in line for line in whole)
    print('ok service over LKL', f'programs={6 * rounds + len(running)} sessions={len(whole)} ({time.monotonic() - began:.1f} s)', flush=True)


def flags(out, uapi):
    return ['-g', '-std=gnu11', '-O2', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', *(f'-I{p}' for p in (
        BACKEND / 'src', BACKEND / 'openpci', ROOT / 'Sources/ReadyTelemetry/include')), *shared.control_flags(out, uapi),
        '-DLKL_HOST_CONFIG_POSIX', '-DLKL_USER_PAGE_SIZE=65536', '-fblocks', f'-DRK_GRACE_MS={GRACE_MS}']


def compile_service(work, out, uapi, *sanitizer):
    work.mkdir(mode=0o700)
    subprocess.run(['clang', *flags(out, uapi), *sanitizer, TESTS / 'service_sim.c', SHARED / 'Control.c', SHARED / 'Scanout.c', SHARED / 'Pages.c',
                    *shared.SERVICE, '-o', work / 'owner'], check=True)
    subprocess.run(['clang', *flags(out, uapi), TESTS / 'service_client.c', SHARED / 'Peer.c', SHARED / 'RangeGrant.c',
                    '-o', work / 'client'], check=True)
    return work / 'owner', work / 'client'


def ring(work, out, uapi):
    """The channel of requests while one side is held up in the middle of a post."""
    for name, sanitizer in (('plain', ()), ('thread', ('-fsanitize=thread',))):
        program = work / f'ring-{name}'
        subprocess.run(['clang', *flags(out, uapi), *sanitizer, TESTS / 'ring_test.c', '-o', program], check=True)
        print('ok service', name, subprocess.run([program], check=True, capture_output=True, text=True, timeout=60).stdout.strip(), flush=True)


def run(work, out, uapi, rounds=12, only=None):
    """In `work`, a private directory outside /Users."""
    if not only or 'ring' in only:
        ring(work, out, uapi)
    tests = dict(programs=programs, together=lambda start: together(start, rounds), views_left=views_left,
                 badly_behaved=badly_behaved, at_once=at_once, family=lambda start: family(start, 3), service_dies=service_dies, resources=resources)
    for name, sanitizer in (('plain', ()), ('address', ('-fsanitize=address,undefined', '-fno-sanitize-recover=undefined')),
                            ('thread', ('-fsanitize=thread',))):
        folder = work / f'service-{name}'
        owner, client = compile_service(folder, out, uapi, *sanitizer)
        for test, body in tests.items():
            if only and test not in only:
                continue
            began = time.monotonic()
            print('ok service', name, body(lambda **options: Service(folder, owner, client, **options)),
                  f'({time.monotonic() - began:.1f} s)', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--work', type=Path, required=True, help='new private directory outside /Users')
    parser.add_argument('--engine-build', type=Path, required=True)
    parser.add_argument('--nv-archive', type=Path)
    parser.add_argument('--rounds', type=int, default=12)
    parser.add_argument('--only', action='append')
    args = parser.parse_args()
    os.umask(0o077)
    work = args.work.resolve()
    work.mkdir(mode=0o700)
    shared.ioctl_headers(args.engine_build / 'nvidia/source', args.nv_archive, work / 'uapi')
    run(work, args.engine_build.resolve(), work / 'uapi', args.rounds, args.only)


if __name__ == '__main__':
    main()
