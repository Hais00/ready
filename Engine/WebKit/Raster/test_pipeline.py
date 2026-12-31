#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Gate presentation on SwiftShader and verify bounded delivery and decoder lifetimes."""
import argparse
import os
from pathlib import Path
import select
import struct
import subprocess
import tempfile
import time

from test_raster import draw, packet
from test_resident import compile_client, expected, ref, samples, W, H


def test(args, folder):
    client, mock = compile_client(args.vulkan, folder)
    command = [args.program, args.vulkan / 'lib/libvulkan.1.dylib', client, '--pipelined']
    output = folder / 'output'
    gate = folder / 'gate'
    log = folder / 'log'
    env = dict(PATH='/usr/bin:/bin', TMPDIR=str(folder), HOME=str(folder),
               RASTER_TEST_ICD=str(args.driver), RASTER_TEST_GATE=str(gate),
               RASTER_TEST_OUTPUT=str(output), READY_RASTER_TIMING='1')
    env_video = dict(env, RASTER_TEST_ICD=str(mock), MOCK_VIDEO_ICD=str(args.driver),
                     MOCK_VIDEO_CODECS='vp9,av1,grain,h264,h265')

    def request(i, width, height, payload):
        return struct.pack('<Q', i) + packet(width, height, payload)

    def send(data):
        task.stdin.write(data)
        task.stdin.flush()

    def read(n):
        deadline = time.monotonic() + 30
        result = bytearray()
        while len(result) < n:
            if not select.select([task.stdout], [], [], max(0, deadline - time.monotonic()))[0]:
                task.kill()
                raise TimeoutError(log.read_text())
            more = os.read(task.stdout.fileno(), n - len(result))
            assert more, log.read_text()
            result.extend(more)
        return bytes(result)

    def reply(i):
        index, size = struct.unpack('<QI', read(12))
        assert i == index and size <= 32 << 20, (index, i, size, log.read_text())
        return read(size)

    def finish():
        assert task.wait(timeout=10) == 0, log.read_text()
        assert task.stdout.read() == b''
        info = log.read_text()
        assert 'MOCK_ERROR' not in info and 'active=3' in info and 'gpu_ms=' in info, info
        return info

    w, h = 63, 31
    rgb = lambda n: 0xff000000 + n * 0x010509
    paint = lambda n, width=w: request(n, width, h, draw((0, 0, width, h), rgb(n)))
    with log.open('wb') as errors, subprocess.Popen(command, env=env, cwd=folder, stdin=subprocess.PIPE,
            stdout=subprocess.PIPE, stderr=errors) as task:
        # First batch occupies all three images. After that the library
        # keeps two busy. All three next pages can still be submitted.
        for start in (1, 4):
            group = range(start, start + 3)
            gate.unlink(missing_ok=True)
            control = 2**50 + start
            send(b''.join(paint(i) for i in group) + request(control, 0, 3, bytes(16)))
            assert reply(control) == b''
            gate.touch()
            for i in group:
                assert reply(i) == struct.pack('<QQ', 1, i)
        # More work than available slots, an invalid list, resize and EOF.
        send(b''.join(paint(i) for i in range(7, 18)) + request(18, w, h, bytes(64)) +
             b''.join(paint(i, w+1) for i in (19, 20, 21)))
        task.stdin.close()
        for i in range(7, 18):
            assert reply(i) == struct.pack('<QQ', 1, i)
        assert reply(18) == bytes(16)
        for i in range(19, 22):
            assert reply(i) == struct.pack('<QQ', 2, i - 18)
        assert 'deferred=1' in finish()
        assert output.read_bytes() == b''.join(struct.pack('<I', rgb(i)) * ((w + (i > 18)) * h)
                                              for i in range(1, 22) if i != 18)

    refused = subprocess.run(command, input=paint(1), capture_output=True, timeout=30, cwd=folder,
                             env=dict(env, REFUSE_SHOW='1'))
    assert refused.returncode == 1 and refused.stdout == struct.pack('<QIQQ', 1, 16, 0, 0), refused
    print('Pipelined raster passed: three submissions, ordered replies, deferred copy, resize, refusal and EOF')
    if args.no_video:
        return
    clips = (samples(False), samples(True))
    # A bad decode status can surface after delivery of its token. No
    # page using this picture may reach the library.
    output.unlink(missing_ok=True)
    with log.open('wb') as errors, subprocess.Popen(command, env=dict(env_video, MOCK_VIDEO_FAIL='1'),
            cwd=folder, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=errors) as task:
        bitstream = clips[0][0]
        send(request(1, 0, 1, struct.pack('<Q6I', 1, 2, W, H, 0, 1, len(bitstream)) + bitstream))
        failed = reply(1)
        assert len(failed) == 16, log.read_text()
        send(request(2, W, H, ref(failed, 4)))
        task.stdin.close()
        assert reply(2) == bytes(16)
        assert task.wait(timeout=10) == 1 and not output.exists(), log.read_text()
        assert 'decoded picture refused' in log.read_text(), log.read_text()
    print('Rejected delayed decoder failure before publication')

    for mode in ('0', 'refuse', '1'):
        planes = mode == '1'
        gate.unlink(missing_ok=True)
        output.unlink(missing_ok=True)
        runenv = dict(env_video, MOCK_VIDEO_PLANES=mode)
        with log.open('wb') as errors, subprocess.Popen(command, env=runenv, cwd=folder, stdin=subprocess.PIPE,
                stdout=subprocess.PIPE, stderr=errors) as task:
            tokens = []
            for stream, index in ((1, 0), (1, 1), (2, 0)):
                bitstream = clips[stream-1][index]
                i = len(tokens) + 1
                header = struct.pack('<Q6I', stream, 2 if stream == 1 else 5, W, H, 0, int(not index), len(bitstream))
                send(request(i, 0, 1, header + bitstream))
                token = reply(i)
                assert len(token) == 16, log.read_text()
                tokens.append(token)
            # Sample distinct timelines and two values of the same timeline.
            commands = b''.join(ref(token, 6 if n == 2 else 4, n * W) for n, token in enumerate(tokens))
            send(b''.join(request(i, 3*W, H, commands) for i in (4, 5, 6)))
            raw = []
            for i, t in enumerate(tokens, 7):
                send(request(i, 0, 2, t))
                raw.append(reply(i))
            send(b''.join(request(i, 0, 3, token) for i, token in enumerate(tokens, 10)) +
                 b''.join(request(i, 0, 4, struct.pack('<Q', i-12)) for i in (13, 14)))
            for i in range(10, 15):
                assert reply(i) == b'\1'
            gate.touch()
            send(request(15, 3*W, H, commands))
            task.stdin.close()
            for i in (4, 5, 6):
                assert reply(i) == struct.pack('<QQ', 1, i-3)
            assert reply(15) == bytes(16)
            info = finish()
            assert ('direct=3' if planes else 'stored=3') in info, info
            assert info.count('READY_DECODE_TIMING ') == 3 and info.count('READY_RASTER_TIMING ') == 3, info
            assert 'decode_ms=' in info and 'transfer_ms=' in info, info
            assert 'errors=0 images=0 pools=0' in info, info
            pixels = output.read_bytes()
            stride = W * 3 * H * 4
            assert len(pixels) == 3*stride and pixels[:stride] == pixels[stride:2*stride] == pixels[2*stride:]
            for n, picture in enumerate(raw):
                for x, y in ((7, 17), (W-1, H-1)):
                    wanted = expected(picture, 6 if n == 2 else 4, x, y, False, mixed_hdr=True)
                    pos = (y*3*W + n*W + x)*4
                    found = pixels[pos:pos+3][::-1]
                    assert all(abs(a-b) <= 1 for a,b in zip(wanted, found)), (planes, n, x, y, found, wanted)
        route = {'0': 'storage buffers', 'refuse': 'fallback after view refusal', '1': 'two-plane sampled images'}
        print('Pipelined resident video passed:', route[mode])


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('program', 'vulkan', 'driver'):
        parser.add_argument('--' + name, type=lambda s: Path(s).resolve(), required=True)
    parser.add_argument('--no-video', action='store_true', help='run only the ordinary page tests')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(dir=args.program.parent) as work:
        test(args, Path(work))
