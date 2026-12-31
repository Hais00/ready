#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Ready's virtual controllers in the Linux x86-64 Wine: a Windows x64 program reads them.

No pad, GPU, account or network is needed. The guest sees no IP network and only its own
temporary prefix. A feeder with scripted reports and Ready's real service with simulated pads
take turns behind the socket that a game session gets.
"""

import argparse
import os
import queue
import re
import subprocess
import tempfile
import threading
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
READY = HERE.parents[1]
SHARED = READY / 'Engine/Wine/tests/controllers'
INPUT = READY / 'Sources/ReadyInput'
OFFLINE = '(version 1) (allow default) (deny network-outbound (remote ip)) (deny network-inbound (local ip))'
PAD, DS4, DS5 = '045e:028e', '054c:09cc', '054c:0ce6'
failures = []


def check(name, condition, text=''):
    print(('PASS ' if condition else 'FAIL ') + name, flush=True)
    if text:
        print('\n'.join('     ' + line for line in text.splitlines()), flush=True)
    if not condition:
        failures.append(name)


class Feeder:
    def __init__(self, program, bus, socket):
        self.task = subprocess.Popen([program, bus, socket], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                     text=True, bufsize=1)
        self.lines, self.acks = [], queue.Queue()
        threading.Thread(target=self.read, daemon=True).start()

    def read(self):
        for line in self.task.stdout:
            (self.acks.put if line.startswith(('ok ', 'closed', 'died')) else self.lines.append)(line.rstrip())

    def __call__(self, *commands):
        for command in commands:
            self.task.stdin.write(command + '\n')
            self.task.stdin.flush()
            self.acks.get(timeout=120)

    def feedback(self):
        time.sleep(0.3)
        lines, self.lines = self.lines, []
        return lines


class Guest:
    """One shell in the guest starts the probes, so that Wine's services stay up between them."""
    def __init__(self, host, root, wine, work, overrides=''):
        script = r"""
            /opt/wine/bin/wine reg add 'HKCU\\Software\\Wine\\Drivers' /v Graphics /t REG_SZ /d null /f >/dev/null 2>>/home/boot.err
            /opt/wine/bin/wine 'Z:\\home\\probe.exe' watch 3600 >/dev/null 2>>/home/boot.err &  # without a program Wine shuts down
            sleep 2
            echo booted
            while IFS= read -r line; do
                [ "$line" = quit ] && break
                case "$line" in
                    slow\ *) WINE_OBELISK_FASTHID=0 /opt/wine/bin/wine 'Z:\\home\\probe.exe' ${line#slow } 2>>/home/probe.err ;;
                    *) /opt/wine/bin/wine 'Z:\\home\\probe.exe' $line 2>>/home/probe.err ;;
                esac
                echo "done $?"
            done
            /opt/wine/bin/wineserver -k
            /opt/wine/bin/wineserver -w
        """
        mounts = f'/home={work}/home;/opt/wine={wine}:ro;/run/obelisk={work}/run'
        self.task = subprocess.Popen(
            ['/usr/bin/sandbox-exec', '-p', OFFLINE, host, '--env', 'HOME=/home', '--env', 'WINEPREFIX=/home/prefix',
             '--env', 'WINE_HOST_PAGE_SIZE=16384', '--env', 'WINEDEBUG=' + os.environ.get('GUEST_WINEDEBUG', '-all'),
             '--env', f'WINEDLLOVERRIDES={overrides}winemenubuilder.exe=d;mscoree,mshtml=', '/bin/sh', '-c', script],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=open(work / 'guest.log', 'w'), text=True, bufsize=1,
            env={'PATH': '/usr/bin:/bin', 'FEXDARWIN_LKD': '1', 'FEXDARWIN_ROOT': str(root), 'FEXDARWIN_ROOT_RO': '1',
                 'FEXDARWIN_BIND': mounts})
        self.lines = queue.Queue()
        threading.Thread(target=self.read, daemon=True).start()
        self.until(r'booted', 240)

    def read(self):
        for line in self.task.stdout:
            self.lines.put(line.rstrip())
        self.lines.put(None)

    def until(self, pattern, seconds=90):
        result, end = [], time.time() + seconds
        while True:
            line = self.lines.get(timeout=max(0.1, end - time.time()))
            if line is None:
                raise SystemExit('the guest ended')
            if re.match(pattern, line):
                return '\n'.join(result)
            result.append(line)

    def start(self, *arguments):
        self.task.stdin.write(' '.join(map(str, arguments)) + '\n')
        self.task.stdin.flush()
        self.until('ready')

    def finish(self):
        return self.until(r'done \d+')

    def run(self, *arguments):
        self.start(*arguments)
        return self.finish()

    def close(self):
        self.task.stdin.write('quit\n')
        self.task.stdin.flush()
        self.task.wait(timeout=60)


