#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""ReadyGPUOwner --join SOCKET title: the door for a title that Ready's session host starts. No GPU, PCI or Linux kernel.

The service, its request code and the simulated resource manager are those of test_gpu_service.py.
The title (Engine/Backend/tests/title_client.c) is built with the current SDK and signed like one of a
store: hardened runtime and the two entitlements that let Ready's library in. Nothing starts it but this
script or the real ReadySessionHost."""
from __future__ import annotations

import argparse
import os
from pathlib import Path
import plistlib
import shutil
import signal
import socket
import subprocess
import tempfile
import threading
import time
import unicodedata
from concurrent.futures import ThreadPoolExecutor

import test_gpu_service as gpu
from test_gpu_service import Lines, Service, ends, field, gone, runs
from test_multiprocess import ROOT, TESTS

SHARED = gpu.SHARED
WAIT_MS = 5000  # a door's 180 s, for these runs
RIGHTS = {'com.apple.security.cs.allow-dyld-environment-variables': True, 'com.apple.security.cs.disable-library-validation': True}
BAD, FOREIGN, FULL, CLOSING, NOT_STARTED, EXPIRED = 1, 2, 4, 5, 6, 7  # RKJoinReason


def sign(path, *extra):
    rights = path.parent / 'title.entitlements'
    rights.write_bytes(plistlib.dumps(RIGHTS))
    subprocess.run(['/usr/bin/codesign', '--force', '--sign', '-', '--options', 'runtime', '--timestamp=none',
                    '--entitlements', rights, *extra, path], check=True, stderr=subprocess.DEVNULL)


def cdhash(path, arch='arm64'):
    text = subprocess.run(['/usr/bin/codesign', '-dvvv', '--arch', arch, path], check=True, capture_output=True, text=True).stderr
    return next(line.partition('=')[2] for line in text.splitlines() if line.startswith('CDHash='))


class Stage:
    """One service, its doors and the titles that come to them. This process is the one that asks and starts."""
    def __init__(self, folder, owner, client, title, **options):
        self.s = Service(folder, owner, client, **options)
        self.title, self.owner, self.doors, self.started = title, owner, [], []

    def door(self, path=None, code=None, wait=True, **options):
        path = path or self.title
        proxy = self.s.join(code or cdhash(path), role='title', program=path, **options)
        self.doors.append(proxy)
        if not wait:
            return proxy
        proxy.door = proxy.out.wait('RK_TITLE door=').partition('door=')[2]
        assert Path(proxy.door).is_socket() and Path(proxy.door).parent == self.s.folder, proxy.door
        return proxy

    def env(self, proxy, **more):
        return dict(PATH='/usr/bin:/bin', READY_NATIVE_LOCAL='1', READY_SHARED_DOOR=proxy.door, READY_SHARED_OWNER=str(self.owner),
                    READY_SHARED_GPU='10de:1e07', READY_SHARED_ROLE='game', READY_SHARED_QUIET='1',
                    READY_ELF_AOT_MANIFEST='/nowhere', **more)

    def start(self, proxy, *words, path=None, command=(), env=None, **options):
        task = subprocess.Popen([*command, path or self.title, *map(str, words)], env=env or self.env(proxy), stdin=subprocess.DEVNULL,
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, **options)
        task.out, task.errors = Lines(task.stdout), Lines(task.stderr)
        task.out.others = task.errors
        self.started.append(task)
        return task

    def enter(self, *words, **options):
        """A door and its title, admitted."""
        proxy = self.door()
        task = self.start(proxy, *words, **options)
        line = proxy.out.wait('RK_TITLE admitted=')
        assert field(line, 'admitted') == task.pid, (line, task.pid)
        assert not Path(proxy.door).exists()
        return proxy, task

    def refused(self, proxy, reason, code=69):
        ends(proxy, code)
        assert field(proxy.out.wait('RK_TITLE refused='), 'refused') == reason, proxy.out.lines
        assert not proxy.out.find('admitted=')
        assert not getattr(proxy, 'door', None) or not Path(proxy.door).exists()

    def over(self, proxy, task):
        ends(proxy, 0)
        assert field(proxy.out.wait('RK_TITLE ended='), 'ended') == task.pid

    def finish(self, *arguments, **options):
        spent = self.s.finish(*arguments, **options)
        titles, over = self.s.out.find('RK_SERVICE title='), self.s.out.find('RK_SERVICE title_ended=')
        assert len(titles) == len(over) == sum(len(p.out.find('RK_TITLE admitted=')) for p in self.doors), (titles, over)
        for task in self.started:
            task.kill()
            task.wait(timeout=10)
        assert not any('CLIENT_MISMATCH' in line for task in self.started for line in task.errors.lines)
        return spent


def admitted(start):
    """The title that was meant: with the service's other programs beside it, once and again."""
    a = start()
    library = a.s.join('work', 0, role='library')
    for _ in range(3):
        proxy, task = a.enter('work', 60)
        ends(task, 0)
        a.over(proxy, task)
    # Two titles and what a stranger finds where a door was.
    first, second = a.enter('work', 0), a.enter('work', 0)
    assert a.start(first[0], 'refused', 0).wait(timeout=30) == 0
    runs(library, first[0], first[1], second[0], second[1])
    first[1].send_signal(signal.SIGTERM)
    ends(first[1], 0)
    a.over(*first)
    # A signal for the proxy reaches the title, which is not its child nor the service's.
    second[0].send_signal(signal.SIGTERM)
    ends(second[1], 0)
    a.over(*second)
    # Nothing of the admission is there for what the title starts.
    proxy, task = a.enter('child', 0)
    ends(task, 0)
    a.over(proxy, task)
    task.out.wait('TITLE_CHILDREN done')
    assert task.out.find('PATH=') and not task.out.find('READY_'), task.out.lines
    # The program in its place is no longer the title.
    proxy, task = a.enter('become', 30)
    a.over(proxy, task)
    runs(library, task)
    a.finish()
    return 'admitted'


