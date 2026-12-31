#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Test VP9, AV1, H.264 and HEVC submission, reference handling and NV12 readback with a simulated Vulkan video queue."""
import argparse
import importlib.util
from pathlib import Path
from multiprocessing import shared_memory
import uuid
import re
import struct
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
ENGINE = HERE.parents[2]


def digest(frame):
    # The mock driver ignores zero padding in the uploaded bitstream.
    value = 0xcbf29ce484222325
    for byte in frame.rstrip(b'\0'):
        value = (value ^ byte) * 0x100000001b3 & 0xffffffffffffffff
    return value


def build_resident(folder, sdk):
    spec = importlib.util.spec_from_file_location('ready_video_build', HERE.parent / 'build.py')
    build = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(build)
    program, pages = folder / 'resident', folder / 'pages.dylib'
    headers = sdk / 'include'
    subprocess.run(['xcrun', 'clang++', '-std=c++20', '-O2', '-Wall', '-Wextra', '-Werror',
                    '-Wno-missing-field-initializers', '-Wno-missing-designated-field-initializers',
                    '-fvisibility=hidden', '-Wl,-dead_strip', *build.decoder_inputs(folder, headers),
                    build.RECORDING / 'RecorderDevice.cpp', HERE / 'resident.cpp', '-o', program], check=True)
    subprocess.run(['xcrun', 'clang++', '-std=c++20', '-O2', '-I', headers, '-I', ENGINE / 'Host/DirectVulkan',
                    '-dynamiclib', ENGINE / 'WebKit/Raster/tests/mock_pages.cpp', '-o', pages], check=True)
    return program, pages