def pads(text):
    return re.findall(r'^hid (\w+:\w+)', text.replace('845e:', 'skip'), re.M)


def serials(text):
    """The serial number of each device: one per slot and kind, the same after a replug."""
    return sorted(int(number, 16) for number in re.findall(r'"Obelisk" serial "(\w+)"', text))


def wait_for(guest, count, seconds=20, ids=None):
    """Until the probe lists `count` Xbox pads with XInput, or the devices `ids` and nothing else."""
    end = time.time() + seconds
    while True:
        text = guest.run('list')
        if ids is not None and pads(text) == ids or ids is None and pads(text) == [PAD] * count and \
                text.count(': packet') == count or time.time() > end:
            return text
        time.sleep(0.3)


def scripted(guest, feeder, loads):
    text = wait_for(guest, 0)
    check('no pad, no controller', not pads(text) and 'xinput 0: error' in text)
    feeder('connect 0 0')
    text = wait_for(guest, 1)
    check('one Xbox pad in every API, and nothing else', pads(text) == [PAD] and 'xinput 1: error' in text, text)
    guest.start('xinput', 0, 3)  # this Wine's XInput knows only what changed since the program started
    time.sleep(1)
    feeder('sticks 0 1000 -2000 32767 -32768', 'triggers 0 65535 32768', f'buttons 0 {0x1000 | 0x1 | 0x100 | 0x400}')
    text = guest.finish()
    # Ready's XInput without the page goes to Wine's xinputuap, which has no guide button.
    buttons = '1101' if os.environ.get('READY_DIRECT_FALLBACK') else '1501'
    check('sticks, triggers and buttons arrive exact',
          re.search(f'buttons {buttons} lt 255 rt 12[78] l 1000,-2000 r 32767,-32768', text), text)
    feeder('buttons 0 0', 'sticks 0 0 0 0 0', 'triggers 0 0 0')
    feeder.feedback()
    text = guest.run('rumble', 0, 0x8000, 0x4000)
    lines = feeder.feedback()
    check('XInputSetState reaches the pad', any('motors=8000,4000' in line for line in lines), '\n'.join([text, *lines]))
    guest.run('enable', 0)
    motors = re.findall(r'motors=(\w+,\w+)', '\n'.join(feeder.feedback()))
    check('and stops', motors[:1] == ['1111,2222'] and motors[-1] == '0000,0000', str(motors))
    for interval, what in ((4000, '250 Hz'), (1000, '1 kHz')):
        guest.start('hid', 0x045e, 0x028e, 8)
        feeder(f'pulse 0 {0x1000} 1000 {interval}') if interval == 1000 else feeder(f'pulse 0 {0x1000} 500 {interval}')
        text = guest.finish()
        check(f'no press is lost, {what}', f' {2000 if interval == 1000 else 1000} edges' in text, text.splitlines()[0])
    feeder('connect 1 0', 'connect 2 0', 'connect 3 0')
    text = wait_for(guest, 4)
    check('four pads', pads(text) == [PAD] * 4, text)
    feeder('disconnect 1', 'disconnect 2', 'disconnect 3')
    text = wait_for(guest, 1)
    check('one again', pads(text) == [PAD], text)
    number = serials(text)
    guest.start('rejoin', 0x045e, 0x028e, 12)  # a handle that stays open: the device was never removed
    for i in range(100):
        feeder('disconnect 0', f'sleep {i % 50}', 'connect 0 0', f'sleep {i * 7 % 50}')
    held = guest.finish()
    text = wait_for(guest, 1)
    check('a pad that comes back in time was never gone',
          pads(text) == [PAD] and serials(text) == number and 'rejoin opens 1 ' in held, f'{number} {serials(text)}\n{held}')
    feeder('connect 1 0')
    before = serials(wait_for(guest, 2))
    for i in range(10):
        feeder('disconnect 0', 'disconnect 1', f'sleep {4300 + i * 37}', 'connect 0 0', 'connect 1 0', f'sleep {i * 100}')
    text = wait_for(guest, 2)
    # Gone for longer than the delay, each device is removed and made again, with the same path.
    check('real replugs, two pads at a time: the same devices again', pads(text) == [PAD] * 2 and serials(text) == before,
          f'devices {before} before, {serials(text)} after')
    feeder('disconnect 1')
    wait_for(guest, 1)
    for load in loads:
        busy = [subprocess.Popen(['/usr/bin/yes'], stdout=subprocess.DEVNULL) for _ in range(10 if load else 0)]
        try:
            guest.start('echo', 0, 8)
            feeder('echo 0 1500')
            guest.finish()
        finally:
            for task in busy:
                task.kill()
        line = next(line for line in feeder.feedback() if line.startswith('echo'))
        answered = int(line.split()[1])
        check(f'press -> game -> rumble, {"all cores busy" if load else "idle"}', answered >= 1490, line)


