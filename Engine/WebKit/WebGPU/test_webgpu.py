#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Submit ordinary WGSL to the production Ready driver path with SwiftShader."""
import argparse
import os
from pathlib import Path
import struct
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
ENGINE = HERE.parents[1]
def words(*v):
    return struct.pack('<' + 'I'*len(v), *v)


def text(value):
    data = value.encode()
    return words(len(data)) + data


def frame(width, height, data):
    return words(17, width, height, 0, 0, len(data)) + data


def compute(factor):
    src = f'''@group(0) @binding(0) var<storage, read_write> values: array<u32>;
    @compute @workgroup_size(4) fn run(@builtin(global_invocation_id) id: vec3u) {{
        values[id.x] = values[id.x] * {factor}u + 7u;
    }}'''
    return frame(1, 1, words(0x31574752, 2) + text(src) + text('run') +
                 words(2, 1, 1, 0, 1, 0, 0, 2, 32, *range(8)))


def render(width, height, color, fmt=1, clear=(0, 0, 1, 1)):
    vs = '@vertex fn v(@location(0) pos: vec2f) -> @builtin(position) vec4f {return vec4f(pos,0,1);}'
    fs = '@group(0) @binding(0) var<uniform> c: vec4f; @fragment fn f() -> @location(0) vec4f {return c;}'
    return frame(width, height, words(0x31574752,1,fmt,3,0,0) + struct.pack('<4f', *clear) +
                 text(vs) + text('v') + text(fs) + text('f') + words(1,8,0,1,1,0,0,3,1,0,0,2) +
                 words(0,0,3,24) + struct.pack('<6f',-0.8,-0.8,0.8,-0.8,0,0.8) +
                 words(0,0,0,16) + struct.pack('<4f',*color))


def run(sdk, driver, program, work):
    mock = work / 'mock.dylib'
    subprocess.run(['xcrun','clang++','-std=c++20','-O2','-dynamiclib','-I',sdk/'include',
                    '-I',ENGINE/'Host/DirectVulkan', HERE.parent/'Raster/tests/mock_pages.cpp','-o',mock],check=True)
    def submit(request, success=True):
        result = subprocess.run([program, sdk/'lib/libvulkan.1.dylib', mock], input=request,
                                env={'RASTER_TEST_ICD': str(driver), 'HOME': str(work), 'TMPDIR': str(work)},
                                capture_output=True, timeout=60)
        if not success:
            assert result.returncode != 0 and not result.stdout, result.stderr
            return
        assert result.returncode == 0, result.stderr
        assert b'READY_WEBGPU Vulkan 1ae0:c0de' in result.stderr
        output = result.stdout
        replies = []
        while output:
            size, = struct.unpack_from('<I', output)
            assert size and len(output) >= size+4
            replies.append(output[4:size+4])
            output = output[4+size:]
        return replies
    a, b, c, d = submit(compute(3) + render(65,49,(1,0,0,1)) + render(96,64,(0,1,0,1)) + compute(5))
    assert a == words(*(i*3+7 for i in range(8)))
    assert d == words(*(i*5+7 for i in range(8)))
    for data, w, h, expected in [(b,65,49,0xffff0000),(c,96,64,0xff00ff00)]:
        assert len(data) == w*h*4
        def pixel(x,y):
            return struct.unpack_from('<I', data, (y*w+x)*4)[0]
        assert pixel(w//2,h//2)==expected and pixel(0,0)==0xff0000ff
        assert pixel(w//4,h//5)==0xff0000ff and pixel(w//4,4*h//5)==expected
    # Match the byte layout used by Metal. Pick values that would change
    # if they passed through an 8-bit surface, an sRGB curve, a BGR swizzle
    # or a [0,1] clamp on the way back.
    clear10 = (7 / 1023, 231 / 1023, 1003 / 1023, 1 / 3)
    color10 = (998 / 1023, 17 / 1023, 511 / 1023, 2 / 3)
    clear16 = (-0.125, 1.25, 4, 0.5)
    color16 = (4.5, -1.25, 0.3125, 1.5)
    packed10 = (words(7 | 231 << 10 | 1003 << 20 | 1 << 30),
                words(998 | 17 << 10 | 511 << 20 | 2 << 30))
    packed16 = (struct.pack('<4e', *clear16), struct.pack('<4e', *color16))
    for fmt, clear, color, packed, large in [(4, clear10, color10, packed10, (4096, 2048)),
                                            (5, clear16, color16, packed16, (4096, 1024))]:
        for w, h in [(65, 49), (128, 64), large]:
            data, = submit(render(w, h, color, fmt, clear))
            stride = len(packed[0])
            assert len(data) == w * h * stride

            def check_pixel(x, y, expected):
                start = (y * w + x) * stride
                raw = data[start:start + stride]
                assert raw == expected, (fmt, x, y, raw.hex(), expected.hex())

            check_pixel(0, 0, packed[0])
            check_pixel(w - 1, h - 1, packed[0])
            check_pixel(w // 2, h // 2, packed[1])
            check_pixel(w // 4, h // 5, packed[0])
            check_pixel(w // 4, 4 * h // 5, packed[1])

    # sRGB encoding is performed by the texture format for RGB only.
    # Check linear UNORM in the same submission, including BGRA ordering.
    for fmt in range(4):
        color = (0.125, 0.25, 0.75, 0.375)
        clear = (0.75, 0.25, 0.125, 0.625)
        data, = submit(render(65, 49, color, fmt, clear))
        for index, value in [(0, clear), (24 * 65 + 32, color)]:
            rgb = value[:3] if fmt % 2 == 0 else value[2::-1]
            if fmt >= 2:
                rgb = tuple(1.055 * v ** (1 / 2.4) - 0.055 for v in rgb)
            expected = [round(255 * v) for v in (*rgb, value[3])]
            found = data[index * 4:index * 4 + 4]
            assert all(abs(a - b) <= 1 for a, b in zip(found, expected)), (fmt, index, list(found), expected)

    for bad in [frame(1,1,words(5)), compute(1)[:-1], compute(1).replace(b'@compute', b'@INVALID'),
                words(17,4097,1,0,0,4)+words(1), render(1,1,color16,6),
                render(4096,1025,color16,5), render(4096,2049,color10,4),
                render(1,1,color16,5,(0,0,float('nan'),1))]:
        submit(bad, False)
    print("WebGPU Vulkan passed: compute, WGSL, 6 color formats, clear and uniform pixels, "
          "padded rows, two 32 MiB replies and 8 refusals")


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    for key in ('vulkan','driver','program'):
        parser.add_argument('--'+key,type=Path,required=True)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(dir=args.program.resolve().parent) as work:
        run(args.vulkan.resolve(), args.driver.resolve(), args.program.resolve(), Path(work))
