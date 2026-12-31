#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Resident video and page composition via the mocked Vulkan Video queue and SwiftShader."""
import argparse
import math
import os
from pathlib import Path
import select
import struct
import subprocess
import tempfile
import time

HERE = Path(__file__).resolve().parent
ENGINE = HERE.parents[1]
# Width not divisible by four exercises UV byte packing and last-word padding.
W, H = 318, 178


def compile_client(sdk, work):
    client = work / 'mock-pages.dylib'
    driver = work / 'card-icd.dylib'
    flags = ['xcrun', 'clang++', '-std=c++20', '-O2', '-I', sdk / 'include', '-dynamiclib']
    subprocess.run([*flags, '-I', ENGINE / 'Host/DirectVulkan', HERE / 'tests/mock_pages.cpp', '-o', client], check=True)
    subprocess.run([*flags, '-fvisibility=hidden', ENGINE / 'LinuxWine/tests/video/card_icd.cpp', '-o', driver], check=True)
    return client, driver


def samples(high):
    data = subprocess.check_output(['ffmpeg', '-v', 'error', '-f', 'lavfi', '-i', f'testsrc2=s={W}x{H}:r=24',
                                    '-frames:v', '10', '-pix_fmt', 'yuv420p10le' if high else 'yuv420p',
                                    '-color_range', 'tv', '-c:v', 'libvpx-vp9', '-deadline', 'realtime', '-cpu-used', '8',
                                    '-lag-in-frames', '0', '-f', 'ivf', 'pipe:1'])
    pos = 32
    result = []
    while pos < len(data):
        size, = struct.unpack_from('<I', data, pos)
        pos += 12
        result.append(data[pos:pos + size])
        pos += size
    assert pos == len(data) and len(result) == 10
    return result


def digest(frame):
    h = 0xcbf29ce484222325
    for byte in frame.rstrip(b'\0'):
        h = (h ^ byte) * 0x100000001b3 & 0xffffffffffffffff
    return h


def ref(token, transfer, left=0, width=W):
    return struct.pack('<10f6I', left, 0, W, H, 0, 0, 4096, 2560, 0, 0, 0xffffffff, width, H, 0, transfer, 0) + token