def sony(guest, feeder):
    """A profile that says DualShock 4 or DualSense: Windows sees that pad, with HID only."""
    for identity, name, number, last in ((1, DS4, 0x09cc, r'01 ff 00 00 ff 41 0c \w\w ff 01'),
                                          (2, DS5, 0x0ce6, r'01 ff 00 00 ff ff 01 \w\w 41 0c 03')):
        feeder(f'connect 0 {identity}')
        text = wait_for(guest, 1, ids=[name])
        check(f'{name}: only HID, not XInput', pads(text) == [name] and 'xinput 0: error' in text, text)
        text = guest.run('feature', 0x054c, number)
        wanted = ('02 (37)', '12 (16)', '81 (7)', 'a3 (49)') if identity == 1 else ('05 (41)', '09 (20)', '20 (64)')
        check(f'{name} feature reports', all(f'feature {item}' in text for item in wanted), text)
        feeder.feedback()
        text = guest.run('output', 0x054c, number)
        lines = feeder.feedback()
        check(f'{name} output report: rumble', any('motors=8080,4040' in line for line in lines), '\n'.join([text, *lines]))
        guest.start('hid', 0x054c, number, 3)
        feeder('sticks 0 32767 32767 -32767 -32767', 'triggers 0 65535 256', f'buttons 0 {0x2000 | 0x9 | 0x400 | 0x800}')
        text = guest.finish()
        check(f'{name} input report', re.search('last report ' + last, text), text)
        feeder('sticks 0 0 0 0 0', 'triggers 0 0 0', 'buttons 0 0')
    feeder('connect 0 0')
    text = wait_for(guest, 1)
    check('and an Xbox pad again', pads(text) == [PAD], text)


