#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Build the Ready WebKit Vulkan raster helper with its compute shader."""
import argparse
import importlib.util
import struct
import subprocess
from pathlib import Path

HERE = Path(__file__).resolve().parent
ENGINE = HERE.parents[1]
HOST = ENGINE / 'Host'
RECORDING = HOST / 'Recording'


def build(output, headers):
    output.mkdir(parents=True, exist_ok=True)
    for name, variable, flags in [('Raster', 'shader', []), ('Resident', 'residentShader', ['-DREADY_RESIDENT=1']),
                                  ('Planes', 'planesShader', ['-DREADY_RESIDENT=1', '-DREADY_PLANES=1'])]:
        shader = output / (name + '.spv')
        subprocess.run(['glslangValidator', '-V', '--target-env', 'vulkan1.1', *flags, HERE / 'Raster.comp',
                        '-o', shader], check=True)
        subprocess.run(['spirv-val', '--target-env', 'vulkan1.1', shader], check=True)
        words = struct.iter_unpack('<I', shader.read_bytes())
        (output / (name + 'Shader.h')).write_text('constexpr uint32_t ' + variable + '[] = {\n' +
                                                   ','.join(hex(value) for value, in words) + '};\n')
    spec = importlib.util.spec_from_file_location('ready_video_build', HERE.parent / 'Video/build.py')
    video = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(video)
    decoder = video.decoder_inputs(output / 'decoder', headers)
    program = output / 'ReadyWebRaster'
    # As in ReadyRecorder the driver uses x18, preserved by the macOS 11 ABI.
    subprocess.run([
        'xcrun', 'clang++', '-std=c++20', '-O2', '-arch', 'arm64', '-mmacosx-version-min=11.0',
        '-Wall', '-Wextra', '-Werror', '-Wno-missing-field-initializers', '-Wno-missing-designated-field-initializers',
        '-I', output, '-I', headers, '-I', RECORDING, '-I', HOST / 'DirectVulkan', '-I', ENGINE / 'Backend/SharedLKL',
        '-fvisibility=hidden', HERE / 'ReadyWebRaster.cpp', RECORDING / 'RecorderDevice.cpp', *decoder,
        '-Wl,-dead_strip', '-Wl,-platform_version,macos,11.0,11.0', '-Wl,-no_fixup_chains', '-o', program
    ], check=True)
    return program


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--vulkan', type=Path, required=True, help='Engine/Vulkan output with include/')
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    print(build(args.output.resolve(), args.vulkan.resolve() / 'include'))
