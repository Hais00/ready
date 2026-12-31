#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Exercise remote HTML video with isolated scripts, simulated decoding and loopback HTTP only."""
import argparse
import contextlib
import html
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import threading
from urllib.parse import urlsplit

HERE = Path(__file__).resolve().parent
WORK = HERE.parents[3]
CASES = {'mp4': 'fast.mp4', 'fragmented': 'frag.mp4', 'fmp4': 'fmp4.m3u8',
         'ts': 'ts.m3u8', 'master': 'master.m3u8'}
TYPES = {'.mp4': 'video/mp4', '.m4s': 'video/iso.segment', '.m3u8': 'application/vnd.apple.mpegurl', '.ts': 'video/mp2t'}


def generate(folder, duration):
    folder.mkdir()
    def ff(*args):
        subprocess.run(['ffmpeg', '-v', 'error', '-nostdin', *args], cwd=folder, check=True)

    ff('-f', 'lavfi', '-i', f'color=blue:s=160x96:r=12:d={duration}', '-f', 'lavfi', '-i',
       'anullsrc=r=48000:cl=stereo', '-t', str(duration), '-g', '12', '-pix_fmt', 'yuv420p',
       '-color_range', 'tv', '-c:v', 'libx264', '-profile:v', 'baseline', '-bf', '0',
       '-c:a', 'aac', '-movflags', '+faststart', 'fast.mp4')
    ff('-i', 'fast.mp4', '-c', 'copy', '-movflags', '+empty_moov+frag_keyframe+default_base_moof', 'frag.mp4')
    for kind, segment in [('fmp4', 'fmp4'), ('ts', 'mpegts')]:
        ff('-i', 'fast.mp4', '-c', 'copy', '-f', 'hls', '-hls_time', '1', '-hls_playlist_type', 'vod',
           '-hls_segment_type', segment, '-hls_flags', 'independent_segments', kind + '.m3u8')
    (folder / 'master.m3u8').write_text('#EXTM3U\n#EXT-X-VERSION:7\n#EXT-X-STREAM-INF:BANDWIDTH=200000,'
                                       'RESOLUTION=160x96,CODECS="avc1.42C00A,mp4a.40.2"\nts.m3u8\n')