def rejoin(guest, feeder):
    """A pad unplugged for longer than Ready keeps its Windows device, then back: the program that
    was reading it finds the new device and reads it, on the fast HID path and on the normal one."""
    for identity, vid, pid in ((2, 0x054c, 0x0ce6), (0, 0x045e, 0x028e)):
        name = f'{vid:04x}:{pid:04x}'
        for slow in (False, True):
            feeder(f'connect 0 {identity}')
            wait_for(guest, 1, ids=[name])
            guest.start(*(('slow',) if slow else ()), 'rejoin', vid, pid, 14)
            feeder('sleep 300', f'pulse 0 {0x1000} 50 4000', 'disconnect 0', 'sleep 4500', f'connect 0 {identity}',
                   'sleep 2000', f'pulse 0 {0x1000} 50 4000', 'disconnect 0', 'sleep 800', f'connect 0 {identity}',
                   'sleep 600', f'pulse 0 {0x1000} 50 4000')
            text = guest.finish()
            match = re.search(r'rejoin opens (\d+) last (\d+)', text)
            check(f'{name} {"normal" if slow else "fast"} path: read again after a replug',
                  match and int(match[1]) >= 2 and int(match[2]) >= 50, text)
            # A game such as Rocket League: one DirectInput device, Acquire again until the pad is back.
            guest.start(*(('slow',) if slow else ()), 'dinputrejoin', vid, pid, 14)
            feeder('sleep 300', f'pulse 0 {0x1000} 50 4000', 'disconnect 0', 'sleep 4500', f'connect 0 {identity}',
                   'sleep 2000', f'pulse 0 {0x1000} 50 4000', 'disconnect 0', 'sleep 800', f'connect 0 {identity}',
                   'sleep 600', f'pulse 0 {0x1000} 50 4000')
            text = guest.finish()
            match = re.search(r'dinputrejoin \S+ losses (\d+) recoveries (\d+) edges (\d+)$', text, re.M)
            check(f'{name} {"normal" if slow else "fast"} path: DirectInput takes the pad back after a replug',
                  match and int(match[1]) >= 1 and match[1] == match[2] and int(match[3]) >= 100, text)


def paths(guest, feeder, loads, home):
    """Press -> game -> rumble through every way a game reads a pad (--paths). The "input only" cases
    answer in a file the feeder maps instead: no way back through Wine."""
    (home / 'echo').write_bytes(bytes(16384))
    only = f'echofile 0 1500 {home / "echo"}'
    for load in loads:
        for title, arguments in (('XInput, Ready, input only', ('pageecho', 0, 10)),
                                 ('XInput, Wine, input only', ('winepageecho', 0, 10)))[:1 if os.environ.get('PATHS_AB') else 2]:
            busy = [subprocess.Popen(['/usr/bin/yes'], stdout=subprocess.DEVNULL) for _ in range(10 if load else 0)]
            try:
                guest.start(*arguments)
                time.sleep(0.5)
                feeder(only)
            finally:
                for task in busy:
                    task.kill()
            line = next((line for line in feeder.feedback() if line.startswith('echo')), 'echo none')
            print(f'PATH {title}, {"all cores busy" if load else "idle"}: {line}', flush=True)
            text = guest.finish()
            if line.startswith('echo 0 '):
                print('     ' + text.replace('\n', '\n     '), flush=True)
    hid_cases = [(0, 'XInput, Wine, input only', ('winepageecho', 0, 10)),
                 (0, 'Xbox HID ReadFile, input only', ('hidpage', 0x045e, 0x028e, 10)),
                 (0, 'Xbox DirectInput, input only', ('dinputpage', 0x045e, 0x028e, 10)),
                 (2, 'DualSense HID ReadFile, input only', ('hidpage', 0x054c, 0x0ce6, 10)),
                 (2, 'DualSense DirectInput, input only', ('dinputpage', 0x054c, 0x0ce6, 10))]
    if os.environ.get('PATHS_AB'):
        hid_cases = [(i, f'{t} [{"normal" if slow else "fast"}]', ('slow', *a) if slow else a)
                     for i, t, a in hid_cases for slow in (True, False)]
    else:
        hid_cases = hid_cases[1:]
    for identity, title, arguments in hid_cases:
        if os.environ.get('PATHS_HID', '1') == '0':
            break
        feeder(f'connect 0 {identity}')
        wait_for(guest, 1, ids=[PAD if identity == 0 else DS5])
        for load in loads:
            busy = [subprocess.Popen(['/usr/bin/yes'], stdout=subprocess.DEVNULL) for _ in range(10 if load else 0)]
            try:
                guest.start(*arguments)
                time.sleep(0.5)
                feeder.feedback()
                feeder(only)
            finally:
                for task in busy:
                    task.kill()
            line = next((line for line in feeder.feedback() if line.startswith('echo')), 'echo none')
            print(f'PATH {title}, {"all cores busy" if load else "idle"}: {line}', flush=True)
            text = guest.finish()
            if line.startswith('echo 0 ') or os.environ.get('PATHS_VERBOSE'):
                print('     ' + text.replace('\n', '\n     '), flush=True)
    feeder('connect 0 0')
    wait_for(guest, 1)
    if os.environ.get('PATHS_ONLY') == 'input':
        return
    cases = [(0, 'XInput, Ready', ('echo', 0, 10)), (0, 'XInput, Wine', ('wineecho', 0, 10)),
             (0, 'Xbox HID ReadFile', ('hidecho', 0x045e, 0x028e, 10)), (0, 'Xbox WM_INPUT', ('rawecho', 0x045e, 0x028e, 10)),
             (0, 'Xbox DirectInput', ('dinputecho', 0x045e, 0x028e, 10)),
             (2, 'DualSense HID ReadFile', ('hidecho', 0x054c, 0x0ce6, 10)), (2, 'DualSense WM_INPUT', ('rawecho', 0x054c, 0x0ce6, 10)),
             (2, 'DualSense DirectInput', ('dinputecho', 0x054c, 0x0ce6, 10))]
    if os.environ.get('PATHS_AB'):
        cases = [(i, f'{t} [{"normal" if slow else "fast"}]', ('slow', *a) if slow else a)
                 for i, t, a in cases if a[0] != 'echo' for slow in (True, False)]
    for identity, title, arguments in cases:
        feeder(f'connect 0 {identity}')
        wait_for(guest, 1, ids=[PAD if identity == 0 else DS5])
        for load in loads:
            busy = [subprocess.Popen(['/usr/bin/yes'], stdout=subprocess.DEVNULL) for _ in range(10 if load else 0)]
            try:
                guest.start(*arguments)
                time.sleep(0.5)
                feeder.feedback()
                feeder('echo 0 1500')
            finally:
                for task in busy:
                    task.kill()
            line = next((line for line in feeder.feedback() if line.startswith('echo')), 'echo none')
            print(f'PATH {title}, {"all cores busy" if load else "idle"}: {line}', flush=True)
            guest.finish()


