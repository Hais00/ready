#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Run the WebGL driver worker with the local Vulkan SwiftShader ICD."""
from pathlib import Path
import argparse
import struct
import subprocess
import tempfile

ENGINE = Path(__file__).resolve().parents[3]
VS = b'attribute vec2 position; varying vec2 uv; uniform mat4 projection; void main(){ uv=position; gl_Position=projection*vec4(position,0.,1.); }'
FS = b'precision highp float; varying vec2 uv; uniform vec4 tint; void main(){gl_FragColor=tint*vec4(uv*0.5+0.5,1.0,1.0);}'
W, H = 64, 32


def packet(vertex=VS, fragment=FS, tint=1., invalid=False, samples=0, *,
           layout=0, rgba=None, background=bytes([10, 20, 30, 255]), width=W, height=H):
    header = struct.pack('<8I', 0x314c4752, 4, 3, 1, 2, len(vertex), len(fragment), samples | (layout << 8))
    position = struct.pack('<64sI', b'position', 0x8B50)
    identity = [float(i % 5 == 0) for i in range(16)]
    projection = struct.pack('<64sI16f', b'projection', 0x8B5C, *identity)
    colors = struct.pack('<64sI4f48x', b'tint', 0x8B52, *(rgba or (1., 1., tint, 1.)))
    triangles = struct.pack('<12f', -1., -1., 0., 1., 1., -1., 0., 1., -1., 1., 0., 1.)
    previous = background * width * height
    data = header + vertex + fragment + position + projection + colors + triangles + previous
    if invalid:
        data = data[:-1]
    return struct.pack('<6I', 16, width, height, 0, 0, len(data)) + data


def ten_bit(r, g, b, a):
    return struct.pack('<I', r | (g << 10) | (b << 20) | (a << 30))


def check_precision(invoke, vertex, fragment):
    # All requests reuse the same shader. Changing only the attachment must
    # invalidate both the image and the graphics pipeline in a single worker.
    fragment = fragment.replace(b'tint*vec4(uv*0.5+0.5,1.0,1.0)', b'tint')
    half = (-0.125, 0.50048828125, 2.5, 0.8125)
    previous = struct.pack('<4e', 1.5, -0.5, 0.0009765625, 1.0)
    cases = [
        (0, (0., 0., 1., 1.), bytes([0, 0, 255, 255]), bytes([10, 20, 30, 255])),
        (1, (257/1023, 513/1023, 891/1023, 2/3), ten_bit(257, 513, 891, 2), ten_bit(13, 26, 529, 1)),
        (2, half, struct.pack('<4e', *half), previous),
    ]
    for samples in (0, 4):
        sequence = cases + cases[:1]
        data = invoke(b''.join(packet(vertex, fragment, layout=layout, samples=samples, rgba=rgba, background=bg)
                               for layout, rgba, _, bg in sequence))
        for layout, _, expected, bg in sequence:
            size, = struct.unpack_from('<I', data)
            assert size == W * H * len(bg)
            pixels, data = data[4:4+size], data[4+size:]
            assert pixels[:len(bg)] == expected, (layout, samples, pixels[:len(bg)].hex(), expected.hex())
            assert pixels[-len(bg):] == bg, (layout, samples, pixels[-len(bg):].hex(), bg.hex())
        assert not data

    # Exercise a valid packet and reply larger than 16 MiB.
    large = invoke(packet(vertex, fragment, layout=2, rgba=half, background=previous, width=2048, height=1025))
    assert struct.unpack_from('<I', large)[0] == 2048 * 1025 * 8
    assert large[4:12] == struct.pack('<4e', *half) and large[-8:] == previous
    for request in (packet(layout=3), packet(layout=256), packet(layout=2), packet(layout=1, background=previous),
                    packet(samples=2), packet(layout=2, background=previous, invalid=True),
                    struct.pack('<6I', 16, W, H, 0, 0, (32 << 20) + 1)):
        invoke(request, False)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('program', 'vulkan', 'driver'):
        parser.add_argument('--' + name, type=Path, required=True)
    args = parser.parse_args()
    driver = args.driver.resolve(strict=True)
    if driver.name != 'libvk_swiftshader.dylib' or b'SwiftShader' not in driver.read_bytes():
        raise ValueError('This test requires the Ready test SwiftShader driver')
    sdk = args.vulkan.resolve()
    with tempfile.TemporaryDirectory(dir=args.program.resolve().parent) as tmp:
        client = Path(tmp) / 'mock.dylib'
        subprocess.run(['xcrun', 'clang++', '-std=c++20', '-O2', '-I', sdk / 'include', '-I', ENGINE / 'Host/DirectVulkan',
                        '-dynamiclib', ENGINE / 'WebKit/Raster/tests/mock_pages.cpp', '-o', client], check=True)

        def invoke(request, success=True):
            result = subprocess.run([args.program.resolve(), sdk / 'lib/libvulkan.1.dylib', client],
                                    input=request, capture_output=True, timeout=30, cwd=tmp,
                                    env=dict(PATH='/usr/bin:/bin', TMPDIR=tmp, HOME=tmp,
                                             READY_WINE_GPU='0', VK_DRIVER_FILES='/dev/null', VK_ICD_FILENAMES='/dev/null',
                                             VK_LOADER_LAYERS_DISABLE='~all~', RASTER_TEST_ICD=str(driver)))
            assert result.returncode == (0 if success else 1), result.stderr
            if not success:
                assert result.stdout == bytes(4)
            return result.stdout

        v2 = VS.replace(b'attribute', b'in').replace(b'varying', b'out')
        f2 = FS.replace(b'varying', b'in').replace(b'gl_FragColor', b'color')
        v2 = b'#version 300 es\nlayout(location=0) ' + v2
        f2 = b'#version 300 es\nprecision highp float;out vec4 color;' + f2
        check_precision(invoke, v2, f2)
        data = invoke(packet() + packet(tint=0.) + packet(v2, f2, 0.5))
        for blue in (255, 0, 128):
            size, = struct.unpack_from('<I', data)
            assert size == W * H * 4
            pixels, data = data[4:4+size], data[4+size:]
            assert pixels[-4:] == bytes([10, 20, 30, 255])
            for x, y in ((5, 6), (0, 0), (12, 4), (7, 26)):
                r, g, b, a = pixels[4*(y*W+x):4*(y*W+x+1)]
                assert abs(r - (x+0.5)*255/W) < 1 and abs(g - (y+0.5)*255/H) < 1 and abs(b-blue) <= 1 and a == 255, (r,g,b,a)
        assert not data
        resolved = invoke(packet(samples=4))
        assert struct.unpack_from('<I', resolved)[0] == W * H * 4
        assert resolved[-4:] == bytes([10, 20, 30, 255])
        assert any(30 < byte < 255 for byte in resolved[6::4]), 'No partial coverage on the diagonal'
        for bad in [packet(invalid=True), packet(fragment=b'xxx'), packet(fragment=b'void main(){while(true){}}'),
                    packet(fragment=b'#extension GL_EXT_nonuniform_qualifier : require\nvoid main(){}')]:
            invoke(bad, False)
    print('WebGL Vulkan worker passed: GLSL ES 100 and 300, RGBA8, RGB10_A2, RGBA16F, MSAA, uniforms, clip position, varyings, framebuffer preservation and refusals')


if __name__ == '__main__':
    main()