class MediaHTTP(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_OPTIONS(self):
        self.send_response(204)
        self.cors()
        self.end_headers()

    def do_HEAD(self):
        self.do_GET()

    def cors(self):
        if self.server.allow_origin:
            self.send_header('Access-Control-Allow-Origin', self.server.allow_origin)
            self.send_header('Access-Control-Allow-Headers', 'Range')
            self.send_header('Access-Control-Allow-Methods', 'GET, HEAD, OPTIONS')
            self.send_header('Access-Control-Expose-Headers', 'Content-Range, Accept-Ranges, Content-Length')

    def do_GET(self):
        key = urlsplit(self.path).path
        if key == '/forbidden.key':
            self.server.keys += 1
        if key not in self.server.items:
            self.send_error(404)
            return
        data, mime = self.server.items[key]
        adapter = self.headers.get('Sec-Fetch-Dest') == 'empty'
        if adapter:
            self.server.adapter_requests += 1
        if adapter and self.server.protected and key.endswith('.m3u8'):
            # The adapter must decline before key retrieval. The original
            # AVPlayer presentation remains the synthetic clear clip.
            data = data.replace(b'#EXTM3U\n', b'#EXTM3U\n#EXT-X-KEY:METHOD=AES-128,URI="/forbidden.key"\n')
        if self.server.fail_fetch and adapter:
            self.server.refusals += 1
            self.send_error(503, 'Adapter request unavailable')
            return
        start, stop = 0, len(data)
        requested = self.headers.get('Range')
        if requested:
            match = re.fullmatch(r'bytes=(\d*)-(\d*)', requested)
            if match and any(match.groups()):
                first, last = match.groups()
                start = int(first) if first else max(0, stop-int(last))
                if first and last:
                    stop = min(stop, int(last)+1)
            else:
                start = stop
            if start >= stop:
                self.send_response(416)
                self.send_header('Content-Range', f'bytes */{len(data)}')
                self.end_headers()
                return
        self.server.requests.append((key, requested))
        self.send_response(206 if requested else 200)
        self.cors()
        self.send_header('Content-Type', mime)
        self.send_header('Content-Length', str(stop-start))
        self.send_header('Accept-Ranges', 'bytes')
        self.send_header('Cache-Control', 'no-store')
        if requested:
            self.send_header('Content-Range', f'bytes {start}-{stop-1}/{len(data)}')
        self.end_headers()
        if self.command == 'GET':
            with contextlib.suppress(BrokenPipeError, ConnectionResetError):
                self.wfile.write(data[start:stop])


@contextlib.contextmanager
def serve():
    with ThreadingHTTPServer(('127.0.0.1', 0), MediaHTTP) as server:
        server.origin = f'http://127.0.0.1:{server.server_port}'
        server.items, server.requests, server.allow_origin = {}, [], None
        server.fail_fetch, server.refusals = False, 0
        server.keys, server.adapter_requests, server.protected = 0, 0, False
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            yield server
        finally:
            server.shutdown()
            thread.join()


def run(args, folder):
    binary = folder / 'remote-video'
    launcher = HERE.parents[2] / 'Sources/ReadyLauncher/WebApps/ReadyRemoteVideo.swift'
    subprocess.run(['xcrun', 'swiftc', '-parse-as-library', '-emit-library', '-module-name', 'TestRoute',
                    '-emit-objc-header-path', folder/'TestRoute.h', HERE/'RemoteRoute.swift', launcher,
                    '-o', folder/'libTestRoute.dylib', '-Xlinker', '-install_name', '-Xlinker',
                    '@loader_path/libTestRoute.dylib'], check=True)
    subprocess.run(['xcrun', 'clang++', '-std=c++20', '-Wall', '-Wextra', '-Werror', '-fobjc-arc',
                    '-I', folder, '-L', folder, '-lTestRoute', HERE/'remote_video.mm',
                    '-framework', 'AppKit', '-framework', 'WebKit', '-o', binary], check=True)
    env = dict(os.environ, DYLD_FRAMEWORK_PATH=str(args.products.resolve()), DYLD_LIBRARY_PATH=str(args.products.resolve()))
    modes = args.modes or (['native', 'decode', 'attach', 'disconnect', 'reject', 'invalidate', 'http-error', 'protected', 'cors', 'denied', 'fallback']
                           if args.script else ['native'])
    cases = args.cases or list(CASES)
    with serve() as page, serve() as media:
        for duration in sorted({5 if mode in ('attach', 'disconnect') else 3 for mode in modes}):
            root = folder / str(duration)
            generate(root, duration)
            for path in root.iterdir():
                page.items[f'/{duration}/{path.name}'] = (path.read_bytes(), TYPES[path.suffix])
        media.items = page.items.copy()
        failures = []
        for mode in modes:
            for case in cases:
                if mode in ('cors', 'denied', 'fallback') and case != 'mp4':
                    continue
                if mode == 'protected' and case not in ('ts', 'fmp4'):
                    continue
                page.keys, page.adapter_requests, page.protected = 0, 0, mode == 'protected'
                page.fail_fetch, page.refusals = mode == 'http-error', 0
                cross = mode in ('cors', 'denied')
                media.allow_origin = page.origin if mode == 'cors' else None
                duration = 5 if mode in ('attach', 'disconnect') else 3
                key = f'/{duration}/{CASES[case]}'
                src = (media if cross else page).origin + key
                attr = ' crossorigin="anonymous"' if mode == 'cors' else ''
                page.items['/index.html'] = (('<!doctype html><meta charset="utf-8"><style>body{margin:0}</style>'
                                              f'<video autoplay muted playsinline width=320 height=192{attr} src="{html.escape(src)}"></video>').encode(), 'text/html')
                packets = folder / f'{case}-{mode}.packets'
                page.requests.clear()
                media.requests.clear()
                print(f'{case} {mode}', flush=True)
                result = subprocess.run([binary, page.origin + '/index.html', mode,
                                         args.script if args.script and mode != 'fallback' else '-', packets],
                                        env=dict(env, READY_REMOTE_KIND='hls' if key.endswith('.m3u8') else 'mp4'), timeout=45)
                if args.packets and packets.is_file():
                    args.packets.mkdir(parents=True, exist_ok=True)
                    (args.packets / packets.name).write_bytes(packets.read_bytes())
                requests = page.requests + media.requests
                print(f'HTTP requests={len(requests)}, ranges={sum(bool(r) for _, r in requests)}, refused={page.refusals}', flush=True)
                if (result.returncode or page.keys or (page.protected and not page.adapter_requests)
                        or (mode == 'native' and page.adapter_requests)
                        or (page.fail_fetch and not page.refusals) or not any(k == key for k, _ in requests)
                        or sum(k == '/index.html' for k, _ in requests) != 1):
                    failures.append((case, mode))
                elif mode in ('decode', 'cors') and args.driver:
                    replay = subprocess.run([sys.executable, '-B', HERE.parent/'Video/tests/test_decoder.py',
                                    '--vulkan', args.vulkan.resolve(), '--driver', args.driver.resolve(),
                                    '--program', args.video.resolve(), '--packets', packets], timeout=90)
                    if replay.returncode:
                        failures.append((case, mode + '-replay'))
        if failures:
            raise SystemExit(f'Failed remote playback cases {failures}')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--products', type=Path, default=WORK/'WebKit/WebKitBuild/Release')
    for name in ('script', 'vulkan', 'video', 'driver'):
        parser.add_argument('--' + name, type=Path)
    parser.add_argument('--packets', type=Path, help='retain the local fixture packets for analysis')
    parser.add_argument('--cases', nargs='+', choices=list(CASES))
    parser.add_argument('--modes', nargs='+', choices=['native', 'decode', 'attach', 'disconnect', 'reject', 'invalidate', 'http-error', 'protected', 'cors', 'denied', 'fallback'])
    args = parser.parse_args()
    if any((args.vulkan, args.video, args.driver)) and not all((args.vulkan, args.video, args.driver)):
        parser.error('Supply --vulkan, --video and --driver together for driver replay')
    with tempfile.TemporaryDirectory(prefix='ready-remote-') as name:
        run(args, Path(name))