def simulated(guest, service, bus, socket):
    for spec, action, pattern in (
            ('dualsense-usb,script=buttons', ('hid', 0x045e, 0x028e, 4), r'[1-9]\d+ edges'),
            ('dualsense-bt,script=circle', ('xinput', 0, 3), r'[1-9]\d\d+ packets'),
            ('ds4-bt,script=circle', ('xinput', 0, 3), r'[1-9]\d\d+ packets'),
            ('elite-bt,script=circle', ('xinput', 0, 3), r'[1-9]\d\d+ packets')):
        task = subprocess.Popen([service, bus, '0', spec, socket], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                stderr=subprocess.STDOUT, text=True)
        task.stdout.readline()
        text = wait_for(guest, 1)
        one = pads(text) == [PAD]
        text = guest.run(*action) + '\n' + guest.run('rumble', 0, 0xffff, 0x2000)
        time.sleep(0.5)
        text += '\n' + task.communicate('quit\n')[0]
        motors = [int(value, 16) for value in re.findall(r'motors (\w+),', text)]
        check(f'Ready service, {spec}', one and re.search(pattern, text) and max(motors, default=0) > 0xf000,
              '\n'.join(line for line in text.splitlines() if re.match('hid|xinput|sent', line)))


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--runtime', required=True, type=Path, help='directory with host/, wine/ and rootfs/')
    parser.add_argument('--mingw', required=True, type=Path, help='llvm-mingw')
    parser.add_argument('--scratch', type=Path, default=Path('/private/tmp'), help='volume for the prefix, short path')
    parser.add_argument('--no-load', action='store_true', help='skip the round trip with every core busy')
    parser.add_argument('--paths', action='store_true',
                        help='only measure press -> game -> rumble through XInput, HID, raw input and DirectInput')
    parser.add_argument('--rejoin', action='store_true', help='only the replug of a pad that a program keeps reading')
    parser.add_argument('--direct', action='store_true',
                        help="Ready's XInput (Engine/LinuxWine/xinput) reads the pads from the page beside the socket")
    args = parser.parse_args()
    runtime = args.runtime.resolve(strict=True)
    with tempfile.TemporaryDirectory(prefix='rpad-', dir=args.scratch) as name:
        work = Path(name).resolve()
        for folder in ('home', 'run', 'bin'):
            (work / folder).mkdir(mode=0o700)
        sources = sorted(INPUT.glob('*.c'))
        link = ['-framework', 'IOKit', '-framework', 'CoreFoundation', '-lobjc', '-lm']
        for tool, flags in (('feeder', ['-DREADY_SOCKET']), ('service', [])):
            subprocess.run(['/usr/bin/clang', '-std=gnu11', '-O2', '-Wall', f'-I{INPUT}/include', f'-I{READY}/Sources/ReadyPadRing/include', *flags, SHARED / f'{tool}.c',
                            *sources, *link, '-o', work / 'bin' / tool], check=True)
        subprocess.run([args.mingw / 'bin/x86_64-w64-mingw32-clang', '-O2', SHARED / 'probe.c', '-o', work / 'home/probe.exe',
                        '-lhid', '-lsetupapi', '-ldinput8', '-ldxguid', '-lole32', '-luser32', '-lwinmm'], check=True)
        overrides = ''
        if args.direct:
            # As in a game session: Ready's XInput is in the Wine package (Scripts/build_ready.py), and "b"
            # keeps it ahead of a copy in the program's folder.
            mine = (runtime / 'wine/lib/wine/x86_64-windows/xinput1_4.dll').read_bytes()
            if 'READY_XINPUT_PAGE'.encode('utf-16-le') not in mine:
                raise SystemExit("--direct: the runtime's Wine does not carry Ready's XInput")
            overrides = 'xinput1_1,xinput1_2,xinput1_3,xinput1_4,xinput9_1_0=b;'
            if os.environ.get('READY_LINUX_XINPUT') == 'wine':  # no page: Ready's XInput falls back to Wine's
                os.environ['READY_DIRECT_FALLBACK'] = '1'
        else:
            os.environ['READY_LINUX_XINPUT'] = 'wine'
        print(f'MODE {"direct" if args.direct else "wine"}', flush=True)
        bus, socket = f'shm:/rpad-{work.name[5:]}', work / 'run/input.sock'
        feeder = Feeder(work / 'bin/feeder', bus, socket)
        guest = None
        try:
            guest = Guest(runtime / 'host/fexdarwin-run', (runtime / 'rootfs').resolve(strict=True), runtime / 'wine', work, overrides)
            if args.rejoin:
                rejoin(guest, feeder)
            elif args.paths:
                feeder('connect 0 0')
                wait_for(guest, 1)
                paths(guest, feeder, (False,) if args.no_load else (False, True), work / 'home')
                return
            else:
                scripted(guest, feeder, (False,) if args.no_load else (False, True))
                sony(guest, feeder)
                rejoin(guest, feeder)
                feeder.task.kill()
                feeder.task.wait()
                check('the socket server dies: no pad left', not pads(wait_for(guest, 0)))
                simulated(guest, work / 'bin/service', bus, socket)
        finally:
            feeder.task.kill()
            if guest and guest.task.poll() is None:
                guest.close()
            log = (work / 'guest.log').read_text()
            if os.environ.get('KEEP_GUEST_LOG'):
                Path(os.environ['KEEP_GUEST_LOG']).write_text(log)
            if failures and log:
                print(log[-2000:])
    print(f'{len(failures)} failures')
    raise SystemExit(bool(failures))


if __name__ == '__main__':
    main()
