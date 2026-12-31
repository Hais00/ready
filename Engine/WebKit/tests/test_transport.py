#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Measure the 4K60 transport budget separately from decoding and monitor scanout."""
import argparse
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
SOURCES = HERE.parents[2] / 'Sources'
WEB = SOURCES / 'ReadyLauncher/WebApps'


def raster_peer(args, folder):
    # The only ICD reachable through this fixture is the explicit test driver.
    sys.path.insert(0, str(HERE.parent / 'Raster'))
    from test_resident import compile_client
    sdk = args.vulkan.resolve(strict=True)
    client, mock = compile_client(sdk, folder)
    command = ['/usr/bin/env', 'RASTER_TEST_ICD=' + str(mock), 'MOCK_VIDEO_ICD=' + str(args.driver.resolve(strict=True)),
               'RASTER_TEST_OUTPUT=' + str(folder / 'page.bin'),
               'READY_RASTER_TIMING=1']
    if args.uvd:
        command.extend(['MOCK_VIDEO_CODECS=h264,h265', 'MOCK_VIDEO_DPB=distinct', 'TEST_NO_STATUS=1'])
    else:
        command.append('MOCK_VIDEO_CODECS=vp9,av1,grain,h264,h265')
    if args.sampled_planes:
        command.append('MOCK_VIDEO_PLANES=1')
    command.extend([str(args.raster.resolve(strict=True)), str(sdk / 'lib/libvulkan.1.dylib'), str(client), '--pipelined'])
    return ('#!/bin/sh\nexec ' + shlex.join(command) + '\n').encode()


def run(args, folder):
    products = args.products.resolve(strict=True)
    resident = args.resident or bool(args.raster)
    modules = folder / 'modules'
    modules.mkdir()
    header = SOURCES / 'ReadyHostedView/include/ReadyWebFrame.h'
    (modules / 'module.modulemap').write_text(f'module ReadyHostedView {{ header "{header}" export * }}\n')
    if resident:
        peer = folder / 'peer'
        peer.write_bytes(raster_peer(args, folder) if args.raster else (HERE / 'ResidentPeer.py').read_bytes())
        peer.chmod(0o700)
    else:
        subprocess.run(['xcrun', 'clang', '-O2', HERE / 'TransportPeer.c', '-o', folder / 'peer'], check=True)
    subprocess.run(['xcrun', 'swiftc', '-I', modules, '-O', '-parse-as-library', '-emit-library', '-module-name',
                    'TestRoute', '-emit-objc-header-path', folder / 'TestRoute.h', HERE / ('ResidentTransport.swift' if resident else 'Transport.swift'),
                    WEB / 'ReadyWebVideo.swift', WEB / 'ReadyRemoteVideo.swift', '-o', folder / 'libTestRoute.dylib',
                    '-Xlinker', '-install_name', '-Xlinker', '@loader_path/libTestRoute.dylib'], check=True)
    program = folder / 'probe'
    subprocess.run(['xcrun', 'clang++', '-O2', *(['-DREADY_MOCK_RASTER=1'] if args.raster else []), '-std=c++20', '-fobjc-arc', '-I', folder, '-L', folder,
                    '-lTestRoute', HERE / ('resident.mm' if resident else 'transport.mm'), '-framework', 'AppKit', '-framework', 'WebKit',
                    '-o', program], check=True)
    env = dict(os.environ, DYLD_FRAMEWORK_PATH=str(products), DYLD_LIBRARY_PATH=str(products), READY_WINE_GPU='0')
    for mode in ('sdr', 'pq'):
        resolution = '320x192' if args.raster else '3840x2160'
        source = f'color=blue:s={resolution}:r=60:d=3'
        flags = []
        if mode == 'pq':
            source += ',format=yuv420p10le,setparams=range=limited:color_primaries=bt2020:color_trc=smpte2084:colorspace=bt2020nc'
            flags = ['-color_trc', 'smpte2084', '-colorspace', 'bt2020nc', '-color_primaries', 'bt2020']
        if args.uvd:
            flags += ['-bf', '0', '-movflags', 'frag_keyframe+empty_moov']
            if mode == 'pq':
                flags += ['-c:v', 'libx265', '-profile:v', 'main10', '-tag:v', 'hvc1', '-x265-params',
                          'log-level=error:pools=none:frame-threads=1:bframes=0:weightp=0:ref=1:open-gop=0']
            else:
                flags += ['-c:v', 'libx264', '-profile:v', 'baseline', '-preset', 'ultrafast', '-colorspace', 'bt709']
        else:
            flags += ['-c:v', 'libvpx-vp9', '-deadline', 'realtime', '-cpu-used', '8', '-row-mt', '1',
                      '-tile-columns', '2', '-lag-in-frames', '0']
            if mode == 'pq':
                flags += ['-profile:v', '2']
        clip = folder / (mode + ('.mp4' if args.uvd else '.webm'))
        subprocess.run(['ffmpeg', '-v', 'error', '-nostdin', '-f', 'lavfi', '-i', source, *flags, '-g', '60',
                        '-color_range', 'tv', '-threads', '2', clip], check=True)
        if not args.raster:
            subprocess.run([program, clip, mode], env=env, check=True, timeout=60)
            continue
        page = folder / 'page.bin'
        page.unlink(missing_ok=True)
        result = subprocess.run([program, clip, mode], env=env, timeout=60, stderr=subprocess.PIPE, text=True)
        print(result.stderr, file=sys.stderr)
        result.check_returncode()
        assert ('direct=1' if args.sampled_planes else 'stored=1') in result.stderr
        assert page.stat().st_size >= 2 * 320 * 192 * 4


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--products', type=Path, required=True)
    parser.add_argument('--resident', action='store_true', help='check frame references, retirement and explicit canvas reads')
    parser.add_argument('--raster', type=Path, help='exercise the actual pipelined compositor at 320x192 on SwiftShader')
    parser.add_argument('--vulkan', type=Path)
    parser.add_argument('--driver', type=Path, help='test SwiftShader dylib')
    parser.add_argument('--uvd', action='store_true', help='AVC and HEVC only, separate output, no status query')
    parser.add_argument('--sampled-planes', action='store_true')
    args = parser.parse_args()
    if args.raster and not (args.driver and args.vulkan):
        parser.error('--raster requires --vulkan and --driver')
    if (args.sampled_planes or args.uvd) and not args.raster:
        parser.error('--sampled-planes and --uvd require --raster')
    with tempfile.TemporaryDirectory(prefix='ready-transport-') as name:
        run(args, Path(name))
