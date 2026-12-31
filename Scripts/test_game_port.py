#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Games on the monitor of the card's owner, offline: SwiftShader, the real broker
and a monitor made of a clock. No card, no window, no Wine.

port-present  pixels, pacing, latency, the menu, the loss of the monitor, recreation,
              several swapchains and devices, Ready's layers (ReadyPortPresent.cpp)
port-layer    what a Windows game on ARM64 gets from Wine's Vulkan layer
vk-uploads    direct Vulkan buffer and image transfers on a simulated discrete device
linux-port    the resident display module as a title host, and the guest's swapchains
              and devices, one after the other

Each program runs plain, with address and undefined behaviour checks, and with
thread checks.
"""
from __future__ import annotations

import argparse
from pathlib import Path
import subprocess
import sys
import tempfile

from build_display_library import qt_compile_flags
from test_multiprocess import BACKEND, DIRECT, DISPLAY, LINUX, ROOT, TELEMETRY, offline

SHARED = BACKEND / 'SharedLKL'
VARIANTS = {'plain': [], 'address': ['-fsanitize=address,undefined', '-fno-sanitize-recover=all'], 'thread': ['-fsanitize=thread']}


def run(work, command, *, launch=False, env=None):
    try:
        return offline(work, command, launch=launch, timeout=600, extra=env)
    except subprocess.CalledProcessError as error:
        print(error.stdout[-2000:], error.stderr[-4000:], file=sys.stderr)
        raise


def build(work, checks, options):
    sdk = options.engine_build / 'vulkan'
    pyrowave = options.engine_build / 'pyrowave'
    common = ['-O1', '-g', '-mmacosx-version-min=26.5', '-arch', 'arm64', *checks, '-I', sdk / 'include', '-I', DIRECT, '-I', SHARED,
              '-I', TELEMETRY / 'include', '-I', pyrowave]
    objects = {}

    def add(source, *flags, cxx=False):
        target = objects[source.stem] = work / (source.stem + '.o')
        run(work, ['clang++' if cxx else 'clang', *common, *flags, '-c', source, '-o', target])

    add(SHARED / 'Scanout.c', '-std=gnu11')
    add(SHARED / 'Pages.c', '-std=gnu11')
    add(TELEMETRY / 'ReadyTelemetry.c')
    strict = ['-std=c++17', '-fvisibility=hidden', '-Wall', '-Wextra', '-Werror', '-Wno-missing-field-initializers']
    for name in ('ReadyPortPresent', 'ReadyNativePresentLayers', 'ReadyPresentPainter', 'ReadyKmsSwapchain'):
        add(DIRECT / (name + '.cpp'), *strict, cxx=True)
    presenter = list(objects.values())
    add(DIRECT / 'ReadyVulkanPresentPyroWave.mm', '-std=c++17', '-fobjc-arc', '-fvisibility=hidden', cxx=True)
    add(DIRECT / 'ReadyVulkanUploads.cpp', '-std=c++17', '-fvisibility=hidden', cxx=True)
    add(DIRECT / 'ReadyVulkanPresent.m', '-fobjc-arc', '-fvisibility=hidden')
    layer = list(objects.values())
    add(DIRECT / 'ReadyDirectVulkan.c')
    test = ['clang++', *common, '-std=c++20', '-Wno-deprecated', '-Wno-macro-redefined', '-Wl,-export_dynamic']
    frameworks = [x for name in ('Metal', 'QuartzCore', 'AppKit', 'IOSurface') for x in ('-framework', name)]
    encoder = [pyrowave / 'ReadyPyrowave.dylib', '-Wl,-rpath,' + str(pyrowave)]
    run(work, [*test, DIRECT / 'tests/port-present.cpp', *presenter, '-o', work / 'port-present'])
    run(work, [*test, '-fobjc-arc', DIRECT / 'tests/port-layer.mm', *layer, *encoder, *frameworks, '-o', work / 'port-layer'])
    run(work, [*test, *qt_compile_flags(options.qt), '-I', DIRECT.parent, '-I', ROOT / 'Engine/Backend/src', '-I', ROOT / 'Sources/ReadyHostedView/include',
               DISPLAY / 'tests/linux_port.cpp', DISPLAY / 'ReadyLibraryChannel.cpp', LINUX / 'vulkan/ReadyLinuxVulkan.cpp',
               objects['ReadyDirectVulkan'], *layer, *encoder, *frameworks, '-framework', 'Security', '-framework', 'CoreFoundation',
               '-o', work / 'linux-port'])
    run(work, [*test, '-DREADY_TEST_PRESENT', DIRECT / 'tests/vulkan-uploads.cpp', *layer, *encoder, *frameworks,
               '-o', work / 'vk-uploads'])
    return dict(READY_TEST_ICD=str(options.icd), TSAN_OPTIONS='halt_on_error=1', QT_QPA_PLATFORM='offscreen', HOME=str(work),
                CFFIXED_USER_HOME=str(work), QT_VULKAN_LIB=str(sdk / 'lib/libvulkan.1.dylib'), READY_DISPLAY_LIBRARY_SCENE='/none')


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--engine-build', type=Path, required=True, help='with vulkan/ and pyrowave/')
    parser.add_argument('--icd', type=Path, required=True, help='SwiftShader')
    parser.add_argument('--qt', type=Path, required=True)
    parser.add_argument('--work', type=Path, help='parent of the temporary build')
    parser.add_argument('--only', choices=VARIANTS, action='append')
    options = parser.parse_args()
    for name in options.only or VARIANTS:
        with tempfile.TemporaryDirectory(prefix='ready-port-', dir=options.work) as folder:
            work = Path(folder).resolve()
            env = build(work, VARIANTS[name], options)
            for backend in ('darwin', 'present', 'linux'):
                output = run(work, [work / 'vk-uploads', options.icd, backend], launch=True, env=env)
                print(f'== vk-uploads {backend} {name}\n{output.stdout}', end='', flush=True)
            for program in ('port-present', 'port-layer', 'linux-port'):
                output = run(work, [work / program, work], launch=True, env=env).stdout
                print(f'== {program} {name}\n{output}', end='', flush=True)


if __name__ == '__main__':
    main()