def strangers(start):
    """Everybody else: wrong programs, copies, a changed file, a wrong hash, and what is no request for a door."""
    a = start()
    title, good, work = a.title, cdhash(a.title), Path(tempfile.mkdtemp(dir=a.s.folder))
    for bad in ('0' * 40, 'g' * 40, good[:-1], good + '00'):
        a.refused(a.door(code=bad, wait=False), BAD)
    link, folder = work / 'link', work / 'sub'
    link.symlink_to(title)
    folder.mkdir()
    for path in (link, folder, work / 'absent', f'{title.parent}/../{title.parent.name}/{title.name}'):
        a.refused(a.door(path, good, wait=False), BAD)
    for words in ((title,), (title, good, 'more'), (title.name, good)):
        assert subprocess.run([a.owner, '--join', a.s.socket, 'title', *words], capture_output=True, env=a.s.env).returncode == 64
    foreign = work / 'owner-copy'
    shutil.copyfile(a.owner, foreign)
    foreign.chmod(0o700)
    assert a.s.join(good, role='title', program=title, owner=foreign, wait=True) == 69

    def turned_away(proxy, *words, **options):
        """The door is shut behind its one visitor, so the title that was meant finds none."""
        visitor = a.start(proxy, *(words or ('refused', 0)), **options)
        ends(visitor, 0)
        a.refused(proxy, FOREIGN)
        assert not proxy.out.find('admitted')
        ends(a.start(proxy, 'refused', 0), 0)
        return visitor

    turned_away(a.door(code=('1' if good[0] != '1' else '2') + good[1:]))
    copy, changed, moved = work / 'copy', work / 'changed', work / 'moved'
    shutil.copy2(title, copy)
    assert cdhash(copy) == good
    data = bytearray(title.read_bytes())
    at = data.index(b'TITLE_CHILDREN done')
    data[at:at + 5] = b'OTHER'
    changed.write_bytes(data)
    changed.chmod(0o755)
    sign(changed, '--identifier', 'title')
    assert cdhash(changed) != good
    turned_away(a.door(), path=copy)
    turned_away(a.door(), path=changed)
    turned_away(a.door(), 'stranger', 0, 'x', path=a.s.client)
    # The file is exchanged after its hash was read.
    shutil.copy2(title, moved)
    proxy = a.door(moved)
    changed.replace(moved)
    turned_away(proxy, path=moved)
    # The very same program and hash, but not started by who asked: from three processes below,
    # as a child of something Ready runs would be, and from nobody that is left.
    turned_away(a.door(), command=('/bin/sh', '-c', '/bin/sh -c \'"$@"; true\' sh "$@"; true', 'sh'))
    proxy, said = a.door(), work / 'said'
    subprocess.run(['/bin/sh', '-c', '(sleep 0.5; "$0" refused 0 > "$1" 2>&1) &', title, said], env=a.env(proxy), check=True,
                   stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    a.refused(proxy, FOREIGN)
    a.finish()
    return 'strangers'


def slices(start):
    """Only the hash of the slice that runs opens the door, whatever else the file holds."""
    a = start(universal=True)
    arm, intel = cdhash(a.title), cdhash(a.title, 'x86_64')
    assert arm != intel
    proxy = a.door(code=intel)
    ends(a.start(proxy, 'refused', 0), 0)
    a.refused(proxy, FOREIGN)
    proxy, task = a.enter('work', 20)
    ends(task, 0)
    a.over(proxy, task)
    a.finish()
    return 'slices'


def hands(start):
    """A wrong number, the right one in other hands, and two copies at the same door."""
    a = start()
    for mode in ('nonce', 'borrowed'):
        proxy = a.door()
        task = a.start(proxy, mode, 0)
        a.refused(proxy, NOT_STARTED, 71)
        ends(task, 0)
        assert task.out.find('TITLE_REFUSED')
    # Both are this script's children, so either may win. One gets in, once; Ready knows which it started.
    for _ in range(6):
        proxy = a.door()
        two = [a.start(proxy, 'crash', 0) for _ in range(2)]
        pid = field(proxy.out.wait('RK_TITLE admitted='), 'admitted')
        winner = next(t for t in two if t.pid == pid)
        ends(next(t for t in two if t.pid != pid), 9)
        winner.out.wait('CLIENT_READY')
        winner.kill()
        a.over(proxy, winner)
        assert len(proxy.out.find('RK_TITLE admitted=')) == 1
    a.finish()
    return 'hands'


def steps(start):
    """The title is killed at every step, also with card memory in its hands. Others go on."""
    a = start()
    worker = a.s.join('work', 0, role='library')
    for step in range(6):
        proxy = a.door()
        task = a.start(proxy, 'step', step)
        task.out.wait('TITLE_STEP')
        time.sleep(0.1)
        task.kill()
        ends(task, -signal.SIGKILL)
        if not step:  # it never came: Ready takes the door back
            proxy.terminate()
            ends(proxy, 143)
            a.s.errors.wait('RK_SERVICE_REFUSED reason=8')
        elif step < 3:
            a.refused(proxy, NOT_STARTED, 71)
        else:  # its number was right: it was in, whether or not it had read the answer
            a.over(proxy, task)
    for _ in range(3):
        proxy, task = a.enter('crash', 0)
        task.out.wait('CLIENT_READY')
        time.sleep(0.2)
        task.kill()
        a.over(proxy, task)
        ends(a.s.join('work', 40), 0)
    # Its memory goes back although a descendant still has the view, once that one is gone too.
    proxy, task = a.enter('fork', 0)
    other = field(task.out.wait('CLIENT_FORK'), 'pid')
    a.over(proxy, task)
    ends(a.s.join('work', 40), 0)
    os.kill(other, signal.SIGKILL)
    runs(worker)
    a.finish()
    left = a.s.out.wait('SIM_LEFT')
    return f'steps reused={field(left, "reused")} proofs={len(a.s.errors.find("RK_WINDOW_PROOF"))}'


def waits(start):
    """Nothing lasts: a door that nobody uses, a proxy that is gone, a title that does not listen, a full service."""
    a = start()
    began = time.monotonic()
    late = [a.door() for _ in range(16)]
    a.refused(a.door(wait=False), FULL)
    for proxy in late[1:]:
        proxy.kill()
    a.s.errors.wait('RK_SERVICE_REFUSED reason=8', len(late) - 1)
    assert all(not Path(proxy.door).exists() for proxy in late[1:])
    a.refused(late[0], EXPIRED)
    spent = time.monotonic() - began
    assert WAIT_MS / 1000 <= spent < WAIT_MS / 1000 + 5, spent
    ends(a.start(late[0], 'refused', 0), 0)
    # Whoever wanted the title is gone: it is asked to end, then ended.
    for mode, code in (('work', 0), ('hang', -signal.SIGKILL)):
        proxy, task = a.enter(mode, 0)
        proxy.kill()
        ends(task, code)
        a.s.out.wait(f'RK_SERVICE title_ended={task.pid}')
    a.finish()
    return f'waits expired_s={spent:.1f}'


def service_ends(start):
    """The service first: Ready quits, with titles in and at the door; then it dies."""
    a = start()
    polite, deaf, door = a.enter('work', 0), a.enter('hang', 0), a.door()
    deaf[1].out.wait('CLIENT_READY')
    spent = a.finish()
    ends(polite[1], 0)
    ends(deaf[1], -signal.SIGKILL)
    a.over(*polite)
    a.over(*deaf)
    a.refused(door, CLOSING)
    assert gpu.GRACE_MS / 1000 <= spent < 20, spent
    a = start()
    (proxy, task), door = a.enter('work', 0), a.door()
    subprocess.run(['/usr/bin/pkill', '-KILL', '-P', str(os.getpid()), '-f', str(a.s.socket) + '$'], check=True)
    ends(task, 9)  # its next request fails: it does not hang
    ends(proxy, 70)
    ends(door, 70)
    assert proxy.errors.find('RK_JOIN service_lost') and not proxy.out.find('ended=')
    ends(a.start(door, 'refused', 0), 0)
    return f'service_ends shutdown_s={spent:.1f}'


def impostors(start):
    """The title tells nothing to an owner that is not the one Ready named."""
    a = start()
    place = a.s.folder / 'fake'
    heard = []
    with socket.socket(socket.AF_UNIX) as fake:
        fake.bind(str(place))
        fake.listen(1)

        def listen():
            with fake.accept()[0] as visitor:
                try:
                    visitor.sendall(b'\1\0TR' + b'\0' * 100)
                    heard.append(visitor.recv(99))
                except OSError:  # it left without reading
                    heard.append(b'')
        thread = threading.Thread(target=listen, daemon=True)
        thread.start()
        proxy = a.door()
        ends(a.start(proxy, 'refused', 0, env=dict(a.env(proxy), READY_SHARED_DOOR=str(place))), 0)
        thread.join(10)
    assert heard == [b''], heard
    # The real door, but the title was told of another owner.
    task = a.start(proxy, 'refused', 0, env=dict(a.env(proxy), READY_SHARED_OWNER=str(a.s.client)))
    ends(task, 0)
    assert 'rc=-4' in task.out.wait('TITLE_REFUSED')
    assert proxy.wait(timeout=30) in (69, 71) and not proxy.out.find('admitted=')  # it left before or after its check
    # The very owner, but somebody else runs it: its code is right and what was put into it may not be.
    folder = a.s.folder / 'other'
    folder.mkdir(mode=0o700)
    with subprocess.Popen(['/bin/sh', '-c', '"$@"; true', 'sh', a.owner, '--service', folder / 'owner'], cwd=a.s.work, env=a.s.env,
                          stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True) as other:
        assert 'RK_SERVICE ready' in other.stdout.readline()
        asks = subprocess.Popen([a.owner, '--join', folder / 'owner', 'title', a.title, cdhash(a.title)], env=a.s.env, stdin=subprocess.DEVNULL,
                                stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
        door = asks.stdout.readline().strip().partition('door=')[2]
        task = a.start(proxy, 'refused', 0, env=dict(a.env(proxy), READY_SHARED_DOOR=door))
        ends(task, 0)
        assert 'rc=-4' in task.out.wait('TITLE_REFUSED')
        assert 'admitted' not in asks.stdout.read() and asks.wait(timeout=30) in (69, 71)
        asks.stdout.close()
        other.stdin.close()
        assert other.wait(timeout=30) == 0
    for bad in ('', 'relative', '/' + 'x' * 200):
        ends(a.start(proxy, 'refused', 0, env=dict(a.env(proxy), READY_SHARED_DOOR=bad)), 0)
    a.finish()
    return 'impostors'


def keeper(start):
    """The real ReadySessionHost starts the title as it always does and says its number, which is the admitted one."""
    a = start()
    game = a.s.folder / 'Game'
    game.mkdir()
    program = game / 'title'
    shutil.copy2(a.title, program)
    shim = game / 'shim.dylib'
    source = a.s.folder / 'shim.c'
    source.write_text('#include <stdio.h>\n#include <stdlib.h>\n__attribute__((constructor)) static void begin(void) '
                      '{ fprintf(stderr, "SHIM fd=%d local=%s\\n", getenv("READY_NATIVE_GPU_FD") != 0, getenv("READY_NATIVE_LOCAL")); }\n')
    subprocess.run(['clang', '-arch', 'arm64', '-dynamiclib', source, '-o', shim], check=True)
    digest = subprocess.check_output(['/usr/bin/shasum', '-a', '256', shim], text=True).split()[0]
    lease = a.s.folder / 'lease'
    for mode, code in (('work', 0), ('crash', 137)):
        lease.write_bytes(b'')
        proxy = a.door(program)
        env = dict(a.env(proxy), READY_HOSTED_GAME_SERVICE='test', READY_HOSTED_GAME_NONCE='test', READY_NATIVE_GPU_FD='9')
        report, told = os.pipe()
        with lease.open('r+') as held:
            host = subprocess.Popen([a.keeper, '--native-title', '--installation', game, '--installation-lock-root', a.s.folder / 'locks',
                                     '--presentation-shim', shim, '--presentation-shim-sha256', digest, '--', program, mode, '40'],
                                    env=env, stdin=held, stdout=told, stderr=subprocess.PIPE, text=True)
        os.close(told)
        host.errors = Lines(host.stderr)
        with os.fdopen(report) as lines:
            pid = field(lines.read(), 'pid')
        assert pid == field(proxy.out.wait('RK_TITLE admitted='), 'admitted') and pid != host.pid
        assert host.errors.wait('SHIM fd=') == 'SHIM fd=0 local=1'
        if mode == 'crash':
            host.errors.wait('CLIENT_READY')
            os.kill(pid, signal.SIGKILL)
        assert host.wait(timeout=30) == code, host.errors.lines
        assert field(proxy.out.wait('RK_TITLE ended='), 'ended') == pid
        ends(proxy, 0)
    a.finish()
    return 'keeper'


def places(start):
    """What the folders of a real Mac do to a title's name and files."""
    a = start()
    composed, apart = (unicodedata.normalize(form, 'Br\u00fctal') for form in ('NFC', 'NFD'))
    for on_disk, asked in ((composed, apart), (apart, composed), (composed, composed)):
        folder = Path(tempfile.mkdtemp(dir=a.s.folder))
        (folder / on_disk).mkdir()
        shutil.copy2(a.title, folder / on_disk / 'title')
        # Foundation gives every argument of a program in the second form, whatever the disk has.
        proxy = a.door(folder / asked / 'title', cdhash(a.title))
        task = a.start(proxy, 'work', 5, path=folder / asked / 'title')
        assert field(proxy.out.wait('RK_TITLE admitted='), 'admitted') == task.pid
        ends(task, 0)
        a.over(proxy, task)
    # A bundle, with files of the game that changed after it was signed.
    app = a.s.folder / 'Title.app'
    program, extra = app / 'Contents/MacOS/title', app / 'Contents/Resources/data'
    for path in (program, extra):
        path.parent.mkdir(parents=True)
    shutil.copy2(a.title, program)
    extra.write_text('one')
    (app / 'Contents/Info.plist').write_bytes(plistlib.dumps(dict(CFBundleExecutable='title', CFBundleIdentifier='test.title', CFBundlePackageType='APPL')))
    sign(app)
    extra.write_text('two')
    (extra.parent / 'more').write_text('three')
    proxy = a.door(program)
    task = a.start(proxy, 'work', 5, path=program)
    assert field(proxy.out.wait('RK_TITLE admitted='), 'admitted') == task.pid
    ends(task, 0)
    a.over(proxy, task)
    # Its file gets another name between the check and the admission. It is the same execution.
    program = a.s.folder / 'moved'
    shutil.copy2(a.title, program)
    proxy = a.door(program)
    task = a.start(proxy, 'moved', 0, path=program)
    proxy.out.wait('RK_TITLE admitted=')
    task.out.wait('TITLE_STEP')
    time.sleep(0.3)
    assert not proxy.out.find('ended=') and proxy.poll() is None, proxy.out.lines
    task.kill()
    a.over(proxy, task)
    a.finish()
    return 'places'


def visits(start):
    """Visitors that leave at once, and one title at two doors at the same time: one session for each process."""
    a = start()
    for _ in range(10):
        proxy = a.door()
        with socket.socket(socket.AF_UNIX) as visitor:
            visitor.connect(proxy.door)
        a.refused(proxy, FOREIGN)
    for _ in range(4):
        one, two = a.door(), a.door()
        task = a.start(one, 'twice', 0, env=a.env(one, READY_SECOND_DOOR=two.door))
        assert field(task.out.wait('TITLE_TWICE'), 'in') == 1, task.out.lines
        for proxy in (one, two):
            proxy.out.wait('RK_TITLE ', 2)  # its door, and what came of it
        admissions = [proxy for proxy in (one, two) if proxy.out.find('RK_TITLE admitted=')]
        assert len(admissions) == 1, [proxy.out.lines for proxy in (one, two)]
        a.refused(two if admissions[0] is one else one, FOREIGN)
        task.kill()
        a.over(admissions[0], task)
    a.finish()
    return 'visits'


TESTS_HERE = (admitted, places, visits, strangers, slices, hands, steps, waits, service_ends, impostors, keeper)


def build_titles(work, out, uapi):
    """Thin and universal, with what a store's title has. No deployment target: the current SDK's own ABI."""
    made = []
    for name, archs in (('title', ('arm64',)), ('universal', ('arm64', 'x86_64'))):
        folder = work / name
        folder.mkdir(mode=0o700)
        parts = []
        for arch in archs:
            part = folder / arch
            source = [TESTS / 'title_client.c', SHARED / 'Peer.c', SHARED / 'RangeGrant.c'] if arch == 'arm64' else [folder / 'other.c']
            if arch != 'arm64':
                source[0].write_text('int main(void) { return 1; }\n')
            subprocess.run(['clang', '-arch', arch, *(gpu.flags(out, uapi) if arch == 'arm64' else ()), *source, '-o', part], check=True)
            parts.append(part)
        title = folder / 'title'
        subprocess.run(['/usr/bin/lipo', '-create', *parts, '-output', title], check=True)
        sign(title, '--identifier', 'title')
        made.append(title)
    return made


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--work', type=Path, required=True, help='new private directory outside /Users')
    parser.add_argument('--engine-build', type=Path, required=True)
    parser.add_argument('--nv-archive', type=Path)
    parser.add_argument('--parts', type=Path, help='only build: leave the simulated owner and a signed title in this new folder, '
                        'for READY_TEST_TITLE_PARTS of NativeInProcessTests')
    parser.add_argument('--only', action='append')
    parser.add_argument('--variant', action='append', choices=('plain', 'address', 'thread'))
    args = parser.parse_args()
    os.umask(0o077)
    work = args.work.resolve()
    work.mkdir(mode=0o700)
    out, uapi = args.engine_build.resolve(), work / 'uapi'
    gpu.shared.ioctl_headers(out / 'nvidia/source', args.nv_archive, uapi)
    policy = work / 'policy'
    subprocess.run(['clang', *gpu.flags(out, uapi), '-UNDEBUG', '-fsanitize=address,undefined', '-fno-sanitize-recover=undefined',
                    TESTS / 'signed_admission_test.c', '-framework', 'Security', '-framework', 'CoreFoundation', '-o', policy], check=True)
    print('ok title policy', subprocess.run([policy], check=True, capture_output=True, text=True).stdout.strip(), flush=True)
    titles = build_titles(work, out, uapi)
    if args.parts:
        args.parts.mkdir(mode=0o700)
        for name, program in (('owner', gpu.compile_service(work / 'parts', out, uapi)[0]), ('title', titles[0])):
            shutil.copy2(program, args.parts / name)
        return
    keeper_program = work / 'ReadySessionHost'
    subprocess.run(['clang', '-O2', '-Wall', '-Wextra', '-Werror', ROOT / 'SessionHost/ReadySessionHost.c',
                    ROOT / 'SessionHost/InstallationLease.c', '-o', keeper_program], check=True)

    def variant(name, sanitizer):
        folder = work / name
        owner, client = gpu.compile_service(folder, out, uapi, f'-DRK_TITLE_MS={WAIT_MS}', *sanitizer)

        def start(universal=False, **options):
            stage = Stage(folder, owner, client, titles[universal], **options)
            stage.keeper = keeper_program
            return stage
        for body in TESTS_HERE:
            if not args.only or body.__name__ in args.only:
                began = time.monotonic()
                print('ok title', name, body(start), f'({time.monotonic() - began:.1f} s)', flush=True)

    variants = {'plain': (), 'address': ('-fsanitize=address,undefined', '-fno-sanitize-recover=undefined'), 'thread': ('-fsanitize=thread',)}
    chosen = args.variant or list(variants)
    with ThreadPoolExecutor(len(chosen)) as pool:  # they mostly wait
        for done in [pool.submit(variant, name, variants[name]) for name in chosen]:
            done.result()


if __name__ == '__main__':
    main()
