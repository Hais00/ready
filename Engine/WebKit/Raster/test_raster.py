#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Run the production shader via SwiftShader and a test ReadyPagePort. No PCI or monitor."""
import argparse
import math
from pathlib import Path
import struct
import subprocess
import tempfile
import zlib

HERE = Path(__file__).resolve().parent
ENGINE = HERE.parents[1]


def draw(rect, color=0xffffffff, radius=(0, 0), clip=(0, 0, 4096, 2560), image=(0, 0, b''), replace=False):
    w, h, bgra = image
    return struct.pack('<10f6I', *rect, *clip, *radius, color, w, h, int(replace), 0, 0) + bgra


def packet(width, height, commands):
    return struct.pack('<3I', width, height, len(commands)) + commands


def pattern():
    # An unaligned extent, commands straddling tiles and a transparent background.
    return b''.join([
        draw((-5, -2, 45, 28), 0xff0000ff, clip=(1, 1, 34, 20)),
        draw((15, 2, 16, 16), 0x80ff0000, radius=(4, 4)),
        draw((36, 1, 20, 12), 0xff00ff00, radius=(10, 6)),
        draw((1, 22, 3, 1), image=(2, 1, bytes([0, 0, 255, 255, 255, 0, 0, 255]))),
        draw((10, 22, 2, 1), 0x80ffff00, image=(2, 1, bytes([128] * 4 + [255] * 4))),
        draw((0, 25, 16, 5), 0xffff0000),
        draw((1, 25, 6, 5), 0x800000ff, replace=True),
        draw((9, 25, 3, 5), 0, replace=True),
        draw((58.5, 5, 4, 5), clip=(58.25, 0, 2, 20)),
    ])


def check(pixels, width, height):
    assert len(pixels) == width * height * 4
    expected = {(2, 26): 0x80000080, (10, 26): 0, (14, 26): 0xffff0000, (0, 0): 0, (1, 1): 0xff0000ff, (15, 2): 0xff0000ff, (17, 7): 0xff80007f,
                (34, 20): 0xff0000ff, (35, 20): 0, (36, 1): 0, (46, 7): 0xff00ff00,
                (1, 22): 0xffff0000, (2, 22): 0xff800080, (3, 22): 0xff0000ff,
                (10, 22): 0x40404000, (11, 22): 0x80808000, (58, 7): 0x80808080,
                (59, 7): 0xffffffff, (60, 7): 0x40404040, (61, 7): 0}
    for (x, y), color in expected.items():
        found, = struct.unpack_from('<I', pixels, (y * width + x) * 4)
        assert all(abs(((found >> i) & 255) - ((color >> i) & 255)) <= 1 for i in range(0, 32, 8)), (
            x, y, hex(found), hex(color))


