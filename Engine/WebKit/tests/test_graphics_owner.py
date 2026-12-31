#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Exercise both graphics clients over the real Ready join protocol, offline."""
import argparse
from pathlib import Path
import shutil
import socket
import struct
import subprocess
import sys
import tempfile

WEB = Path(__file__).resolve().parents[1]
ENGINE = WEB.parent
sys.path[:0] = [str(ENGINE.parent / 'Scripts'), str(WEB / 'WebGL/tests'), str(WEB / 'WebGPU')]
import test_draw
import test_gpu_service as service
import test_webgpu


def run(args, folder):
    engine = args.engine_build.resolve()
    sdk = engine / 'vulkan'
    client = folder / 'mock.dylib'
    service.shared.ioctl_headers(engine / 'nvidia/source', args.nv_archive.resolve(), folder / 'uapi')
    owner, _ = service.compile_service(folder / 'app', engine, folder / 'uapi')
    subprocess.run(['xcrun', 'clang++', '-std=c++20', '-O2', '-I', sdk / 'include', '-I', ENGINE / 'Host/DirectVulkan',
                    '-dynamiclib', WEB / 'Raster/tests/mock_pages.cpp', '-o', client], check=True)
    server = service.Service(folder, owner, client)
    try:
        for program, body in [(args.gl, test_draw.packet()), (args.gpu, test_webgpu.compute(3))]:
            exe = owner.parent / program.name
            shutil.copy2(program, exe)
            host, child = socket.socketpair()
            host.settimeout(45)
            with host, child, subprocess.Popen([owner, '--join', server.socket, 'game', exe, sdk / 'lib/libvulkan.1.dylib', client],
                                               stdin=child, stdout=child, stderr=subprocess.PIPE, cwd=folder,
                                               env=dict(server.env, RASTER_TEST_ICD=str(args.driver.resolve()))) as proxy:
                child.close()
                host.sendall(body)
                expected = test_draw.W * test_draw.H * 4 if program == args.gl else 32
                reply = bytearray()
                while len(reply) < expected + 4:
                    chunk = host.recv(expected + 4 - len(reply))
                    assert chunk, (exe.name, len(reply), server.out.lines, server.errors.lines)
                    reply.extend(chunk)
                    if len(reply) >= 4:
                        assert struct.unpack_from('<I', reply)[0] == expected
                host.shutdown(socket.SHUT_WR)
                assert not host.recv(1)
                assert proxy.wait(timeout=15) == 0, (proxy.returncode, exe.name, proxy.stderr.read(),
                                                     server.out.lines, server.errors.lines)
                if program == args.gl:
                    assert reply[6] == 255 and reply[-4:] == bytes([10, 20, 30, 255])
                else:
                    assert reply[4:] == test_webgpu.words(*(i*3+7 for i in range(8)))
            print('ReadyGPUOwner join and Vulkan result passed for', exe.name)
        assert len(server.out.find('role=game')) == 2
    finally:
        server.finish()


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('engine-build', 'nv-archive', 'gl', 'gpu', 'driver'):
        parser.add_argument('--' + name, type=Path, required=True)
    with tempfile.TemporaryDirectory(prefix='ready-join-') as tmp:
        run(parser.parse_args(), Path(tmp))
