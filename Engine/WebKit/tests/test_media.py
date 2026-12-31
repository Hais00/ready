#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Local video playback, hot-plug, fallback, driver replay and monitor output."""
import argparse
import os
from pathlib import Path
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
ENGINE = HERE.parent
ENCODERS = {
    'vp9': ['libvpx-vp9', '-lag-in-frames', '0', '-auto-alt-ref', '0', '-c:a', 'libopus'],
    'av1': ['libaom-av1', '-cpu-used', '8', '-lag-in-frames', '0', '-c:a', 'libopus'],
    'h264': ['libx264', '-profile:v', 'baseline', '-bf', '0', '-c:a', 'aac', '-movflags', 'frag_keyframe+empty_moov'],
    'vp9-10': ['libvpx-vp9', '-lag-in-frames', '0', '-auto-alt-ref', '0', '-profile:v', '2', '-c:a', 'libopus'],
    'av1-10': ['libaom-av1', '-cpu-used', '8', '-lag-in-frames', '0', '-c:a', 'libopus'],
    'hevc-10': ['libx265', '-profile:v', 'main10', '-bf', '0', '-tag:v', 'hvc1',
                '-x265-params', 'log-level=error:pools=none:frame-threads=1:bframes=0:weightp=0:ref=1:open-gop=0',
                '-c:a', 'aac', '-movflags', 'frag_keyframe+empty_moov'],
}


def clip(folder, codec, mode):
    duration = 6 if mode == 'attach' else 2
    unsupported = mode == 'unsupported'
    high = codec.endswith('-10')
    extra = ['-profile:v', '2'] if unsupported else []
    source = f'color=blue:s=160x96:r=12:d={duration}'
    if high:
        transfer = 'arib-std-b67' if codec == 'av1-10' else 'smpte2084'
        # Mark the frames as well as the stream. Some encoders take the
        # default primaries and transfer from the lavfi input instead.
        source += f',format=yuv420p10le,setparams=range=limited:color_primaries=bt2020:color_trc={transfer}:colorspace=bt2020nc'
        extra.extend(['-colorspace', 'bt2020nc', '-color_primaries', 'bt2020', '-color_trc', transfer])
    extension = '.mp4' if codec in ('h264', 'hevc-10') else '.webm'
    output = folder / (f'{codec}-{duration}-{unsupported}' + extension)
    if not output.exists():
        subprocess.run(['ffmpeg', '-v', 'error', '-nostdin', '-f', 'lavfi', '-i', source,
                        '-f', 'lavfi', '-i', 'anullsrc=r=48000:cl=stereo', '-t', str(duration),
                        '-g', '12' if mode == 'attach' else '24', '-pix_fmt', 'yuv420p10le' if high or unsupported else 'yuv420p',
                        '-color_range', 'pc' if unsupported else 'tv', '-c:v', *ENCODERS[codec], *extra, output], check=True)
    return output


def run(args, folder):
    env = dict(os.environ, DYLD_FRAMEWORK_PATH=str(args.products.resolve()), DYLD_LIBRARY_PATH=str(args.products.resolve()))
    flags = ['--vulkan', args.vulkan.resolve(), '--driver', args.driver.resolve()]
    for name in (['html_video'] if args.hdr_only or args.video_only else ['html_video', 'canvas_frames']):
        subprocess.run(['xcrun', 'clang++', '-std=c++20', '-fobjc-arc', HERE / (name + '.mm'),
                        '-framework', 'AppKit', '-framework', 'WebKit', '-o', folder / name], check=True)
    if not args.hdr_only and not args.video_only:
        commands = folder / 'canvas.draw'
        subprocess.run([folder / 'canvas_frames', clip(folder, 'vp9', 'decode'), commands], env=env, check=True, timeout=60)
        subprocess.run([sys.executable, '-B', ENGINE / 'Raster/test_raster.py', *flags, '--program', args.raster.resolve(),
                        '--commands', commands, '--width', '320', '--height', '192', '--check-canvas',
                        *(['--png', args.png.resolve()] if args.png else [])], check=True)
    runs = 0
    for codec in ENCODERS:
        if args.hdr_only and not codec.endswith('-10'):
            continue
        modes = ['decode', 'native', 'reject', 'disconnect']
        if codec not in ('h264', 'hevc-10'):
            modes.extend(['file', 'native-file'])
        if codec == 'vp9':
            modes.extend(['attach', 'unsupported'])
        for mode in modes:
            runs += 1
            packets = folder / f'{codec}-{mode}.packets'
            settings = dict(env, READY_HTML_PACKETS=str(packets))
            if codec.endswith('-10') and mode == 'decode':
                settings['READY_HDR_DRAW'] = str(folder / f'{codec}.draw')
            subprocess.run([folder / 'html_video', codec, clip(folder, codec, mode), mode], check=True,
                           timeout=60, env=settings)
            if args.raster and 'READY_HDR_DRAW' in settings:
                subprocess.run([sys.executable, '-B', ENGINE / 'Raster/test_raster.py', *flags,
                                '--program', args.raster.resolve(), '--commands', settings['READY_HDR_DRAW'],
                                '--width', '320', '--height', '192', '--check-hdr',
                                'hlg' if codec == 'av1-10' else 'pq'], check=True)
            if mode in ('decode', 'file'):
                subprocess.run([sys.executable, '-B', ENGINE / 'Video/tests/test_decoder.py', *flags,
                                '--program', args.video.resolve(), '--packets', packets], check=True)
    print(f'{runs} HTML video runs, driver replay and P010 export passed')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('products', 'vulkan', 'driver', 'video'):
        parser.add_argument('--' + name, type=Path, required=True)
    parser.add_argument('--raster', type=Path)
    parser.add_argument('--png', type=Path)
    parser.add_argument('--video-only', action='store_true', help='all media fixtures without the WebGL/WebGPU canvases')
    parser.add_argument('--hdr-only', action='store_true', help='only synthetic 10-bit clips and decoder replay, no WebGL or WebGPU')
    args = parser.parse_args()
    if not args.hdr_only and not args.video_only and not args.raster:
        parser.error('--raster is required unless --hdr-only is set')
    with tempfile.TemporaryDirectory(prefix='ready-media-') as work:
        run(args, Path(work))
