#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Opt-in OpenPCI page test. Requires an idle adapter and a packaged app.

Start a dedicated owner. Join the production raster helper and a separate
library client. No display mode or monitor flip is requested by either.
Use the normal release path through EOF and wait for the owner to finish.
"""
import argparse
from contextlib import contextmanager
from pathlib import Path
import os
import shutil
import socket
import struct
import subprocess
import sys
import threading

from test_raster import ENGINE, HERE, check, packet, pattern, png
sys.path.insert(0, str(ENGINE.parent / 'Scripts'))
from test_recording import line_of, pci_registry_id, require, state


def build_reader(program, sdk):
    recording = ENGINE / 'Host/Recording'
    subprocess.run(['xcrun', 'clang++', '-std=c++20', '-O2', '-arch', 'arm64', '-mmacosx-version-min=11.0',
                    '-Wall', '-Wextra', '-Werror', '-Wno-missing-field-initializers', '-I', sdk / 'include',
                    '-I', recording, '-I', ENGINE / 'Host/DirectVulkan', '-I', ENGINE / 'Backend/SharedLKL',
                    HERE / 'tests/read_page.cpp', recording / 'RecorderDevice.cpp', '-Wl,-dead_strip',
                    '-Wl,-platform_version,macos,11.0,11.0', '-Wl,-no_fixup_chains', '-o', program], check=True)


def receive(channel, count):
    result = bytearray()
    while len(result) < count:
        part = channel.recv(count - len(result))
        require(part, 'client closed before the full reply')
        result.extend(part)
    return bytes(result)


def run(args):
    vendor, device = (int(word, 16) for word in args.card.split(':'))
    require(vendor in (0x10de, 0x1002), 'Expected an NVIDIA or AMD PCI ID')
    require(state(args.query, args.card) == (0, 0), 'GPU busy or quarantined')
    pci = pci_registry_id(vendor, device)
    work = args.work.resolve()
    address = work / 'gpu.sock'
    require(len(os.fsencode(address)) < 85, 'Choose a shorter work path for the service socket')
    work.mkdir(mode=0o700)
    # The owner admits only programs in its own Contents. Work on a private
    # clone so that the installed app and its signatures remain untouched.
    app = work / 'Ready.app'
    subprocess.run(['/bin/cp', '-cR' if args.app.stat().st_dev == work.stat().st_dev else '-R',
                    args.app.resolve(), app], check=True)
    contents = app / 'Contents'
    reader = contents / 'MacOS/ReadyRasterReadback'
    writer = contents / 'MacOS/ReadyWebRaster'
    owner = contents / 'Helpers/ReadyGPUOwner'
    launcher = contents / 'MacOS/ReadyEngine'
    loader = contents / 'Frameworks/libvulkan.1.dylib'
    client = contents / 'Frameworks/ReadyGPUClient.dylib'
    require(not reader.exists() and not reader.is_symlink(), 'Unexpected reader in the app')
    if args.program:
        require(not writer.is_symlink(), 'Unexpected raster helper symlink')
        shutil.copy2(args.program, writer)
    for path in (writer, owner, launcher, loader, client):
        require(path.is_file() and path.resolve().is_relative_to(contents), f'Expected app component {path.name}')
    build_reader(reader, args.vulkan.resolve())
    env = dict(PATH='/usr/bin:/bin', HOME=str(work), TMPDIR=str(work) + '/', READY_SHARED_QUIET='1')
    settings = dict(READY_LINUX_GPU_VENDOR='nvidia' if vendor == 0x10de else 'amd',
                    READY_LINUX_GPU_PCI_ID=str(pci), READY_DISPLAY_CONNECTOR=args.connector)

    @contextmanager
    def join(role, program):
        local, peer = socket.socketpair()
        local.settimeout(45)
        with local, peer, (work / f'private-{role}.log').open('wb') as log:
            proxy = subprocess.Popen([owner, '--join', address, role, program, loader, client],
                                     env=env, stdin=peer, stdout=peer, stderr=log)
            peer.close()
            try:
                yield local
            finally:
                local.close()
                require(proxy.wait() == 0, f'{role} failed. Check private-{role}.log')

    require(state(args.query, args.card) == (0, 0) and pci_registry_id(vendor, device) == pci, 'Adapter state changed')
    print(f'Testing page handoff on {args.card}. Wait for the service to release it.', flush=True)
    with (work / 'private-service.log').open('wb') as log:
        process = subprocess.Popen([launcher, '--gpu-service', address], env=dict(env, **settings),
                                   stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=log)
        try:
            require(line_of(process.stdout, 'RK_SERVICE ready', 90), 'Owner did not report readiness')
            threading.Thread(target=shutil.copyfileobj, args=(process.stdout, log), daemon=True).start()
            with join('game', writer) as raster, join('library', reader) as library:
                previous = None
                for width, height in [(640, 360)] * 4 + [(704, 384)]:
                    raster.sendall(packet(width, height, pattern()))
                    answer = receive(raster, 16)
                    stream, serial = struct.unpack('<QQ', answer)
                    require(stream and serial, 'Raster helper declined the page')
                    if previous:
                        old_width, old_stream, old_serial = previous
                        if old_width == width:
                            require(old_stream == stream and serial == old_serial + 1, 'Stale or replaced frame')
                        else:
                            require(old_stream != stream and serial == 1, 'Unexpected resize')
                    previous = width, stream, serial
                    library.sendall(answer)
                    size, = struct.unpack('<I', receive(library, 4))
                    require(size == width * height * 4, 'Unexpected page dimensions')
                    pixels = receive(library, size)
                    check(pixels, width, height)
                png(work / 'last.png', width, height, pixels)
        finally:
            process.stdin.close()
            require(process.wait() == 0, 'GPU owner did not exit cleanly')
    require(state(args.query, args.card) == (0, 0), 'Adapter not released cleanly')
    print('Passed five page imports and readbacks across two sizes. Owner released the adapter.')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--card', required=True, help='vendor:device, hexadecimal')
    parser.add_argument('--query', type=Path, required=True, help='OpenPCI adapter state query')
    parser.add_argument('--connector', required=True)
    parser.add_argument('--app', type=Path, required=True)
    parser.add_argument('--vulkan', type=Path, required=True)
    parser.add_argument('--work', type=Path, required=True, help='new private directory')
    parser.add_argument('--program', type=Path, help='test this build in the private copy')
    run(parser.parse_args())