def png(path, width, height, pixels):
    # PNG stores straight RGBA. The page uses premultiplied BGRA.
    def chunk(name, data):
        return struct.pack('>I', len(data)) + name + data + struct.pack('>I', zlib.crc32(name + data))

    rows = bytearray()
    for y in range(height):
        rows.append(0)
        start = y * width * 4
        for b, g, r, a in struct.iter_unpack('4B', pixels[start:start + width * 4]):
            if 0 < a < 255:
                r, g, b = [min(255, (v * 255 + a // 2) // a) for v in (r, g, b)]
            rows.extend((r, g, b, a))
    path.write_bytes(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', width, height, 8, 6, 0, 0, 0)) +
                     chunk(b'IDAT', zlib.compress(rows)) + chunk(b'IEND', b''))


def run(args, work):
    client = work / 'mock-pages.dylib'
    data = work / 'frame.bgra'
    sdk = args.vulkan.resolve()
    subprocess.run(['xcrun', 'clang++', '-std=c++20', '-O2', '-I', sdk / 'include', '-I', ENGINE / 'Host/DirectVulkan',
                    '-dynamiclib', HERE / 'tests/mock_pages.cpp', '-o', client], check=True)

    def invoke(request, success=True, **options):
        data.unlink(missing_ok=True)
        result = subprocess.run([args.program.resolve(), sdk / 'lib/libvulkan.1.dylib', client],
                                input=request, capture_output=True, timeout=30, cwd=work,
                                env=dict(PATH='/usr/bin:/bin', TMPDIR=str(work), HOME=str(work),
                                         RASTER_TEST_ICD=str(args.driver.resolve()), RASTER_TEST_OUTPUT=str(data), **options))
        assert result.returncode == (0 if success else 1), result.stderr
        if not success:
            assert result.stdout == bytes(16), result.stderr
        return list(struct.iter_unpack('<QQ', result.stdout))

    def pq_code(nits):
        p = (nits / 10000) ** (2610 / 16384)
        return round(1023 * ((3424/4096 + (2413/128) * p) / (1 + 2392/128 * p)) ** (2523/32))

    def ab30(word):
        assert word >> 30 == 3
        return tuple((word >> shift) & 1023 for shift in (0, 10, 20))

    if args.commands:
        raw = args.commands.read_bytes()
        options = {"READY_TEST_HDR": "1"} if args.check_hdr else {}
        if args.check_wide:
            options["READY_TEST_SDR10"] = "1"
        assert invoke(packet(args.width, args.height, raw), **options) == [(1, 1)]
        image = data.read_bytes()
        assert len(image) == args.width * args.height * 4
        if args.check_wide:
            assert (args.width, args.height) == (320, 192)
            def pixel(x, y):
                return ab30(struct.unpack_from('<I', image, (320 * y + x) * 4)[0])
            p3_red, green = pixel(120, 27), pixel(120, 88)
            assert all(abs(n - v) < 3 for n, v in zip(p3_red, (903, 242, 0))), p3_red
            assert green[0] < 4 and green[1] > 1020 and green[2] < 4, green
            ramp = [pixel(x, 160)[0] for x in range(320)]
            assert ramp == sorted(ramp) and len(set(ramp)) > 256, len(set(ramp))
            print('CSS P3 red and BT.2020 green in AB3S', p3_red, green, 'distinct grays', len(set(ramp)))
        if args.check_hdr:
            assert (args.width, args.height) == (320, 192)
            # Original 10-bit fixture sample from html_video.mm. Compare
            # the signal after WebCore export and Vulkan composition.
            green = (583 - 64) / 876 - 0.164553 * (217 - 512) / 896 - 0.571353 * (137 - 512) / 896
            light = (math.exp((green - 0.55991073) / 0.17883277) + 0.28466892) / 12
            expected = pq_code(1000 * light * (0.678 * light) ** 0.2) if args.check_hdr == 'hlg' else pq_code(1000)
            for x, y in [(60, 40), (160, 96), (262, 150)]:
                red, value, blue = ab30(struct.unpack_from('<I', image, (320 * y + x) * 4)[0])
                assert red < 5 and blue < 5 and abs(value - expected) < 3, (red, value, blue, expected)
            print('WebCore to AB30 matched', args.check_hdr, expected)
        if args.check_display_route:
            # Engine/WebKit/tests/display_route.mm. The OS can pick the
            # font, but the red box and white letters must be above blue.
            assert (args.width, args.height) == (640, 360)
            def bgra(x, y):
                return struct.unpack_from('<4B', image, (640 * y + x) * 4)
            assert bgra(2, 2) == bgra(159, 79) == (0, 0, 255, 255)
            assert bgra(2, 200) == bgra(160, 79) == bgra(639, 359) == (255, 0, 0, 255)
            assert any(min(bgra(x, y)) > 220 for y in range(80, 135) for x in range(128)), 'missing glyphs'
        if args.check_canvas:
            assert (args.width, args.height) == (320, 192)
            for x, y, component in [(80, 48, 2), (240, 48, 1), (160, 144, 0)]:
                color = struct.unpack_from('<4B', image, (320 * y + x) * 4)
                assert color[3] == 255 and color[component] > 210 and all(
                    v < 40 for i, v in enumerate(color[:3]) if i != component), (x, y, color)
        if args.png:
            png(args.png, args.width, args.height, image)
        pixel_format = 'AB3S' if args.check_wide else 'AB30' if args.check_hdr else 'BGRA'
        print(f'WebCore packet: {len(raw)} bytes, {args.width}x{args.height}, {pixel_format} checksum {zlib.crc32(image):08x}')
        return

    # P010 stores every 10-bit code in the high bits of a little-endian
    # word. Grays permit an independent check of both transfer functions.
    def video(codes, transfer, u=512, v=512):
        width = len(codes)
        yuv = codes * 2 + [u, v] * (width // 2)
        return struct.pack('<10f6I', 0, 0, width, 2, 0, 0, width, 2, 0, 0,
                           0xffffffff, width, 2, 0, transfer, 0) + b''.join(struct.pack('<H', c << 6) for c in yuv)

    levels = [64, 190, 340, 500, 501, 502, 720, 940]
    pq = packet(8, 2, video(levels, 1))
    hlg = packet(8, 2, video(levels, 2))
    assert invoke(pq + hlg, READY_TEST_HDR="1") == [(1, 1), (1, 2)]
    rgb = list(map(ab30, struct.unpack('<32I', data.read_bytes())))
    for index, code in enumerate(levels):
        v = (code - 64) / 876
        mapped = min(pq_code(1000), round(1023 * v))
        assert all(abs(n - mapped) <= 1 for n in rgb[index]), (rgb, mapped)
        light = (math.exp((v - 0.55991073) / 0.17883277) + 0.28466892) / 12 if v > 0.5 else v*v/3
        expected = pq_code(1000 * light ** 1.2)
        assert all(abs(n - expected) <= 1 for n in rgb[16 + index]), (rgb, expected)
    assert rgb[3][0] < rgb[4][0] < rgb[5][0]
    # Check channel order and a UI white patch over the HDR page.
    red = video([294] * 8, 1, 387, 960)
    patch = draw((0, 0, 2, 2), 0xffffffff)
    assert invoke(packet(8, 2, red + patch), READY_TEST_HDR="1") == [(1, 1)]
    white, _, red_pixel = map(ab30, struct.unpack_from('<3I', data.read_bytes()))
    assert all(abs(n - pq_code(203)) <= 1 for n in white)
    assert red_pixel[0] > 760 and max(red_pixel[1:]) < 8, red_pixel
    assert invoke(pq) == [(1, 1)]  # no HDR lease, tone mapped to BGRA
    grays = data.read_bytes()[0:32:4]
    assert grays[0] < 2 and grays[-1] > 246 and list(grays) == sorted(grays)
    for bad in (video(levels, 3), video(levels, 1)[:-4], video(levels[:-1], 1)):
        invoke(packet(8, 2, bad), False)
    print('P010 PQ/HLG, 10-bit levels, BT.2020 channels, SDR UI white and tone mapping passed')

    # Premultiplied half floats include negative and above-one sRGB
    # components. Wide chromaticities must survive the page boundary.
    def wide(pixels, replace=0):
        return struct.pack('<10f6I', 0, 0, len(pixels), 1, 0, 0, len(pixels), 1, 0, 0,
                           0xffffffff, len(pixels), 1, replace, 3, 0) + b''.join(struct.pack('<4e', *p) for p in pixels)
    levels = [((v/1023+0.055)/1.055)**2.4 for v in range(500, 508)]
    words = wide([(v,v,v,1.) for v in levels] + [(1.22494, -0.04206, -0.01964, 1.)])
    sdr = packet(9, 1, words)
    assert invoke(sdr, READY_TEST_SDR10="1") == [(1, 1)]
    values = list(map(ab30, struct.unpack('<9I', data.read_bytes())))
    for code, sample in enumerate(values[:8], 500):
        assert sample == (code, code, code), values
    def encode(v):
        return round(1023 * (12.92*v if v <= .0031308 else 1.055*v**(1/2.4)-.055))
    assert all(abs(n-encode(v)) <= 1 for n,v in zip(values[-1], (.753833,.045744,.0))), values[-1]
    assert invoke(sdr) == [(1, 1)]
    assert data.read_bytes()[-4:] == bytes([0, 0, 255, 255])
    assert invoke(sdr + pq + sdr, READY_TEST_SDR10="1", READY_TEST_HDR="1") == [(1,1),(2,1),(3,1)]
    assert invoke(packet(1,1,wide([(0.,0.,0.,0.)], 1)), READY_TEST_SDR10="1") == [(1,1)]
    invoke(packet(9,1,words[:-4]), False)
    print("RGBA16F, eight consecutive ten-bit grays, P3 red, SDR/HDR/SDR and legacy fallback passed")

    commands = pattern()
    first = packet(65, 33, commands)
    assert invoke(first * 5 + packet(71, 37, commands)) == [(1, i + 1) for i in range(5)] + [(2, 1)]
    frames = data.read_bytes()
    size = 65 * 33 * 4
    check(frames[:size], 65, 33)
    assert frames[:size * 5] == frames[:size] * 5
    check(frames[size * 5:], 71, 37)
    if args.png:
        png(args.png, 65, 33, frames[:size])

    # Many disjoint commands, including the last pixel across tile boundaries.
    cells = b''.join(draw((x, y, 1, 1), 0xff000000 | x << 8 | y) for y in range(64) for x in range(128))
    assert invoke(packet(128, 64, cells)) == [(1, 1)]
    assert data.read_bytes() == b''.join(bytes([y, x, 0, 255]) for y in range(64) for x in range(128))
    invoke(first, False, REFUSE_SHOW='1')
    invoke(first, False, REFUSE_ALLOCATION='1')
    for invalid in [draw((float('inf'), 0, 1, 1)), draw((0, 0, 1, 1), image=(0xffffffff, 0xffffffff, b'')),
                    draw((0, 0, 4, 4), radius=(9, 9)), commands[:-4], commands[:63] + b'\1',
                    draw((0, 0, 1, 1)) * 65537, draw((0, 0, 2, 2)) * 4097]:
        invoke(packet(65, 33, invalid), False)
    invoke(packet(4097, 1, commands), False)
    invoke(struct.pack('<III', 1, 1, (80 << 20) + 4), False)
    print('ReadyWebRaster passed: Vulkan, page ring and resize, clips, source-over, corners, ellipse, UV, tint, 8192 draws and refusals')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--program', type=Path, required=True)
    parser.add_argument('--vulkan', type=Path, required=True)
    parser.add_argument('--driver', type=Path, required=True, help='Ready SwiftShader driver')
    parser.add_argument('--commands', type=Path, help='raw WebCore commands for a single page')
    parser.add_argument('--width', type=int)
    parser.add_argument('--height', type=int)
    parser.add_argument('--png', type=Path)
    parser.add_argument('--check-wide', action='store_true', help='verify the color_display.mm CSS fixture')
    parser.add_argument('--check-hdr', choices=['pq', 'hlg'], help='verify the html_video.mm P010 fixture')
    parser.add_argument('--check-canvas', action='store_true', help='verify the WebGL/WebGPU/video fixture')
    parser.add_argument('--check-display-route', action='store_true', help='verify the display_route.mm fixture')
    args = parser.parse_args()
    if (args.check_hdr or args.check_wide) and args.png:
        parser.error('AB30 is not an SDR PNG')
    if (args.check_display_route or args.check_canvas or args.check_hdr or args.check_wide) and not args.commands:
        parser.error('--check-display-route requires --commands')
    if args.commands and not (args.width and args.height):
        parser.error('provide --width and --height for raw commands')
    with tempfile.TemporaryDirectory(dir=args.program.resolve().parent) as directory:
        run(args, Path(directory))
