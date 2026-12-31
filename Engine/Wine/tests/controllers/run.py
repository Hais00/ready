#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Runs the controller bus tests in a throwaway Wine session.

usage: run.py --wine COMMAND --wineserver PATH --feeder PATH --probe PROBE.exe [--service PATH] [--bus shm:/name] [test ...]
  --wine   command that starts a Windows program ("ReadyEngine --wine" with READY_WINE_DIR set); the
           environment must carry WINEPREFIX of a prefix that exists only for this test
The prefix should use Wine's null graphics driver (HKCU\\Software\\Wine\\Drivers, Graphics=null).
"""
import argparse, os, queue, re, shlex, subprocess, sys, threading, time

parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
parser.add_argument('--wine', required=True)
parser.add_argument('--wineserver', required=True)
parser.add_argument('--feeder', required=True)
parser.add_argument('--probe', required=True)
parser.add_argument('--service', help='service.c built with Ready\'s controller service, for the "service" test')
parser.add_argument('--bus', default='shm:/ready-bus-test')
parser.add_argument('--replugs', type=int, default=200, help='rounds of the "replug" test')
parser.add_argument('--seed', type=int, default=1)
parser.add_argument('tests', nargs='*')
args = parser.parse_args()
env = dict(os.environ, READY_INPUT_BUS=args.bus)
failures = []


class Feeder:
    def __init__(self):
        self.process = subprocess.Popen([args.feeder, args.bus], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, bufsize=1)
        self.lines = []
        self.acks = queue.Queue()
        threading.Thread(target=self.read, daemon=True).start()

    def read(self):
        for line in self.process.stdout:
            line = line.rstrip()
            (self.acks.put if line.startswith(('ok ', 'closed', 'died')) else self.lines.append)(line)

    def __call__(self, *commands):
        for command in commands:
            self.process.stdin.write(command + '\n')
            self.process.stdin.flush()
            self.acks.get(timeout=120)
            if command in ('die', 'close'):
                self.process.wait()  # a zombie still counts as a living owner

    def feedback(self):
        time.sleep(0.2)
        lines, self.lines = self.lines, []
        return lines


class Probe:
    """One run of the Windows probe. The text is complete after finish()."""
    def __init__(self, *arguments, probe=None, extra=None):
        environment = dict(env, **(extra or {}))
        for key in [key for key, value in environment.items() if value is None]:
            del environment[key]
        self.process = subprocess.Popen([*shlex.split(args.wine), probe or args.probe, *map(str, arguments)], env=environment,
                                        stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
        self.lines = []
        while True:
            line = self.process.stdout.readline()
            if not line or line.startswith('ready'):
                break

    def finish(self):
        self.lines += [line.rstrip() for line in self.process.stdout]
        self.process.wait()
        return '\n'.join(self.lines)


def run(*arguments, **options):
    return Probe(*arguments, **options).finish()


def check(name, condition, text=''):
    print(('PASS ' if condition else 'FAIL ') + name)
    if text:
        print('\n'.join('     ' + line for line in text.splitlines()))
    if not condition:
        failures.append(name)
    sys.stdout.flush()


def hid_ids(text):
    return sorted(name for name in re.findall(r'^hid (\w+:\w+)', text, re.M) if not name.startswith('845e:'))


def wait_for(*names, seconds=15):
    """Waits until these and no other devices are there. Returns the last list."""
    end = time.time() + seconds
    time.sleep(0.5)  # a replugged device is first still there as the old one
    while True:
        text = run('list')
        if hid_ids(text) == sorted(names) or time.time() > end:
            return text
        time.sleep(0.2)


def connect(identity):
    """Plugs pad 0 in again. Returns what the probe lists then."""
    feeder(f'connect 0 {identity}')
    return wait_for(IDS[identity])


XBOX, DS4, DS5 = IDS = '045e:028e', '054c:09cc', '054c:0ce6'
feeder = Feeder()


def test_xbox():
    text = connect(0)
    check('Xbox identity: only the virtual pad, in every API', hid_ids(text) == [XBOX] and 'xinput 1: error' in text
          and re.search('xinput 0: packet', text) is not None, text)
    feeder('sticks 0 1000 -2000 32767 -32768', 'triggers 0 65535 32768', f'buttons 0 {0x1000 | 0x1 | 0x100 | 0x400}')
    text = run('list')
    check('XInput values', 'buttons 1101 lt 255 rt 128 l 1000,-2000 r 32767,-32768' in text)
    feeder('buttons 0 0', 'sticks 0 0 0 0 0', 'triggers 0 0 0')
    probe = Probe('keystroke', 0, 2)
    feeder(f'buttons 0 {0x1000}', 'sleep 200', 'buttons 0 0', 'sleep 200')
    text = probe.finish()
    check('XInputGetKeystroke', 'key 5800 flags 1' in text and 'key 5800 flags 2' in text, text)


def test_rumble():
    connect(0)
    feeder.feedback()
    text = run('rumble', 0, 0x8000, 0x4000)
    lines = feeder.feedback()
    check('XInputSetState', any('motors=8000,4000' in line for line in lines), '\n'.join([text, *lines]))
    text = run('enable', 0)
    lines = feeder.feedback()
    motors = re.findall(r'motors=(\w+,\w+)', '\n'.join(lines))
    check('XInputEnable', motors == ['1111,2222', '0000,0000', '1111,2222', '0000,0000'], '\n'.join([text, *lines]))


def test_sony():
    for identity, name, number, report in ((1, DS4, 0x09cc, 5), (2, DS5, 0x0ce6, 2)):
        text = connect(identity)
        check(f'{name}: only HID, not XInput', hid_ids(text) == [name] and 'xinput 0: error' in text, text)
        check(f'{name} feature reports', True, run('feature', 0x054c, number))
        feeder.feedback()
        text = run('output', 0x054c, number)
        lines = feeder.feedback()
        expected = ['motors=8080,4040', 'rgb=445566', 'rgb=445599'] if identity == 1 else [
            'motors=8080,4040', 'rgb=112233', 'rgb=112299', 'player=15', 'mute=1',
            'L=505152535455565758595a', 'R=202122232425262728292a']
        check(f'{name} output reports', all(any(item in line for line in lines) for item in expected), '\n'.join([text, *lines]))
        probe = Probe('hid', 0x054c, number, 3)
        feeder('sticks 0 32767 32767 -32767 -32767', 'triggers 0 65535 256', 'motion 0 160 -320 480 100 8192 -300',
               'touch 0 5 1919 1079', f'buttons 0 {0x2000 | 0x9 | 0x400 | 0x800}')
        check(f'{name} input report', True, probe.finish())
        feeder('sticks 0 0 0 0 0', 'triggers 0 0 0', 'buttons 0 0')


def test_edges():
    for identity, vid, pid in ((0, 0x045e, 0x028e), (1, 0x054c, 0x09cc), (2, 0x054c, 0x0ce6)):
        name = f'{vid:04x}:{pid:04x}'
        connect(identity)
        for interval, what in ((1000, '1 kHz'), (125, '8 kHz'), (0, 'bursts of 16')):
            probe = Probe('hid', vid, pid, 5)
            feeder(f'pulse 0 {0x1000} 1000 {interval}')
            text = probe.finish()
            check(f'{name} every button edge, {what}', ' 2000 edges' in text, text.splitlines()[0])


def test_apis():
    for identity, name in ((0, XBOX), (2, DS5)):
        connect(identity)
        for mode in ('dinput', 'raw'):
            probe = Probe(mode, 4)
            feeder('sleep 1000', f'pulse 0 {0x1000} 50 10000', 'sticks 0 32767 0 0 0')
            text = probe.finish()
            check(f'{name} {mode}', ' 100 edges' in text, text)


def test_hotplug():
    feeder('disconnect 0')
    wait_for()
    probe = Probe('watch', 30)
    time.sleep(1)  # Wine registers for notifications on another thread
    results = [hid_ids(connect(identity)) == [IDS[identity]] for identity in (0, 2, 1, 0, 1, 2)]
    feeder('disconnect 0')
    results.append(hid_ids(wait_for()) == [])
    for _ in range(20):
        feeder('connect 0 2', 'sleep 3', 'disconnect 0', 'sleep 3')
    feeder('connect 0 2', 'connect 1 0', 'connect 2 2', 'connect 3 0')
    text = wait_for(XBOX, XBOX, DS5, DS5)
    results.append(hid_ids(text) == [XBOX, XBOX, DS5, DS5] and 'xinput 0: error' in text and 'xinput 1: packet' in text
                   and 'xinput 2: error' in text and 'xinput 3: packet' in text)
    feeder('disconnect 1', 'disconnect 2', 'disconnect 3')
    results.append(hid_ids(wait_for(DS5)) == [DS5])
    check('plug, identity switch, fast replug, four pads', all(results), f'{results}\n{text}')
    text = probe.finish()
    check('device notifications', text.count('arrived') == text.count('removed') + 1 and text.count('arrived') >= 10, text)


def test_replug():
    """Random replugs, half of them while a program opens, reads and writes the pad."""
    done = 0
    while done < args.replugs:
        count = min(50, args.replugs - done)
        seed = args.seed + done // 50
        churn = Probe('churn', 60) if done // 50 % 2 == 0 else None
        feeder(f'replug 0 {count} {seed} 20')
        if churn:
            churn.process.kill()
        done += count
        identity = seed % 3
        text = connect(identity)
        if hid_ids(text) != [IDS[identity]] or 'cannot open' in text:
            return check(f'{done} random replugs, seed {seed}', False, text)
        feeder('disconnect 0')
    check(f'{done} random replugs', True)


def test_others():
    """The list of physical devices that are not pads. Positive cases need hardware, or iohid.c."""
    connect(2)
    probe = Probe('hid', 0x054c, 0x0ce6, 4)
    feeder('others 0 1 0xfffffffffffffff0', 'pulse 0 4096 500 1000', 'others 0', 'others 0 2', 'pulse 0 4096 500 1000')
    text = probe.finish()
    check('device lists do not disturb a virtual pad', ' 2000 edges' in text, text.splitlines()[0])
    text = run('list')
    check('an entry that is no game device adds nothing', hid_ids(text) == [DS5])
    feeder('others 0')


def test_owner():
    global feeder
    for end in ('die', 'close'):
        connect(2)
        probe = Probe('hid', 0x054c, 0x0ce6, 10)
        feeder('buttons 0 4096', end)
        start = time.time()
        text = probe.finish()
        check(f'owner gone ({end}): neutral report, then unplugged', 'buttons 000008' in text and re.search('gone|read failed', text),
              f'{text}\nafter {time.time() - start:.2f} s')
        check(f'nothing left ({end})', hid_ids(run('list')) == [])
        feeder = Feeder()
        text = connect(0)
        check('a new bus with the same name is taken', hid_ids(text) == [XBOX] and 'xinput 0: packet' in text)


def test_latency():
    old = dict(extra={'READY_INPUT_BUS': None})  # the XInput path through HID, as with a physical pad
    for interval in (1000, 4000):
        reports = 4000000 // interval
        connect(0)
        for title, options, arguments in (('XInput on the bus', {}, ('xinput', 0, 6)),
                                          ('XInput through hidclass', old, ('xinput', 0, 6)),
                                          ('Xbox HID ReadFile', {}, ('hid', 0x045e, 0x028e, 6)),
                                          ('Xbox WM_INPUT', {}, ('raw', 6))):
            probe = Probe(*arguments, **options)
            time.sleep(0.5)
            feeder(f'stamp 0 {reports} {interval}')
            print(f'{title}, a report every {interval} us\n     ' + '\n     '.join(
                line for line in probe.finish().splitlines() + feeder.feedback() if 'latency' in line or 'consumed' in line or 'packets' in line))
        connect(2)
        for title, arguments in (('DualSense HID ReadFile', ('hid', 0x054c, 0x0ce6, 6)), ('DualSense WM_INPUT', ('raw', 6))):
            probe = Probe(*arguments)
            time.sleep(0.5)
            feeder(f'stamp 0 {reports} {interval}')
            print(f'{title}, a report every {interval} us\n     ' + '\n     '.join(
                line for line in probe.finish().splitlines() + feeder.feedback() if 'latency' in line or 'consumed' in line))
        sys.stdout.flush()


def test_echo():
    """A press, through a program that answers with rumble, and back."""
    connect(0)
    for load in (False, True):
        busy = [subprocess.Popen(['/usr/bin/yes'], stdout=subprocess.DEVNULL) for _ in range(10 if load else 0)]
        probe = Probe('echo', 0, 8)
        feeder('echo 0 1500')
        probe.finish()
        for process in busy:
            process.kill()
        line = next(line for line in feeder.feedback() if line.startswith('echo'))
        check(f'press -> game -> rumble, {"all cores busy" if load else "idle"}', int(line.split()[1]) >= 1490, line)


def test_service():
    """Simulated pad -> Ready's service -> bus -> Wine -> probe, and the feedback back to the pad."""
    global feeder
    if not args.service:
        return print('skipped, no --service')
    feeder('close')
    for identity, spec, actions, patterns in (
            (2, 'dualsense-usb,script=buttons', (('hid', 0x054c, 0x0ce6, 4), ('output', 0x054c, 0x0ce6)),
             (r'[1-9]\d* edges', 'motors 8080,4040 rgb 1122(33|99)')),
            (1, 'ds4-bt,script=circle', (('hid', 0x054c, 0x09cc, 2), ('output', 0x054c, 0x09cc)), ('motors 8080,4040 rgb 4455(66|99)',)),
            (0, 'xbox-bt,script=circle', (('xinput', 0, 2), ('rumble', 0, 0x8000, 0x4000)), (r'\d\d\d packets', 'motors 7fff,3fff')),
            (0, 'dualsense-bt,script=buttons', (('keystroke', 0, 3), ('rumble', 0, 0xffff, 0x2000)), ('key 5800', 'motors ffff,2020'))):
        service = subprocess.Popen([args.service, args.bus, str(identity), spec], stdin=subprocess.PIPE,
                                   stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        service.stdout.readline()
        text = wait_for(IDS[identity])
        results = [hid_ids(text) == [IDS[identity]]]
        text = '\n'.join(run(*action) for action in actions)
        time.sleep(0.5)
        text += '\n' + service.communicate('quit\n')[0]
        check(f'service, {spec} as {IDS[identity]}', all(results) and all(re.search(pattern, text) for pattern in patterns), text)
    feeder = Feeder()


def test_cost():
    connect(0)
    print('connected\n' + run('cost', 0) + '\nempty slot\n' + run('cost', 2))


tests = {name[5:]: function for name, function in list(globals().items()) if name.startswith('test_')}
try:
    for name in args.tests or tests:
        print(f'--- {name}')
        tests[name]()
finally:
    feeder.process.kill()
    subprocess.run([args.wineserver, '-k'], env=env)
print(f'{len(failures)} failures' + ''.join('\n  ' + name for name in failures))
sys.exit(bool(failures))
