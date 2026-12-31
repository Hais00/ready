#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""The recorder of an external card's monitor (Engine/Host/Recording): offline checks and the card run.

Offline, the default. No card, no window, no network, no IOKit:

    python3 -B Scripts/test_recording.py --work NEW_DIR --sdk ENGINE_BUILD/vulkan --software-driver libvk_swiftshader.dylib

  * the Vulkan Video encoder against the strict mock driver of test_video.py. ffmpeg decodes its
    stream and every sample is compared;
  * the whole recorder with a stand-in encoder that loses nothing, the real scanout broker, a
    simulated monitor and programs with Vulkan devices of their own. Every sample of every
    picture is compared with what was on the monitor at that time, and the flips and requests of
    a game are counted with and without the recorder. Both taps, plain and with sanitizers;
  * the measurement of the card run below, with that monitor in place of a card;
  * the packaged program, its receipt and what an app takes.

  --libva DIR --libva-headers DIR   libva's source and its generated headers: RecorderVa.h is compared
  --amd-root DIR --sysroot DIR --linux-loader FILE
                                    also the real RADV and radeonsi VA driver on simulated cards,
                                    RDNA 1 to 4 and Vega and Polaris (Docs/RECORDING.md)
  --only NAME                       encoders, monitor, card, package or amd
  --keep                            print the folder and driver for ExternalCardRecorderTests

Card run, for the user or the lead only, announced first; never by an agent. It starts the
owner of an installed or built Ready.app that is not running, one small program that draws a
moving pattern on the card's monitor, and the recorder. It ends by itself in about half a
minute. Run it in the background, never interrupt it:

    python3 -B Scripts/test_recording.py --work NEW_DIR --sdk ENGINE_BUILD/vulkan \\
        --card 10de:1e07 --app Ready.app --connector DP-1 --query QUERY [--codec h264] [--encoder va]
