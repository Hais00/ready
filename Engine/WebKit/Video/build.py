#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Build the macOS arm64 client of ReadyGPUOwner for WebKit video."""
import argparse
import subprocess
from pathlib import Path

HERE = Path(__file__).resolve().parent
ENGINE = HERE.parents[1]
RECORDING = ENGINE / 'Host' / 'Recording'
LINUX = ENGINE / 'LinuxWine'
SOURCES = [
    HERE / 'ReadyWebVideo.cpp',
    *(RECORDING / f'Recorder{part}.cpp' for part in ('Device', 'Limits', 'Parameters', 'VulkanVideo', 'VaApi')),
]
DECODER = [
    HERE / 'ReadyWebDecoder.cpp', HERE / 'ReadyHEVC.cpp',
    *(LINUX / 'arm64' / f'Video{part}.cpp' for part in ('', 'Card', 'Mac', 'Stream')),
]
INCLUDES = [RECORDING, RECORDING.parent / 'DirectVulkan', ENGINE / 'Backend' / 'SharedLKL', LINUX / 'bridge', LINUX / 'arm64']
FRAMEWORKS = ['VideoToolbox', 'CoreMedia', 'CoreVideo', 'CoreFoundation']


def decoder_inputs(output, headers):
    """Compile the shared C readers and return flags/sources for a clang++ link with RecorderDevice.cpp."""
    output.mkdir(parents=True, exist_ok=True)
    objects = []
    for source in (HERE / 'ReadyAVC.c', ENGINE / 'Backend/tests/video/h264_pcm.c'):
        obj = output / (source.stem + '.o')
        subprocess.run(['/usr/bin/xcrun', 'clang', '-arch', 'arm64', '-std=gnu11', '-O2', '-mmacosx-version-min=11.0',
                        '-fvisibility=hidden', '-Wall', '-Wextra', '-Werror', '-I', headers, '-c', source, '-o', obj], check=True)
        objects.append(obj)
    return [
        '-Wno-parentheses', '-Wno-unused-parameter',
        *(item for path in (HERE, *INCLUDES, headers) for item in ('-I', str(path))),
        *map(str, DECODER), *map(str, objects), *(item for name in FRAMEWORKS for item in ('-framework', name)),
    ]


def build(output, headers):
    program = output / 'ReadyWebVideo'
    # As in ReadyRecorder, link for macOS 11 to preserve x18 for the Linux driver.
    subprocess.run([
        '/usr/bin/xcrun', 'clang++', '-arch', 'arm64', '-std=c++20', '-O2', '-mmacosx-version-min=11.0',
        '-fvisibility=hidden', '-Wall', '-Wextra', '-Werror', '-Wno-missing-field-initializers',
        '-Wno-missing-designated-field-initializers', *decoder_inputs(output, headers), *map(str, SOURCES),
        '-Wl,-dead_strip', '-Wl,-platform_version,macos,11.0,11.0', '-Wl,-no_fixup_chains', '-o', str(program),
    ], check=True)
    return program


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--vulkan', type=Path, required=True, help='Engine/Vulkan output containing include/')
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    print(build(args.output.resolve(), args.vulkan.resolve() / 'include'))