def run(program, sdk, driver, folder, packets, resident=False):
    client = folder / 'mock-client.dylib'
    subprocess.run(['xcrun', 'clang++', '-std=c++20', '-O2', '-fvisibility=hidden',
                    '-I', sdk / 'include', '-I', ENGINE / 'Host/DirectVulkan', '-dynamiclib',
                    ENGINE / 'LinuxWine/tests/video/card_icd.cpp', HERE / 'mock_client.cpp',
                    '-o', client], check=True)

    if resident:
        probe, pages = build_resident(folder, sdk)

    def verify_resident(request, expected, **options):
        if not resident:
            return
        env = dict(PATH='/usr/bin:/bin', TMPDIR=str(folder), HOME=str(folder),
                   MOCK_VIDEO_ICD=str(driver), RASTER_TEST_ICD=str(client),
                   MOCK_VIDEO_CODECS='vp9,av1,grain,h264,h265')
        modes = [dict(MOCK_VIDEO_TIMESTAMPS='1'), dict(MOCK_VIDEO_PLANES='1', TEST_DIRECT='1', MOCK_VIDEO_TIMESTAMPS='1'),
                 dict(MOCK_VIDEO_PLANES='refuse', MOCK_VIDEO_TIMESTAMPS='none')] if expected else [{}]
        for mode in modes:
            result = subprocess.run([probe, sdk / 'lib/libvulkan.1.dylib', pages], input=request,
                                    env={**env, **options, **mode, 'READY_RASTER_TIMING': '1'}, capture_output=True, timeout=60)
            assert not result.returncode and b'MOCK_ERROR' not in result.stderr, (mode, result.stderr)
            assert result.stderr.count(b'MOCK_SUMMARY') == 1, result.stderr
            assert b'errors=0 images=0 pools=0' in result.stderr, result.stderr
            assert result.stdout == expected, (mode, len(result.stdout), result.stderr)
            if expected:
                times = [line for line in result.stderr.splitlines() if line.startswith(b'READY_DECODE_TIMING ')]
                assert len(times) == 20, (mode, result.stderr)
                for line in times:
                    fields = dict(pair.split(b'=') for pair in line.split()[1:])
                    assert fields[b'ok'] == b'1' and float(fields[b'submit_ms']) >= 0
                    if mode['MOCK_VIDEO_TIMESTAMPS'] == 'none':
                        assert fields[b'decode_ms'] == fields[b'transfer_ms'] == b'-1.000'
                    else:
                        assert float(fields[b'decode_ms']) >= 0
                        assert float(fields[b'transfer_ms']) >= 0
                    if 'TEST_DIRECT' in mode:
                        assert fields[b'direct'] == b'1' and fields[b'transfer_ms'] == b'0.000'
                    else:
                        assert fields[b'direct'] == b'0'

    def invoke(request, mapping=None, **options):
        command = [program, sdk / 'lib/libvulkan.1.dylib', client]
        if mapping is not None:
            command.append('/' + mapping.name)
        result = subprocess.run(command,
                                input=request, capture_output=True, timeout=60,
                                env=dict(PATH='/usr/bin:/bin', TMPDIR=str(folder), HOME=str(folder),
                                         MOCK_VIDEO_ICD=str(driver), **options))
        assert b'MOCK_ERROR' not in result.stderr, result.stderr
        return result

    def mapped(request, expected, **options):
        # The final two replies occupy opposite slots. Include differently
        # padded frame sizes so checking a page-rounded mapping is mandatory.
        size, = struct.unpack_from('<I', expected)
        count = len(expected) // (size + 4)
        assert count >= 2
        region = shared_memory.SharedMemory(name='rdv' + uuid.uuid4().hex[:24], create=True, size=2 * size)
        try:
            response = invoke(request, region, **options)
            assert not response.returncode and response.stdout == struct.pack('<I', size) * count, response.stderr
            for index in (count - 2, count - 1):
                slot = (index % 2) * size
                start = index * (size + 4) + 4
                assert region.buf[slot:slot + size] == expected[start:start + size]
        finally:
            region.close()
            region.unlink()

    if packets:
        # Raw consecutive requests from Engine/WebKit/tests/html_video.mm.
        assert 0 < packets.stat().st_size <= 64 << 20
        data = packets.read_bytes()
        offset = count = 0
        operation = None
        while offset < len(data):
            op, w, h, bitrate, flags, size = struct.unpack_from('<6I', data, offset)
            assert op in (2, 3, 4, 5, 6, 7) and 0 < w <= 4096 and 0 < h <= 2560 and not (w % 2 or h % 2)
            assert not bitrate and flags <= 1
            if count:
                assert op == operation and (w, h) == extent
            else:
                assert flags == 1
                operation = op
                extent = w, h
            assert 0 < size <= 16 << 20 and count < 120
            offset += 24 + size
            count += 1
        assert offset == len(data) and count
        deep = operation in (5, 6, 7)
        size = w * h * 3 // (1 if deep else 2)
        # Large 4K replays would otherwise collect gigabytes of pixels in
        # the Python subprocess. Reuse the production double-buffer channel.
        if count * size > 128 << 20:
            region = shared_memory.SharedMemory(name='rdv' + uuid.uuid4().hex[:24], create=True, size=2 * size)
            try:
                reply = invoke(data, region, MOCK_VIDEO_CODECS='vp9,av1,grain,h264,h265')
                assert not reply.returncode and reply.stdout == struct.pack('<I', size) * count, reply.stderr
            finally:
                region.close()
                region.unlink()
        else:
            reply = invoke(data, MOCK_VIDEO_CODECS='vp9,av1,grain,h264,h265')
            assert reply.returncode == 0, (len(reply.stdout), reply.stderr)
            assert len(reply.stdout) == (size + 4) * count
            for offset in range(0, len(reply.stdout), size + 4):
                assert struct.unpack_from('<I', reply.stdout, offset)[0] == size
        fmt = 'P010' if deep else 'NV12'
        print(f'HTML video replay passed on simulated Vulkan Video: operation {operation}, {count} {fmt} replies')
        return

    # A non-macroblock size makes stray row padding visible on both planes.
    width, height = 318, 178
    def compressed(av1, deep):
        codec = ['-c:v', 'libaom-av1', '-usage', 'realtime'] if av1 else ['-c:v', 'libvpx-vp9', '-deadline', 'realtime']
        if deep:
            codec += ['-pix_fmt', 'yuv420p10le', '-color_range', 'tv']
        data = subprocess.check_output(['ffmpeg', '-v', 'error', '-f', 'lavfi', '-i',
                                        f'testsrc2=s={width}x{height}:r=24', '-frames:v', '10',
                                        *codec, '-cpu-used', '8', '-lag-in-frames', '0', '-f', 'ivf', 'pipe:1'])
        offset = 32
        frames = []
        while offset < len(data):
            size, = struct.unpack_from('<I', data, offset)
            offset += 12
            frames.append(data[offset:offset + size])
            offset += size
        assert len(frames) == 10 and offset == len(data)
        return frames

    frames = compressed(False, False)
    def packet(frame, op=2):
        return struct.pack('<6I', op, width, height, 0, 0, len(frame)) + frame

    pixels = width * height * 3 // 2

    def expected(frame):
        # The mock driver writes a deterministic pattern, including both
        # interleaved chroma components. Compare every byte, including edges.
        h = digest(frame)
        luma = bytes(16 + ((h + x // 8 * 13 + y // 8 * 29) & 0xffffffffffffffff) % 219
                     for y in range(height) for x in range(width))
        chroma = bytes(16 + ((h >> (24 if x & 1 else 40)) + x // 8 * 7 + y // 4 * 11) % 224
                       for y in range(height // 2) for x in range(width))
        return struct.pack('<I', pixels) + luma + chroma

    # The first key frame refreshes all slots. Redisplay one without
    # submitting a second decode. Include a one-frame VP9 superframe index.
    indexed = frames[0] + struct.pack('<BIB', 0xd8, len(frames[0]), 0xd8)
    stream = [indexed, b'\x8a', *frames[1:]]
    wanted = b''.join(map(expected, [frames[0], *frames]))
    mapped(b''.join(map(packet, stream)), wanted)
    verify_resident(b''.join(map(packet, stream)), wanted)
    for options in [dict(MOCK_VIDEO_CODECS='none'), dict(MOCK_VIDEO_CODECS='h264,h265'),
                    dict(MOCK_VIDEO_REFUSE='device'), dict(MOCK_VIDEO_FAIL='1')]:
        verify_resident(packet(frames[0]), b'', TEST_REFUSAL='1', **options)
    for mode in ('distinct', 'coincide'):
        response = invoke(b''.join(map(packet, stream)), MOCK_VIDEO_DPB=mode)
        assert not response.returncode and response.stdout == wanted, response.stderr
        assert b'MOCK_SUMMARY decodes=10 errors=0 images=0 pools=0' in response.stderr, response.stderr
    for sample, options in [(frames[0], dict(MOCK_VIDEO_CODECS='av1')), (frames[1], {}),
                            (frames[0] + b'\xd8\xff\xff\xff\xff\xd8', {}), (b'\x8a', {})]:
        response = invoke(packet(sample), **options)
        assert response.returncode == 1 and response.stdout == bytes(4), response.stderr
    response = invoke(packet(frames[0]), MOCK_VIDEO_FAIL='1')
    assert response.returncode == 1 and response.stdout == bytes(4), response.stderr
    print('VP9 passed with simulated Vulkan video, 22 exact NV12 replies and five refusals')

    def av1_obu(frame):
        size = len(frame)
        # The decoder uploads only the frame OBU, omitting delimiters and
        # sequence OBUs. Find that exact range independently of the helper.
        pos = 0
        while pos < size:
            start = pos
            kind = (frame[pos] >> 3) & 15
            pos += 1 + ((frame[pos] >> 2) & 1)
            length = 0
            shift = 0
            while True:
                byte = frame[pos]
                pos += 1
                length |= (byte & 127) << shift
                if not byte & 128:
                    break
                shift += 7
            pos += length
            if kind == 6:
                return frame[start:pos]
        raise AssertionError('missing AV1 frame OBU')

    frames = compressed(True, False)
    wanted = b''.join(expected(av1_obu(frame)) for frame in frames)
    verify_resident(b''.join(packet(frame, 3) for frame in frames), wanted)
    for mode in ('distinct', 'coincide'):
        response = invoke(b''.join(packet(frame, 3) for frame in frames), MOCK_VIDEO_DPB=mode, MOCK_VIDEO_CODECS='av1')
        assert not response.returncode and response.stdout == wanted, response.stderr
        assert b'MOCK_SUMMARY decodes=10 errors=0 images=0 pools=0' in response.stderr, response.stderr
    for sample, options in [(frames[0], dict(MOCK_VIDEO_CODECS='vp9')), (frames[1], {}),
                            (frames[0][:-1], {}), (bytes([0x1a, 1, 0x88]), {}),
                            (bytes([0x32] + [0x80] * 8), {}), (frames[0] + frames[1], {})]:
        response = invoke(packet(sample, 3), **options)
        assert response.returncode == 1 and response.stdout == bytes(4), response.stderr
    response = invoke(packet(frames[0], 3), MOCK_VIDEO_FAIL='1')
    assert response.returncode == 1 and response.stdout == bytes(4), response.stderr
    print('AV1 passed with simulated Vulkan video, 20 exact NV12 replies and seven refusals')

    def p010(frame, cropped=False):
        # Distinguish high-byte-only truncation, incorrect endianness and
        # bad Y/UV pitch. Check all six zero padding bits as well.
        packed = bytearray(pixels * 2)
        packed[1::2] = expected(frame)[4:]
        # A cropped HEVC image has a coded row width divisible by eight.
        # Its retained low bits therefore restart at zero on every row.
        packed[0::2] = bytes(((i % width if cropped else i) % 4) << 6 for i in range(pixels))
        return struct.pack('<I', len(packed)) + packed

    for operation, name in [(5, 'VP9 Profile 2'), (6, 'AV1 Main 10')]:
        av1 = operation == 6
        frames = compressed(av1, True)
        if av1:
            wanted = b''.join(p010(av1_obu(frame)) for frame in frames)
        else:
            wanted = b''.join(map(p010, [frames[0], *frames]))
            frames.insert(1, bytes([0x9a]))  # profile 2 redisplay
        request = b''.join(packet(frame, operation) for frame in frames)
        mapped(request, wanted)
        verify_resident(request, wanted)
        for mode in ('distinct', 'coincide'):
            response = invoke(request, MOCK_VIDEO_DPB=mode)
            assert not response.returncode and response.stdout == wanted, (mode, len(response.stdout), response.stderr)
            assert b'MOCK_SUMMARY decodes=10 errors=0 images=0 pools=0' in response.stderr, response.stderr
        for options in [dict(MOCK_VIDEO_8BIT_ONLY='1'), dict(MOCK_VIDEO_NV12_ONLY='1'), dict(MOCK_VIDEO_FAIL='1')]:
            response = invoke(packet(frames[0], operation), **options)
            assert response.returncode == 1 and response.stdout == bytes(4), response.stderr
        for frame, op in [(frames[0], operation - 3), (compressed(av1, False)[0], operation)]:
            response = invoke(packet(frame, op))
            assert response.returncode == 1 and response.stdout == bytes(4), response.stderr
        print(f'{name} passed with simulated Vulkan video, {len(frames) * 2} exact P010 replies and five refusals')

    def avc(profile='baseline', options=''):
        data = subprocess.check_output(['ffmpeg', '-v', 'error', '-f', 'lavfi', '-i',
                                        f'testsrc2=s={width}x{height}:r=24', '-frames:v', '10',
                                        '-c:v', 'libx264', '-profile:v', profile, '-x264-params',
                                        'aud=1:bframes=0:weightp=0:ref=3:keyint=6:scenecut=0:slices=2' + options,
                                        '-f', 'h264', 'pipe:1'])
        positions = [m.start() for m in re.finditer(rb'\x00\x00\x00\x01\x09', data)] + [len(data)]
        assert len(positions) == 11 and positions[0] == 0
        return [data[a:b] for a, b in zip(positions, positions[1:])]

    def slices(frame):
        positions = [m.start() for m in re.finditer(rb'\x00\x00\x00?\x01[\x21\x41\x61\x65]', frame)]
        assert len(positions) == 2, positions
        return frame[positions[0]:]

    for profile, options in [('baseline', ''), ('main', ''), ('high', ''), ('high', ':weightp=2')]:
        frames = avc(profile, options)
        wanted = b''.join(expected(slices(frame)) for frame in frames)
        for mode in ('distinct', 'coincide'):
            response = invoke(b''.join(packet(frame, 4) for frame in frames), MOCK_VIDEO_DPB=mode, MOCK_VIDEO_CODECS='h264')
            assert not response.returncode and response.stdout == wanted, (profile, mode, len(response.stdout), response.stderr)
            assert b'MOCK_SUMMARY decodes=10 errors=0 images=0 pools=0' in response.stderr, response.stderr
    verify_resident(b''.join(packet(frame, 4) for frame in frames), wanted,
                    MOCK_VIDEO_CODECS='h264,h265', MOCK_VIDEO_DPB='distinct', TEST_NO_STATUS='1')
    # CMFormatDescription adds the parameter sets ahead of an IDR.
    # An Annex B access unit remuxed from TS can already contain them.
    nals = re.split(rb'\x00\x00\x00?\x01', frames[0])
    sets = b''.join(b'\0\0\0\1' + nal for nal in nals if nal and (nal[0] & 31) in (7, 8))
    assert sets
    duplicate = invoke(packet(sets + frames[0], 4), MOCK_VIDEO_CODECS='h264')
    assert not duplicate.returncode and duplicate.stdout == expected(slices(frames[0])), duplicate.stderr
    different = bytearray(sets)
    different[7] ^= 1
    conflict = invoke(packet(sets + different + frames[0], 4), MOCK_VIDEO_CODECS='h264')
    assert conflict.returncode == 1 and conflict.stdout == bytes(4), conflict.stderr
    for sample, offered in [(frames[0], 'vp9'), (frames[1], 'h264'), (frames[0] + frames[1], 'h264'),
                            (frames[0][:20], 'h264'), (avc('high', ':fullrange=on')[0], 'h264')]:
        response = invoke(packet(sample, 4), MOCK_VIDEO_CODECS=offered)
        assert response.returncode == 1 and response.stdout == bytes(4), response.stderr
    response = invoke(packet(frames[0], 4), MOCK_VIDEO_CODECS='h264', MOCK_VIDEO_FAIL='1')
    assert response.returncode == 1 and response.stdout == bytes(4), response.stderr
    print('H.264 passed with simulated Vulkan video, 81 exact NV12 replies and seven refusals')

    def hevc(deep=True, extra=''):
        params = ('aud=1:bframes=0:ref=1:weightp=0:open-gop=0:repeat-headers=1:temporal-layers=0:'
                  'pools=1:frame-threads=1:log-level=error:keyint=6:scenecut=0')
        data = subprocess.check_output(['ffmpeg', '-v', 'error', '-f', 'lavfi', '-i',
                                        f'testsrc2=s={width}x{height}:r=24', '-frames:v', '10',
                                        '-c:v', 'libx265', '-preset', 'ultrafast',
                                        '-pix_fmt', 'yuv420p10le' if deep else 'yuv420p',
                                        '-x265-params', params + extra, '-f', 'hevc', 'pipe:1'])
        positions = [m.start() for m in re.finditer(rb'\x00\x00\x00\x01\x46\x01', data)] + [len(data)]
        assert len(positions) == 11 and positions[0] == 0
        return [data[a:b] for a, b in zip(positions, positions[1:])]

    def hevc_slice(frame):
        positions = [m.start() for m in re.finditer(rb'\x00\x00\x00?\x01[\x02\x26\x28]\x01', frame)]
        assert len(positions) == 1
        return frame[positions[0]:]

    frames = hevc()
    wanted = b''.join(p010(hevc_slice(frame), cropped=True) for frame in frames)
    mapped(b''.join(packet(frame, 7) for frame in frames), wanted, MOCK_VIDEO_CODECS='h265')
    verify_resident(b''.join(packet(frame, 7) for frame in frames), wanted,
                    MOCK_VIDEO_CODECS='h264,h265', MOCK_VIDEO_DPB='distinct', TEST_NO_STATUS='1')
    for mode in ('distinct', 'coincide'):
        response = invoke(b''.join(packet(frame, 7) for frame in frames), MOCK_VIDEO_DPB=mode, MOCK_VIDEO_CODECS='h265')
        assert not response.returncode and response.stdout == wanted, (mode, len(response.stdout), response.stderr)
        assert b'MOCK_SUMMARY decodes=10 errors=0 images=0 pools=0' in response.stderr, response.stderr
    for invalid in [frames[0][:20], frames[1], hevc_slice(frames[0]), frames[0] + frames[1],
                    hevc(False)[0], hevc(extra=':range=full')[0], hevc(extra=':bframes=2')[0]]:
        response = invoke(packet(invalid, 7), MOCK_VIDEO_CODECS='h265')
        assert response.returncode == 1 and response.stdout == bytes(4), response.stderr
    for options in [dict(MOCK_VIDEO_8BIT_ONLY='1'), dict(MOCK_VIDEO_NV12_ONLY='1'), dict(MOCK_VIDEO_FAIL='1')]:
        response = invoke(packet(frames[0], 7), MOCK_VIDEO_CODECS='h265', **options)
        assert response.returncode == 1 and response.stdout == bytes(4), response.stderr
    print('HEVC Main 10 passed with simulated Vulkan video, 20 exact P010 replies and ten refusals')
    print('Mapped output passed with four streams and both reply slots')
    if resident:
        print('Resident output passed with two simultaneous streams, six profiles, delayed reads and four refusals')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--program', type=Path, required=True)
    parser.add_argument('--vulkan', type=Path, required=True)
    parser.add_argument('--driver', type=Path, required=True, help='Ready SwiftShader libvk_swiftshader.dylib')
    parser.add_argument('--packets', type=Path, help='replay a READY_HTML_PACKETS file from html_video.mm')
    parser.add_argument('--resident', action='store_true', help='also validate device-local output with multiple decoders')
    args = parser.parse_args()
    if args.resident and args.packets:
        parser.error('test the resident corpus separately from a packet replay')
    with tempfile.TemporaryDirectory(dir=args.program.resolve().parent) as tmp:
        run(args.program.resolve(), args.vulkan.resolve(), args.driver.resolve(), Path(tmp), args.packets, args.resident)