def expected(raw, transfer, x, y, deep_output, mixed_hdr=False):
    high = transfer in (6, 7, 8, 9, 11)
    def code(i):
        if high:
            return (struct.unpack_from('<H', raw, 2 * i)[0] >> 6) / 4.
        return raw[i]
    uv = (H + y//2) * W + (x & ~1)
    l, u, v = (code(y * W + x) - 16)/219, (code(uv) - 128)/224, (code(uv + 1) - 128)/224
    s601, s709 = transfer in (5, 11), transfer in (4, 8)
    a, b, c, d = (1.402, .344136, .714136, 1.772) if s601 else (
        (1.5748, .187324, .468124, 1.8556) if s709 else (1.4746, .164553, .571353, 1.8814))
    clamp = lambda value: max(0., min(1., value))
    rgb = [clamp(n) for n in (l + a*v, l - b*u - c*v, l + d*u)]
    hdr = transfer in (6, 7, 12, 13)
    if transfer in (6, 12):
        def pq(signal):
            p = signal**(32 / 2523)
            return 10000 * (max(p - 3424/4096, 0) / (2413/128 - 2392/128*p))**(16384/2610)
        rgb = list(map(pq, rgb))
    elif hdr:
        hlg = lambda value: (math.exp((value - .55991073) / .17883277) + .28466892) / 12 if value > .5 else value**2 / 3
        scene = list(map(hlg, rgb))
        gain = 1000 * sum(a*b for a, b in zip(scene, (.2627, .6780, .0593)))**.2
        rgb = [gain*x for x in scene]
    else:
        rgb = [203*(x/4.5 if x < .081 else ((x+.099)/1.099)**(1/.45)) for x in rgb]
        if s601 or s709:
            r, g, b = rgb
            rgb = [.627404*r+.329283*g+.043313*b, .069097*r+.919540*g+.011363*b, .016391*r+.088013*g+.895596*b]
    if deep_output and (hdr or mixed_hdr):
        def encode(x):
            p = (min(x, 1000)/10000)**(2610/16384)
            return ((3424/4096 + 2413/128*p) / (1 + 2392/128*p))**(2523/32)
        return tuple(round(1023*encode(x)) for x in rgb)
    if not deep_output:
        r, g, b = rgb
        rgb = [1.660491*r-.587641*g-.07285*b, -.12455*r+1.1329*g-.00835*b, -.018151*r-.100579*g+1.11873*b]
        peak = max(rgb)/203
        if (hdr or mixed_hdr) and peak > .75:
            rgb = [x*(1-.25*math.exp(-4*(peak-.75)))/peak for x in rgb]
    gamma = lambda x: 1.055*x**(1/2.4)-.055 if x > .0031308 else 12.92*x
    return tuple(round((1023 if deep_output else 255)*gamma(clamp(x/203))) for x in rgb)


def verify(program, sdk, driver, folder):
    client, mock = compile_client(sdk, folder)
    clips = (samples(False), samples(True))
    output = folder / 'page.bin'
    log = folder / 'log'

    def exercise(deep):
        output.unlink(missing_ok=True)
        env = dict(PATH='/usr/bin:/bin', TMPDIR=str(folder), HOME=str(folder),
                   RASTER_TEST_ICD=str(mock), MOCK_VIDEO_ICD=str(driver), RASTER_TEST_OUTPUT=str(output),
                   MOCK_VIDEO_CODECS='vp9,av1,grain,h264,h265')
        if deep:
            env.update(READY_TEST_HDR='1', READY_TEST_SDR10='1')
        with log.open('wb') as errors, subprocess.Popen([program, sdk/'lib/libvulkan.1.dylib', client, '--resident'],
                stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=errors, env=env, cwd=folder) as task:
            def read(n):
                b = bytearray()
                deadline = time.monotonic() + 30
                while len(b) < n:
                    if not select.select([task.stdout], [], [], max(0, deadline - time.monotonic()))[0]:
                        task.kill()
                        raise TimeoutError(log.read_text())
                    chunk = os.read(task.stdout.fileno(), n-len(b))
                    assert chunk, log.read_text()
                    b.extend(chunk)
                return bytes(b)

            def send(kind, data, width=0):
                task.stdin.write(struct.pack('<III', width, kind, len(data)) + data)
                task.stdin.flush()
                if width:
                    return struct.unpack('<QQ', read(16))
                size, = struct.unpack('<I', read(4))
                assert size <= 32 << 20
                return read(size)

            def decode(stream, high, index):
                bitstream = clips[int(high)][index]
                return send(1, struct.pack('<Q6I', stream, 5 if high else 2, W, H, 0, int(not index), len(bitstream)) + bitstream)

            close = lambda stream: send(4, struct.pack('<Q', stream))
            paint = lambda data: send(H, data, W*2)
            tokens = [decode(i, i == 2, 0) for i in range(1,5)]
            assert all(len(t) == 16 and t != bytes(16) for t in tokens), log.read_text()
            assert len(set(tokens)) == 4 and not decode(5, False, 0)
            lo, hi = tokens[:2]
            # Complete a real shader dispatch before any explicit pixel read.
            assert paint(ref(lo, 4) + ref(hi, 6, W)) == (1, 1), log.read_text()
            assert close(2) == b'\1'
            raw = [send(2, t) for t in tokens[:2]]
            assert len(raw[0]) == W*H*3//2 and len(raw[1]) == W*H*3
            mixed = output.read_bytes()
            for i, transfer in enumerate((4, 6)):
                x, y = 41, 11
                wanted = expected(raw[i], transfer, x, y, deep, mixed_hdr=True)
                word, = struct.unpack_from('<I', mixed, 4*(y*2*W + W*i + x))
                found = tuple((word >> shift) & (1023 if deep else 255) for shift in ((0,10,20) if deep else (16,8,0)))
                assert all(abs(a-b) <= (3 if deep else 1) for a,b in zip(wanted,found)), (transfer, found, wanted)
            # Additional pictures must not overwrite an outstanding token.
            held = [lo] + [decode(1, False, i) for i in range(1,10)]
            assert len(set(held)) == 10 and all(len(t) == 16 for t in held), log.read_text()
            assert close(1) == b'\1' and send(2, lo) == raw[0] and send(2, hi) == raw[1]
            assert paint(ref(bytes(16), 4)) == (0, 0)
            assert paint(ref(lo, 6)) == (0, 0)
            assert paint(ref(hi, 5)) == (0, 0)
            assert paint(ref(lo, 4, width=W-2)) == (0, 0)
            assert paint(b''.join(ref(t, 4) for t in held[:9])) == (0, 0)
            assert paint(b''.join(ref(t, 4) for t in held[:8]))[0]
            assert paint(ref(lo, 4)*9)[0]
            for transfer in range(4, 14):
                high = transfer in (6, 7, 8, 9, 11)
                token = hi if high else lo
                assert paint(ref(token, transfer) + ref(token, transfer, W))[0], log.read_text()
                image = output.read_bytes()[-W*H*8:]
                assert len(image) == W*H*8
                for x,y in [(0,0), (17,15), (W-1,H-1), (W-2, H-2), (125, 99)]:
                    wanted = expected(raw[int(high)], transfer, x, y, deep)
                    word, = struct.unpack_from('<I', image, 4*(y*2*W + W + x))
                    found = tuple((word >> shift) & (1023 if deep else 255) for shift in ((0,10,20) if deep else (16,8,0)))
                    assert all(abs(a-b) <= (3 if deep else 1) for a,b in zip(wanted,found)), (transfer, x, y, found, wanted)
            assert send(3, lo) == b'\1' and not send(2, lo)
            assert paint(ref(lo, 4)) == (0, 0)
            assert paint(ref(hi, 7))[0]
            assert not send(1, bytes(32)) and not send(2, bytes(8)) and not send(42, b'')
            assert send(3, hi) == b'\1'
            for token in held[1:] + tokens[2:]:
                assert send(3, token) == b'\1'
            assert close(3) == close(4) == b'\1'
            if not deep:
                # The cap rejects a new picture rather than evicting an
                # outstanding lease. Releasing one makes room for a new ID.
                full = [decode(7, False, 0) for _ in range(32)]
                assert len(set(full)) == 32 and all(len(t) == 16 for t in full)
                assert not decode(7, False, 0)
                assert send(2, full[0]) == raw[0] and send(3, full[1]) == b'\1'
                assert len(decode(8, False, 0)) == 16
                # Deliberately leave outstanding frames for EOF cleanup.
            task.stdin.close()
            assert not task.wait(timeout=20), log.read_text()
        assert 'MOCK_ERROR' not in log.read_text() and 'errors=0 images=0 pools=0' in log.read_text(), log.read_text()

    exercise(False)
    exercise(True)
    print('Resident NV12/P010 passed: four streams, eight descriptors, ten color modes, late reads, release and refusal')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('program', 'vulkan', 'driver'):
        parser.add_argument('--' + name, type=Path, required=True)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(dir=args.program.resolve().parent) as work:
        verify(args.program.resolve(), args.vulkan.resolve(), args.driver.resolve(), Path(work))