"""
from __future__ import annotations

import argparse
from importlib.util import module_from_spec, spec_from_file_location
import json
import os
import plistlib
from pathlib import Path
import re
import select
import shutil
import socket as sockets
import struct
import subprocess
import sys
import tempfile
import threading
import time

ROOT = Path(__file__).resolve().parents[1]
RECORDING = ROOT / 'Engine/Host/Recording'
TESTS = RECORDING / 'tests'
DIRECT = ROOT / 'Engine/Host/DirectVulkan'
SHARED = ROOT / 'Engine/Backend/SharedLKL'
VIDEO = ROOT / 'Engine/Backend/tests/video'
MONITOR = ROOT / 'Engine/Host/DisplayLibrary/tests'
POLICY = ('(version 1) (allow default) (deny network-outbound (remote ip)) (deny network-inbound (local ip)) '
          '(deny iokit-open)')
PACKET = struct.Struct('<IHHIIIIIIQQ')
MAGIC = 0x52594452
START, STOP, FORMAT, PICTURE, END, ERROR = 1, 2, 16, 17, 18, 19
CODECS = {'h264': 1, 'hevc': 2}


def module(name, path):
    spec = spec_from_file_location(name, path)
    made = module_from_spec(spec)
    spec.loader.exec_module(made)
    return made


recorder = module('ready_recorder', RECORDING / 'build.py')


def require(condition, reason):
    if not condition:
        raise RuntimeError(reason)


def tool(name):
    found = shutil.which(name) or shutil.which(name, path='/opt/homebrew/bin:/usr/local/bin')
    require(found, f'{name} not found (the recorded streams are checked with the host ffmpeg)')
    return found


def run(*command, **options):
    done = subprocess.run([str(c) for c in command], capture_output=True, text=True, errors='replace', **options)
    require(not done.returncode, f'{Path(str(command[0])).name} failed ({done.returncode}):\n{done.stdout[-3000:]}{done.stderr[-3000:]}')
    return done.stdout


def offline(work, *command, env=None, timeout=300):
    base = dict(PATH='/usr/bin:/bin', HOME=str(work), TMPDIR=str(work) + '/', VK_LOADER_LAYERS_DISABLE='~all~')
    return subprocess.run(['/usr/bin/sandbox-exec', '-p', POLICY, *map(str, command)], env={**base, **(env or {})}, cwd=work,
                          capture_output=True, text=True, errors='replace', timeout=timeout)


def includes(sdk):
    return [item for path in (RECORDING, DIRECT, SHARED, VIDEO, MONITOR) for item in ('-I', path)] + ['-isystem', sdk / 'include']


def fields(line):
    return dict(part.split('=', 1) for part in re.findall(r'\w+=(?:"[^"]*"|\S+)', line))


def decode(stream, folder, kind):
    out = folder / (stream.name + '.decoded.nv12')
    run(tool('ffmpeg'), '-v', 'error', '-xerror', '-y', '-f', kind, '-i', stream, '-fps_mode', 'passthrough', '-f', 'rawvideo', '-pix_fmt', 'nv12', out)
    return out


# ---- the encoders alone -----------------------------------------------------------------------

def encoders(work, sdk, libva=None):
    """The Vulkan Video encoder over the mock driver, and the layout of the VA-API structures."""
    out = work / 'encoders'
    out.mkdir()
    build = lambda *a: run('clang', '-std=gnu11', '-O2', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter',
                           '-Wno-missing-field-initializers', *includes(sdk), '-dynamiclib', *a)
    build(TESTS / 'stand_in.c', '-o', out / 'libstandin.dylib')
    build(VIDEO / 'video_mock_icd.c', VIDEO / 'h264_pcm.c', '-o', out / 'libmock.dylib')
    sources = [RECORDING / name for name in recorder.SOURCES if name not in ('ReadyRecorder.cpp', 'RecorderPicture.cpp')]
    run('clang++', '-std=c++20', '-O1', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all', *recorder.WARNINGS, *includes(sdk),
        TESTS / 'encoder_check.cpp', *sources, '-o', out / 'encoder_check')
    results = []
    for width, height, slots in ((320, 176, 17), (310, 170, 2), (128, 72, 17), (1282, 722, 17)):
        stream = out / f'{width}x{height}.h264'
        done = offline(out, out / 'encoder_check', out / 'libstandin.dylib', out / 'libstandin.dylib', 'vulkan', 'h264', width, height, 12, stream,
                       env=dict(READY_TEST_ICD=str(out / 'libmock.dylib'), MOCK_VIDEO_ENCODE_SLOTS=str(slots)))
        require(not done.returncode and 'ENCODER passed' in done.stdout and 'MOCK_ERROR' not in done.stdout, done.stdout + done.stderr)
        wanted, had = Path(str(stream) + '.nv12').read_bytes(), decode(stream, out, 'h264').read_bytes()
        require(len(wanted) == width * height * 3 // 2 * 12 and wanted == had, f'{width}x{height}: ffmpeg decodes other pictures')
        results.append(dict(size=f'{width}x{height}', pictures=12, exact=True))
    # A driver without an encoder is not an error of the program: it says so, and VA-API is next.
    for way, words in (('vulkan', 'no video encoder'), ('va', 'no VA-API')):
        none = offline(out, out / 'encoder_check', out / 'libstandin.dylib', out / 'libstandin.dylib', way, 'h264', 320, 176, 1, out / 'none',
                       env=dict(READY_TEST_ICD=str(out / 'libmock.dylib'), MOCK_VIDEO_NO_ENCODE='1'))
        require(none.returncode == 3 and words in none.stdout, none.stdout + none.stderr)
    if libva:
        said = []
        for flags in ([], ['-DREADY_VA_HEADERS', *[item for path in libva for item in ('-isystem', path)]]):
            run('clang++', '-std=c++20', *includes(sdk), *flags, TESTS / 'va_layout.cpp', '-o', out / 'va_layout')
            said.append(run(out / 'va_layout'))
        require(said[0] == said[1] and said[0].count('\n') > 100, 'RecorderVa.h differs from libva')
        results.append(dict(va_layout_lines=said[0].count('\n')))
    print('ok encoders: exact over the mock driver' + (', VA-API layouts equal to libva' if libva else ''), flush=True)
    return results


# ---- the recorder with a simulated monitor ----------------------------------------------------

def build_monitor(out, sdk, driver, sanitize=()):
    (out / 'app/MacOS').mkdir(parents=True)
    (out / 'app/Frameworks').mkdir()
    pcm = out / 'pcm.o' # the stand-in's arithmetic is not what the sanitizers look at
    run('clang', '-std=gnu11', '-O2', *includes(sdk), '-c', VIDEO / 'h264_pcm.c', '-o', pcm)
    recorder.compile_program(out / 'app/MacOS/ReadyRecorder', sdk / 'include', more=(TESTS / 'RecorderTestEncoder.cpp', pcm),
                             extra=['-DREADY_RECORDER_TEST', '-I', str(VIDEO), '-g', *sanitize])
    for name, target in (('Scanout', 'broker'), ('Pages', 'pages')):
        run('clang', '-std=gnu11', '-O2', *includes(sdk), '-c', SHARED / f'{name}.c', '-o', out / f'{target}.o')
    run('clang', '-std=gnu11', '-O2', *includes(sdk), '-dynamiclib', MONITOR / 'scanout_cpu.c', '-o', out / 'app/Frameworks/ReadyGPUClient.dylib')
    (out / 'app/Frameworks/libvulkan.1.dylib').symlink_to((sdk / 'lib/libvulkan.1.dylib').resolve(strict=True))
    run('clang++', '-std=c++20', '-O2', *includes(sdk), MONITOR / 'scanout_game.cpp', '-o', out / 'app/MacOS/game')
    run('clang++', '-std=c++20', '-O2', '-g', *includes(sdk), TESTS / 'recording_monitor.cpp', out / 'broker.o', out / 'pages.o', pcm, '-o', out / 'monitor')
    (out / 'none').touch()
    (out / 'game.txt').write_text('\n'.join(map(str, (out / 'app/MacOS/game', out / 'app/Frameworks/libvulkan.1.dylib',
                                                      out / 'app/Frameworks/ReadyGPUClient.dylib', out / 'none'))))
    return dict(READY_TEST_ICD=str(driver), READY_TEST_GAME=(out / 'game.txt').read_text())


def monitor(work, sdk, driver, sanitize=True):
    """Every program that can have the monitor, every change of it, and a game's flips beside a recorder."""
    results = []
    builds = dict(plain=(), address=('-fsanitize=address,undefined', '-fno-sanitize-recover=all'), thread=('-fsanitize=thread',))
    for name, flags in builds.items():
        if flags and not sanitize:
            continue
        out = work / ('monitor-' + name)
        out.mkdir()
        env = build_monitor(out, sdk, driver, flags)
        for tap in ('convert', 'copy'):
            # Into a file, not a pipe that a program left behind would keep open.
            log = out / f'{tap}.log'
            with log.open('w') as said:
                status = subprocess.run(['/usr/bin/sandbox-exec', '-p', POLICY, out / 'monitor', out / 'app/MacOS/ReadyRecorder', tap, out], cwd=out,
                                        env=dict(env, PATH='/usr/bin:/bin', HOME=str(out), TMPDIR=str(out) + '/', VK_LOADER_LAYERS_DISABLE='~all~'),
                                        stdin=subprocess.DEVNULL, stdout=said, stderr=subprocess.STDOUT, timeout=400).returncode
            text = log.read_text(errors='replace')
            require(not status and f'RECORD tap={tap} passed' in text and 'Sanitizer' not in text, f'{name} {tap} ({status}), see {log}:\n{text[-3000:]}')
            beside = [fields(line) for line in text.splitlines() if ' beside=' in line]
            # The harness has judged each row. A refresh missed now and then is the Mac's scheduling, so
            # what counts is the sum: with a recorder, and without one before and after.
            late = [sum(int(row[key]) for row in beside) for key in ('late', 'late_before', 'late_after')]
            print(f'   {name} {tap}: missed refreshes of {180 * len(beside)}: {late[0]} recorded, {late[1]} before, {late[2]} after', flush=True)
            results.append(dict(build=name, tap=tap, beside=beside))
            if name == 'plain':
                stream = out / f'session-{tap}.h264'
                size = decode(stream, out, 'h264').stat().st_size
                require(size % (640 * 360 * 3 // 2) == 0 and size > 100 * 640 * 360 * 3 // 2, 'ffmpeg does not decode the session')
    print(f'ok monitor: every sample of every picture, both taps, {len(results) // 2} builds', flush=True)
    return results


# ---- the card run and its rehearsal -----------------------------------------------------------

class Stream:
    """Ready's end of a recording, like StreamPictureSource.swift."""

    def __init__(self):
        self.mine, self.theirs = sockets.socketpair(sockets.AF_UNIX, sockets.SOCK_STREAM)
        self.sets, self.pictures, self.formats, self.data, self.error, self.ended = b'', [], [], [], None, False

    def send(self, kind, width=0, height=0, codec=0, duration=0, payload=b''):
        self.mine.sendall(PACKET.pack(MAGIC, 1, kind, 0, codec, width, height, len(payload), 0, 0, duration) + payload)

    def exactly(self, count):
        parts = bytearray()
        while len(parts) < count:
            part = self.mine.recv(count - len(parts))
            if not part:
                return None
            parts += part
        return bytes(parts)

    def read(self):
        while (head := self.exactly(PACKET.size)) is not None:
            magic, version, kind, flags, codec, width, height, size, _, pts, _ = PACKET.unpack(head)
            require(magic == MAGIC and version == 1, 'not a recording packet')
            payload = self.exactly(size) if size else b''
            if kind == FORMAT:
                self.formats.append((codec, width, height))
                self.sets = payload
                self.data.append(payload)
            elif kind == PICTURE:
                self.pictures.append((pts, flags, size))
                self.data.append((self.sets if flags & 1 and len(self.pictures) > 1 else b'') + payload)
            elif kind == ERROR:
                self.error = payload.decode(errors='replace')
            elif kind == END:
                self.ended = True


def line_of(pipe, wanted, seconds):
    """The first line of `pipe` that starts with one of the words. The driver may print others."""
    limit, held = time.monotonic() + seconds, b''
    while (left := limit - time.monotonic()) > 0 and select.select([pipe], [], [], left)[0]:
        byte = os.read(pipe.fileno(), 1)
        if not byte:
            break
        if byte != b'\n':
            held += byte
            continue
        text, held = held.decode(errors='replace'), b''
        if text.startswith(wanted):
            return text
    return None


def measure(out, start, codec, seconds):
    """`start(role, stdin)` starts the pattern ('game') or the recorder. The flips of the pattern
    alone, the same with a recording, and the stream in `out`."""
    pattern = start('game', subprocess.PIPE)
    def flips():
        pattern.stdin.write(b'count\n')
        pattern.stdin.flush()
        said = line_of(pattern.stdout, 'PLAYER count=', 10)
        require(said, 'the pattern does not answer')
        return int(said.split('=')[1]), time.monotonic()
    def rate(during):
        (a, begin), _, (b, end) = flips(), time.sleep(during), flips()
        return (b - a) / (end - begin)
    pattern.stdin.write(b'move\n')
    pattern.stdin.flush()
    time.sleep(2)
    result = dict(flips_per_second_alone=round(rate(seconds), 2))
    stream = Stream()
    task = start('recorder', stream.theirs)
    stream.theirs.close()
    said = line_of(task.stdout, ('ready ', 'absent', 'error '), 40)
    result['recorder'] = said
    if said and said.startswith('ready '):
        width, height = map(int, said.split()[1:3])
        reader = threading.Thread(target=stream.read, daemon=True)
        reader.start()
        stream.send(START, width, height, CODECS[codec])
        limit = time.monotonic() + 10
        while not stream.pictures and not stream.error and time.monotonic() < limit:
            time.sleep(0.01)
        begin = len(stream.pictures), time.monotonic()
        result['flips_per_second_recording'] = round(rate(seconds), 2)
        result['pictures_per_second'] = round((len(stream.pictures) - begin[0]) / (time.monotonic() - begin[1]), 2)
        asked = time.monotonic()
        stream.send(STOP)
        reader.join(5)
        result['end_seconds'] = round(time.monotonic() - asked, 3)
        times = [p[0] for p in stream.pictures]
        result.update(size=[width, height], pictures=len(times), keys=sum(p[1] & 1 for p in stream.pictures), ended=stream.ended,
                      skipped_before=sum(p[1] >> 1 & 1 for p in stream.pictures), error=stream.error, formats=stream.formats,
                      ordered=times == sorted(set(times)), megabits_per_second=round(
                          sum(p[2] for p in stream.pictures) * 8e3 / max(times[-1] - times[0], 1), 2) if len(times) > 1 else 0)
        result['flips_per_second_after'] = round(rate(min(seconds, 3)), 2)
        (out / 'stream').write_bytes(b''.join(stream.data))
    stream.mine.close()
    result['recorder_exit'] = task.wait(30)
    pattern.stdin.write(b'quit\n')
    pattern.stdin.close()
    result['pattern_exit'] = pattern.wait(30)
    return result


def look(out, result):
    """The stream through the host's ffmpeg: its description, and the pattern in its pictures.
    scanout_game.cpp draws red x+5n, green y+n, blue x^y for its picture n, all modulo 256."""
    import numpy
    codec, width, height = result['formats'][0]
    kind = {1: 'h264', 2: 'hevc'}[codec]
    probe = json.loads(run(tool('ffprobe'), '-v', 'error', '-f', kind, '-count_frames', '-show_streams', '-of', 'json', out / 'stream'))['streams'][0]
    result['stream'] = {key: probe.get(key) for key in ('codec_name', 'profile', 'level', 'width', 'height', 'color_range', 'color_space',
                                                        'color_transfer', 'color_primaries', 'has_b_frames', 'nb_read_frames')}
    raw, frame = decode(out / 'stream', out, kind), width * height * 3 // 2
    with raw.open('rb') as f:
        count = raw.stat().st_size // frame
        f.seek(frame * (count - 1))
        luma = numpy.frombuffer(f.read(width * height), numpy.uint8).reshape(height, width).astype(float)
    x, y = numpy.meshgrid(numpy.arange(width), numpy.arange(height))
    def pattern(n, step):
        r, g, b = (x[::step, ::step] + 5 * n) % 256, (y[::step, ::step] + n) % 256, (x[::step, ::step] ^ y[::step, ::step]) & 255
        return 16 + 219 / 255 * (0.2126 * r + 0.7152 * g + 0.0722 * b)
    error = lambda n, step: float(numpy.mean((luma[::step, ::step] - pattern(n, step)) ** 2))
    best = min(range(256), key=lambda n: error(n, 16))
    result['luma_psnr'] = round(10 * float(numpy.log10(255 ** 2 / max(error(best, 1), 1e-9))), 2)
    result['frames_decoded'] = count
    raw.unlink()


def verdict(result, tolerance):
    """What must hold for a recording, and what must not have changed for the pattern."""
    checks = {'the recorder is ready': (result.get('recorder') or '').startswith('ready '),
              'the stream ended in order': result.get('ended') is True and not result.get('error') and result.get('end_seconds', 9) < 2}
    if 'stream' in result:
        about = result['stream']
        alone, beside = result['flips_per_second_alone'], result['flips_per_second_recording']
        checks.update({
            'the pattern flips as often as without': beside >= alone * (1 - tolerance),
            'pictures in order, all decoded': result['ordered'] and result['frames_decoded'] == result['pictures'] > 10,
            'at least 9 of 10 pictures recorded': result['pictures_per_second'] >= 0.9 * min(beside, 60),
            'size': [about['width'], about['height']] == list(result['formats'][0][1:]) == result['size'],
            'BT.709, limited range': (about['color_range'], about['color_space'], about['color_transfer'], about['color_primaries']) ==
                                     ('tv', 'bt709', 'bt709', 'bt709'),
            'no reordering': not about['has_b_frames'],
            'the picture is the one on the monitor': result['luma_psnr'] >= 30,
        })
    return checks


def rehearse(work, sdk, driver):
    """The card run with the simulated monitor in place of the owner of a card."""
    out = work / 'card'
    out.mkdir()
    env = build_monitor(out, sdk, driver)
    folder = tempfile.mkdtemp(prefix='ready-record-', dir='/tmp') # sun_path is short
    address = folder + '/m'
    service = subprocess.Popen([out / 'monitor', 'serve', address], env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE)
    try:
        require(line_of(service.stdout, 'SERVE ready', 20), 'the simulated monitor')
        def start(role, stdin):
            rank = dict(game='2', recorder='16')[role]
            command = env['READY_TEST_GAME'].split('\n') if role == 'game' else [out / 'app/MacOS/ReadyRecorder']
            return subprocess.Popen(command, stdin=stdin, stdout=subprocess.PIPE, stderr=(out / f'{role}.log').open('w'),
                                    env=dict(READY_TEST_SCANOUT=address, READY_TEST_RANK=rank, READY_TEST_ICD=str(driver), READY_RECORDER_ENCODER='test'))
        result = measure(out, start, 'h264', 2)
    finally:
        service.stdin.close()
        service.wait(30)
        shutil.rmtree(folder)
    look(out, result)
    # The stand-in writes the limited range without saying so, as the standard allows: unspecified.
    checks = {name: passed for name, passed in verdict(result, 0.05).items() if not name.startswith('BT.709')}
    require(all(checks.values()), f'{checks}\n{result}')
    print('ok card: the measurement of the card run, rehearsed', flush=True)
    return result


def state(query, card):
    data = subprocess.check_output([query], text=True, timeout=10)
    devices = re.findall(rf"\b{re.escape(card)}\s+endpoint=0x[0-9a-f]+ open=(\d+) generation=\d+ quarantined=(\d+)",
                         data, re.I)
    if len(devices) != 1:
        raise RuntimeError("The requested adapter was not uniquely enumerated")
    return tuple(map(int, devices[0]))


def pci_registry_id(vendor, device):
    pending = plistlib.loads(subprocess.check_output(
        ["/usr/sbin/ioreg", "-a", "-l", "-r", "-c", "IOPCIDevice"], timeout=15))
    matches = set()
    while pending:
        node = pending.pop()
        pending.extend(node.get("IORegistryEntryChildren", []))
        if (node.get("vendor-id") == vendor.to_bytes(4, "little") and
                node.get("device-id") == device.to_bytes(4, "little")):
            matches.add(node.get("IORegistryEntryID"))
    if len(matches) != 1 or None in matches:
        raise RuntimeError("No unique PCI provider for the requested adapter")
    return matches.pop()


def card(work, args):
    """One owner, the pattern and the recorder, on the card. Nothing here is stopped with a signal."""
    vendor, device = (int(part, 16) for part in args.card.split(':'))
    opened, quarantined = state(args.query, args.card)
    require(not opened and not quarantined, f'The card is busy or quarantined (open={opened} quarantined={quarantined}). Nothing was started')
    pci = pci_registry_id(vendor, device)
    # The owner starts only programs of its own app: a private copy gets the pattern.
    app = work / 'Ready.app'
    run('/bin/cp', '-cR' if args.app.stat().st_dev == work.stat().st_dev else '-R', args.app.resolve(), app)
    contents = app / 'Contents'
    pattern = contents / 'MacOS/ReadyRecorderPattern'
    run('clang++', '-std=c++20', '-O2', '-mmacosx-version-min=11.0', *includes(args.sdk), MONITOR / 'scanout_game.cpp', *recorder.LINK, '-o', pattern)
    if args.recorder:
        shutil.copy2(recorder.verify(args.recorder)[0], contents / 'MacOS/ReadyRecorder')
    for path in ('MacOS/ReadyEngine', 'MacOS/ReadyRecorder', 'Helpers/ReadyGPUOwner', 'Frameworks/ReadyGPUClient.dylib', 'Frameworks/libvulkan.1.dylib'):
        require((contents / path).is_file(), f'{args.app} has no {path}')
    folder = Path(tempfile.mkdtemp(prefix='ready-record-', dir='/private/tmp'))
    address = folder / 'gpu.sock'
    env = dict(PATH='/usr/bin:/bin', HOME=str(work), TMPDIR=str(work) + '/', READY_SHARED_QUIET='1')
    (work / 'none').touch()
    result = {}
    print(f'recording on {args.card} {args.connector}: about {4 * args.seconds + 15:.0f} seconds', flush=True)
    log = (work / 'private-service.log').open('wb')
    service = subprocess.Popen([contents / 'MacOS/ReadyEngine', '--gpu-service', address], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=log,
                               env=dict(env, READY_LINUX_GPU_PCI_ID=str(pci), READY_LINUX_GPU_VENDOR='nvidia' if vendor == 0x10de else 'amd',
                                        READY_DISPLAY_CONNECTOR=args.connector))
    try:
        require(line_of(service.stdout, 'RK_SERVICE ready', 90), f'The owner of the card did not start, see {work}/private-service.log')
        threading.Thread(target=lambda: log.write(service.stdout.read()), daemon=True).start()
        def start(role, stdin):
            program = [contents / 'MacOS/ReadyRecorder'] if role == 'recorder' else [
                pattern, contents / 'Frameworks/libvulkan.1.dylib', contents / 'Frameworks/ReadyGPUClient.dylib', work / 'none']
            more = {'READY_RECORDER_ENCODER': args.encoder} if args.encoder and role == 'recorder' else {}
            return subprocess.Popen([contents / 'Helpers/ReadyGPUOwner', '--join', address, role, *program], stdin=stdin, stdout=subprocess.PIPE,
                                    stderr=(work / f'private-{role}.log').open('w'), env=dict(env, **more))
        result = measure(work, start, args.codec, args.seconds)
    finally:
        service.stdin.close() # as when Ready ends: the owner lets its programs go and frees the card
        result['owner_exit'] = service.wait()
        shutil.rmtree(folder, ignore_errors=True)
    if result.get('formats') and result.get('pictures', 0) > 1:
        look(work, result)
    text = (work / 'private-service.log').read_text(errors='replace')
    scanout = [fields(line) for line in text.splitlines() if line.startswith('RK_SCANOUT ')]
    result['scanout'] = [row for row in scanout if {'flips', 'torn', 'watched'} & row.keys()]
    result['recorder_says'] = [line for line in (work / 'private-recorder.log').read_text(errors='replace').splitlines() if line.startswith('READY_RECORDER')] \
        if (work / 'private-recorder.log').exists() else []
    result['released'] = text.count('openpci_released=1')
    opened, quarantined = state(args.query, args.card)
    (work / 'result.json').write_text(json.dumps(result, indent=2) + '\n')
    checks = verdict(result, 0.02)
    checks['the owner freed the card'] = not result['owner_exit'] and result['released'] == 1 and not opened and not quarantined
    for line in result['recorder_says']:
        print(line)
    print(json.dumps({key: value for key, value in result.items() if key != 'recorder_says'}))
    for name, passed in checks.items():
        print('ok  ' if passed else 'FAIL', name)
    print(f"RECORDING {args.card} {'passed' if all(checks.values()) else 'FAILED'}: {result.get('recorder')}", flush=True)
    return all(checks.values())


# ---- the packaged program ---------------------------------------------------------------------

def package(work, sdk):
    out = work / 'package'
    recorder.build(out, sdk / 'include')
    program, receipt = recorder.verify(out)
    symbols = run('nm', program)
    require('openTestEncoder' not in symbols, 'the stand-in encoder is in the packaged program')
    sys.path.insert(0, str(ROOT / 'Scripts'))
    import build_ready
    app = work / 'Fake.app'
    for name in ('MacOS/none', 'Helpers/ReadyGPUOwner', 'Frameworks/ReadyGPUClient.dylib', 'Frameworks/libvulkan.1.dylib'):
        path = app / 'Contents' / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(b'')
    inventory = app / build_ready.INVENTORY
    inventory.parent.mkdir(parents=True)
    inventory.write_text('{"files": []}')
    build_ready.install_recorder(app, out, '-')
    installed = app / 'Contents/MacOS/ReadyRecorder'
    run('/usr/bin/codesign', '--verify', '--strict', installed)
    require([row['path'] for row in json.loads(inventory.read_text())['files']] == ['ReadyRecorder.json'], 'the receipt is not in the inventory')
    # Outside an owner it says so and ends: nothing is opened.
    alone = offline(out, program)
    require(alone.returncode == 1 and alone.stdout.startswith('error '), alone.stdout + alone.stderr)
    receipt.write_text(receipt.read_text().replace('"schema": 1', '"schema": 2'))
    try:
        recorder.verify(out)
    except ValueError:
        pass
    else:
        raise RuntimeError('a wrong receipt was accepted')
    print('ok package: program, receipt, signature', flush=True)


# ---- AMD's real drivers on simulated cards -----------------------------------------------------

# Kernel tables of Linux 7.3.8: H.264 up to 4096x4096 everywhere, HEVC up to 8192x4352 from RDNA 2 on.
VCN = ('renoir', 'navi10', 'navi21', 'rembrandt', 'navi31', 'navi33', 'phoenix', 'strix1', 'gfx1201')
VCE = ('polaris10', 'vega10')
SIZES = ((1920, 1080), (3840, 2160), (5120, 1440), (640, 360), (128, 72))


def amd(work, sdk, root, sysroot, loader):
    """RADV and the radeonsi VA driver of the engine build, over Mesa's amdgpu_noop_drm_shim with the
    video unit of each card. The simulated card finishes every command and writes nothing: this
    checks sessions, parameter sets and commands, not pictures."""
    out = work / 'amd'
    guest = out / 'root'
    for path in (guest / 'va', out / 'obj', out / 'tmp', out / 'shm', *(guest / name for name in ('tmp', 'dev', 'proc', 'sys', 'etc', 'out', 'usr'))):
        path.mkdir(parents=True, exist_ok=True)
    llvm = Path('/opt/homebrew/opt/llvm/bin')
    lld = '--ld-path=' + tool('ld.lld')
    gcc = max((sysroot / 'usr/lib/gcc/aarch64-linux-gnu').iterdir(), key=lambda path: int(path.name))
    target = ['--target=aarch64-linux-gnu', f'--sysroot={sysroot}', f'--gcc-install-dir={gcc}']
    mesa, built = root / 'radv/mesa/src', root / 'radv/mesa-build'
    command = next(c['command'] for c in json.loads((built / 'compile_commands.json').read_text()) if c['file'].endswith('util/os_file.c'))
    flags = [part for part in command.split() if part.startswith(('-D', '-I', '-std', '-f')) and 'visibility=hidden' not in part]
    objects = []
    for source in (mesa / 'drm-shim/device.c', mesa / 'drm-shim/drm_shim.c', TESTS / 'radv_card.c', mesa / 'amd/common/amdgpu_devices.c'):
        objects.append(out / 'obj' / (source.name + '.o'))
        run(llvm / 'clang', *target, '-O2', '-w', *[f.replace('\\"', '"') for f in flags], '-I', mesa / 'amd', '-I', mesa / 'amd/common', '-I', mesa,
            '-c', source, '-o', objects[-1], cwd=built)
    shim = guest / 'libamdgpu_noop_drm_shim.so'
    run(llvm / 'clang', *target, lld, '-shared', f'-Wl,-soname,{shim.name}', '-static-libgcc', '-o', shim, *objects,
        *[built / f'src/{name}' for name in ('util/libmesa_util.a', 'util/libmesa_util_simd.a', 'util/blake3/libblake3.a', 'c11/impl/libmesa_util_c11.a')],
        root / 'radv/prefix/lib/libdrm.a', root / 'radv/prefix/lib/libz.a', '-lm', '-ldl', '-lpthread')
    more = [*includes(sdk), '-include', TESTS / 'linux.h', '-Wall', '-Wno-missing-field-initializers']
    run(llvm / 'clang', *target, lld, '-O2', '-fPIC', '-shared', *more, TESTS / 'stand_in.c', '-o', guest / 'libstandin.so', '-ldl')
    sources = [RECORDING / name for name in recorder.SOURCES if name not in ('ReadyRecorder.cpp', 'RecorderPicture.cpp')]
    # The loader hands on no environment: the shim is a needed library, before every other one.
    run(llvm / 'clang++', *target, lld, '-std=c++20', '-O1', '-static-libstdc++', '-static-libgcc', '-Wl,-rpath,/', '-Wl,--no-as-needed', shim,
        '-Wl,--as-needed', *more, TESTS / 'encoder_check.cpp', *sources, '-o', guest / 'encoder_check', '-ldl', '-lpthread')
    shutil.copy2(root / 'radv/libvulkan_radeon.so', guest)
    for library in (root / 'vaapi/out').iterdir():
        shutil.copy2(library, guest / 'va' / library.name)
    shutil.copy2(guest / 'va/libgallium_drv_video.so', guest / 'va/radeonsi_drv_video.so')
    (guest / 'lib/aarch64-linux-gnu').mkdir(parents=True)
    (guest / 'usr/lib').symlink_to('../lib')
    for name in ('ld-linux-aarch64.so.1', 'libc.so.6', 'libm.so.6', 'libdl.so.2', 'libpthread.so.0', 'librt.so.1', 'libgcc_s.so.1', 'libstdc++.so.6'):
        found = next((path for path in sysroot.rglob(name) if path.is_file()), None)
        if found:
            shutil.copy2(found.resolve(), guest / 'lib/aarch64-linux-gnu' / name)
    shutil.copy2(guest / 'lib/aarch64-linux-gnu/ld-linux-aarch64.so.1', guest / 'lib/ld-linux-aarch64.so.1')

    def encode(chip, way, codec, width, height, *environment):
        name = f'{chip}-{way}-{codec}-{width}x{height}'
        done = offline(out, loader, guest, '/encoder_check', f'AMDGPU_GPU_ID={chip}', 'READY_TEST_NOOP=1', 'READY_TEST_ICD=/libvulkan_radeon.so',
                       'RADV_EXPERIMENTAL=video_encode,video_decode', 'LIBVA_DRIVERS_PATH=/va', *environment, '/libstandin.so', '/libstandin.so',
                       way, codec, width, height, 6, f'/tmp/{name}', env=dict(LKD_HOST_TMP=str(out / 'tmp'), LKD_HOST_SHM=str(out / 'shm')))
        about = next((fields(line) for line in done.stdout.splitlines() if line.startswith('ENCODER name=')), {})
        return done, about, out / 'tmp' / name

    results = []
    for chip, way, codec in [(c, 'vulkan', k) for c in VCN for k in CODECS] + [(c, 'va', 'h264') for c in (*VCE, *VCN)]:
        for width, height in SIZES:
            done, about, stream = encode(chip, way, codec, width, height)
            require(not done.returncode and 'ENCODER passed' in done.stdout, f'{chip} {way} {codec} {width}x{height}:\n{done.stdout}{done.stderr}')
            w, h = map(int, about['size'].split('x'))
            # What a card's H.264 cannot do goes to HEVC, or is made smaller with the same shape.
            whole = width <= 4096 or (way == 'vulkan' and chip not in ('renoir', 'navi10'))
            require((w, h) == (width, height) if whole else (w == 4096 and h == 1152), f'{chip} {way} {codec}: {about}')
            sets = subprocess.run([tool('ffmpeg'), '-v', 'trace', '-f', 'h264' if about['codec'] == '1' else 'hevc', '-i', stream, '-c', 'copy',
                                   '-bsf:v', 'trace_headers', '-f', 'null', '-'], capture_output=True, text=True, errors='replace').stderr
            first = lambda key: next(iter(re.findall(rf'\b{key}\b.* = (\d+)$', sets, re.M)), None)
            require([first(k) for k in ('colour_primaries', 'transfer_characteristics', 'matrix_coefficients', 'video_full_range_flag')] ==
                    ['1', '1', '1', '0'], f'{chip} {way} {codec}: color description')
            results.append(dict(card=chip, way=way, asked=codec, size=about['size'], coded=about['coded'], name=about['name'].strip('"')))
    # What a card or its firmware cannot do is a reason, not a failure.
    for chip, way, environment, words in (('vega10', 'vulkan', (), 'no video encoder'), ('navi21', 'vulkan', ('AMDGPU_VCN_FIRMWARE=1', 'RADV_EXPERIMENTAL='),
                                          'no video encoder'), ('vega10', 'va', ('AMDGPU_VCN_FIRMWARE=30',), 'no H.264 encoder')):
        done, _, _ = encode(chip, way, 'h264', 1920, 1080, *environment)
        require(done.returncode and words in done.stdout, f'{chip} {way}:\n{done.stdout}{done.stderr}')
    print(f'ok amd: {len(results)} sessions on {len(VCN)} cards with VCN and {len(VCE)} with VCE, real drivers, no pictures', flush=True)
    return results


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--work', type=Path, required=True, help='a new folder')
    parser.add_argument('--sdk', type=Path, required=True, help='Engine/Vulkan output (include/, lib/)')
    parser.add_argument('--software-driver', type=Path, help='libvk_swiftshader.dylib')
    parser.add_argument('--libva', type=Path, help='libva source folder')
    parser.add_argument('--libva-headers', type=Path, help='include folder with va_version.h')
    parser.add_argument('--amd-root', type=Path, help='folder with radv/ (mesa, mesa-build, prefix, libvulkan_radeon.so) and vaapi/out')
    parser.add_argument('--sysroot', type=Path, help='Linux aarch64 sysroot with GCC')
    parser.add_argument('--linux-loader', type=Path, help='ready-lkd-arm64')
    parser.add_argument('--only', choices=('encoders', 'monitor', 'card', 'package', 'amd'), action='append')
    parser.add_argument('--keep', action='store_true')
    parser.add_argument('--card', metavar='VENDOR:DEVICE', help='the card run, for example 10de:1e07 or 1002:687f')
    parser.add_argument('--app', type=Path, help='Ready.app with the owner of the card and ReadyRecorder')
    parser.add_argument('--recorder', type=Path, help='output of Engine/Host/Recording/build.py, for an app without it')
    parser.add_argument('--connector', help='the monitor, for example DP-1')
    parser.add_argument('--query', type=Path, help='existing read-only query_openpci_gpus tool')
    parser.add_argument('--codec', choices=CODECS, default='hevc', help='what Ready would ask for')
    parser.add_argument('--encoder', choices=('vulkan', 'va'), help='only this way to the encoder')
    parser.add_argument('--seconds', type=float, default=5, help='of each measurement')
    args = parser.parse_args()
    work, args.sdk = args.work.resolve(), args.sdk.resolve(strict=True)
    if args.card:
        if not (args.app and args.connector and args.query):
            parser.error('--card needs --app, --connector and --query')
        work.mkdir(mode=0o700)
        args.work = work
        raise SystemExit(0 if card(work, args) else 1)
    chosen = args.only or ['encoders', 'monitor', 'card', 'package', *(['amd'] if args.amd_root else [])]
    if {'monitor', 'card'} & set(chosen) and not args.software_driver:
        parser.error('Give --software-driver')
    if 'amd' in chosen and not (args.amd_root and args.sysroot and args.linux_loader):
        parser.error('Give --amd-root, --sysroot and --linux-loader')
    work.mkdir(mode=0o700)
    driver = args.software_driver.resolve(strict=True) if args.software_driver else None
    record = dict(schema=1, physical_card=False)
    if 'encoders' in chosen:
        record['encoders'] = encoders(work, args.sdk, (args.libva.resolve(), args.libva_headers.resolve()) if args.libva and args.libva_headers else None)
    if 'card' in chosen:
        record['card'] = rehearse(work, args.sdk, driver)
    if 'monitor' in chosen:
        record['monitor'] = monitor(work, args.sdk, driver)
    if 'package' in chosen:
        package(work, args.sdk)
    if 'amd' in chosen:
        record['amd'] = amd(work, args.sdk, args.amd_root.resolve(), args.sysroot.resolve(), args.linux_loader.resolve())
    (work / 'result.json').write_text(json.dumps(record, indent=2) + '\n')
    if args.keep and driver:
        print(f'READY_TEST_RECORDER={work}/monitor-plain READY_TEST_ICD={driver}')


if __name__ == '__main__':
    main()
