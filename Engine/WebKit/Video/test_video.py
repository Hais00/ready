#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Exercise the actual helper protocol against the recorder's strict offline Vulkan driver."""
import argparse
import re
import shutil
import socket
import sys
import struct
import subprocess
import tempfile
from pathlib import Path

ENGINE = Path(__file__).resolve().parents[2]


def check_join(work, engine, archive, program, loader, driver, packets, expected):
    # Use the same Join.c / Service.c as the app, with no PCI or real driver.
    sys.path.insert(0, str(ENGINE.parent / 'Scripts'))
    import test_gpu_service as service
    service.shared.ioctl_headers(engine / 'nvidia/source', archive, work / 'uapi')
    owner, _ = service.compile_service(work / 'app', engine, work / 'uapi')
    helper = owner.parent / program.name
    shutil.copy2(program, helper)
    server = service.Service(work, owner, helper)
    try:
        for inputs, replies, code in [(packets, expected, 0), ([bytes(24)], [b''], 1)]:
            host, child = socket.socketpair()
            host.settimeout(10)
            with host, child, subprocess.Popen([owner, '--join', server.socket, 'recorder', helper, loader, loader],
                                                stdin=child, stdout=child, stderr=subprocess.PIPE, cwd=work,
                                                env=dict(server.env, READY_TEST_ICD=str(driver))) as proxy:
                child.close()
                try:
                    for packet, expected_unit in zip(inputs, replies):
                        host.sendall(packet)
                        wanted = struct.pack('<I', len(expected_unit)) + expected_unit
                        received = bytearray()
                        while len(received) < len(wanted):
                            block = host.recv(len(wanted) - len(received))
                            assert block, 'truncated helper reply'
                            received.extend(block)
                        assert received == wanted
                    host.shutdown(socket.SHUT_WR)
                    assert not host.recv(1)
                finally:
                    host.close()
                assert proxy.wait(timeout=10) == code, proxy.stderr.read()
        assert len(server.out.find('role=recorder')) == 2
    finally:
        server.finish()
    print('ReadyGPUOwner join passed with one bidirectional socket per stream')


def check_helper(program, headers, work, engine, archive):
    direct = ENGINE / 'Host/DirectVulkan'
    mock = ENGINE / 'Backend/tests/video'
    loader, driver = work / 'stand-in.dylib', work / 'mock.dylib'
    for target, sources in [(loader, [ENGINE / 'Host/Recording/tests/stand_in.c']),
                            (driver, [mock / 'video_mock_icd.c', mock / 'h264_pcm.c'])]:
        subprocess.run(['xcrun', 'clang', '-std=gnu11', '-O2', '-I', headers, '-I', direct,
                        '-I', ENGINE / 'Backend/SharedLKL', '-dynamiclib', *sources, '-o', target], check=True)

    def invoke(request, **environment):
        return subprocess.run([program, loader, loader], input=request, capture_output=True, timeout=30,
                              env=dict(PATH='/usr/bin:/bin', TMPDIR=str(work), HOME=str(work),
                                       READY_TEST_ICD=str(driver), **environment))

    def packet(op, w, h, flags, size, data=b''):
        return struct.pack('<6I', op, w, h, 0, flags, size) + data

    for request in [b'\1', packet(8, 2, 2, 0, 6), packet(1, 0, 2, 0, 6), packet(2, 1, 4, 0, 3),
                    packet(1, 2, 2, 0, 5), packet(2, 4098, 2, 0, 1), packet(1, 2, 2, 2, 6),
                    packet(2, 2, 2562, 0, 1), packet(2, 2, 2, 0, 16 * 1024 * 1024 + 1),
                    packet(1, 2, 2, 0, 6, b'short')]:
        result = invoke(request)
        assert result.returncode == 1 and result.stdout == bytes(4), result.stderr
    for width, height in [(320, 176), (310, 170)]:
        size = width * height * 3 // 2
        pictures = [bytes(16 + ((11 * i + x * 7) % 216) for x in range(size)) for i in range(8)]
        frames = [packet(1, width, height, int(i == 5), size, picture) for i, picture in enumerate(pictures)]
        result = invoke(frames[0], MOCK_VIDEO_NO_ENCODE='1')
        assert result.returncode == 1 and result.stdout == bytes(4), result.stderr
        result = invoke(b''.join(frames))
        assert not result.returncode and b'MOCK_ERROR' not in result.stderr, result.stderr
        response = result.stdout
        units = []
        for i in range(len(pictures)):
            length, = struct.unpack_from('<I', response)
            unit = response[4:4 + length]
            assert length == len(unit) and 0 < length <= 16 << 20
            types = {nal[0] & 31 for nal in re.split(b'\x00\x00\x00?\x01', unit) if nal}
            if i in (0, 5):
                assert {7, 8, 5} <= types, types
            else:
                assert 1 in types and 5 not in types, types
            units.append(unit)
            response = response[4 + length:]
        assert not response
        decoded = subprocess.run(['ffmpeg', '-v', 'error', '-xerror', '-f', 'h264', '-i', 'pipe:0',
                                  '-fps_mode', 'passthrough', '-f', 'rawvideo', '-pix_fmt', 'nv12', 'pipe:1'],
                                 input=b''.join(units), capture_output=True, check=True, timeout=30)
        assert decoded.stdout == b''.join(pictures), f'NV12 mismatch at {width}x{height}'
        changed = invoke(frames[0] + packet(2, width, height, 0, 1, b'\0'))
        assert changed.returncode == 1 and changed.stdout == result.stdout[:4 + len(units[0])] + bytes(4)
    if engine:
        check_join(work, engine, archive, program, loader, driver, frames, units)
    print('ReadyWebVideo passed: framing, invalid sessions, refusal, SPS/PPS, IDR and 16 exact NV12 pictures')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--vulkan', type=Path, required=True)
    parser.add_argument('--program', type=Path, required=True)
    parser.add_argument('--engine-build', type=Path, help='also test the GPU owner using a simulated resource manager')
    parser.add_argument('--nv-archive', type=Path, help='pinned open-gpu-kernel-modules archive if needed by the simulator')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(dir=args.program.resolve().parent) as tmp:
        check_helper(args.program.resolve(), args.vulkan.resolve() / 'include', Path(tmp), args.engine_build, args.nv_archive)
