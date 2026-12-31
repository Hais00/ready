#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Check the PyroWave clock, block layout and optional offscreen Vulkan/Metal pipeline."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

TESTS = Path(__file__).resolve().parent
ROOT = TESTS.parents[2]
DIRECT = ROOT / 'Engine/Host/DirectVulkan'
NATIVE = ROOT / 'NativeEmbedding'
TELEMETRY = ROOT / 'Sources/ReadyTelemetry'
AUDIO = ROOT / 'Sources/ReadyHostedView'


def run(*args, seconds=100, **env):
    subprocess.run(args, cwd=ROOT, timeout=seconds, check=True, env=dict(os.environ, **env))


def check_cpu(tmp):
    flags = ['-O2', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined', '-fno-sanitize-recover=all']
    run('/usr/bin/clang++', '-std=c++17', *flags, '-I', NATIVE, TESTS / 'blocks.cpp', '-o', tmp / 'blocks')
    run(tmp / 'blocks')
    run('/usr/bin/clang', '-std=c11', *flags, '-I', DIRECT, '-I', AUDIO, '-I', TELEMETRY / 'include',
        DIRECT / 'tests/av-clock.c', '-o', tmp / 'av-clock')
    run(tmp / 'av-clock')


def check_metal(opts, tmp):
    lib = opts.app / 'Contents/Frameworks'
    # Qt deployment rewrites dependencies to @executable_path/../Frameworks.
    # Give the standalone test the same layout without changing the app.
    tools = tmp / 'Contents/MacOS'
    tools.mkdir(parents=True)
    (tools.parent / 'Frameworks').symlink_to(lib, target_is_directory=True)
    sdk = opts.sdk / 'include'
    metal = opts.source / 'metal'
    flags = ['-O3', '-std=c++17', '-Wall', '-Wextra', '-Wno-missing-field-initializers']
    frameworks = ['-framework', 'Metal', '-framework', 'QuartzCore', '-framework', 'Foundation']
    run('/usr/bin/clang++', *flags, '-I', opts.source, '-I', metal, '-isystem', sdk, TESTS / 'readback.cpp',
        metal / 'pyrowave_bitstream.cpp', lib / 'libpyrowave-shared.1.dylib', '-Wl,-rpath,' + str(lib), '-o', tmp / 'readback')
    run('/usr/bin/clang++', *flags, '-fobjc-arc', '-I', metal, '-I', NATIVE, TESTS / 'metal-frames.mm',
        metal / 'pyrowave_bitstream.cpp', lib / 'ReadyPyrowave.dylib', '-Wl,-rpath,' + str(lib),
        *frameworks, '-o', tmp / 'metal-frames')
    run('/usr/bin/clang', '-std=c11', '-O2', '-I', TELEMETRY / 'include', '-c', TELEMETRY / 'ReadyTelemetry.c',
        '-o', tmp / 'telemetry.o')
    run('/usr/bin/clang++', *flags, '-fobjc-arc', '-I', DIRECT, '-I', TELEMETRY / 'include', '-isystem', sdk,
        TESTS / 'live-stream.mm', tmp / 'telemetry.o', *frameworks, '-o', tools / 'live')
    env = dict(HOME=str(tmp), TMPDIR=str(tmp)+'/', XDG_CACHE_HOME=str(tmp), MESA_SHADER_CACHE_DISABLE='true',
               LP_NUM_THREADS='2', LP_NATIVE_VECTOR_WIDTH='512', READY_TEST_STREAM_WIDTH='640',
               READY_TEST_METAL_ITERATIONS='0', READY_PYROWAVE_TIMING='1', READY_AV_SYNC='1')
    fixtures = tmp / 'frames'
    fixtures.mkdir()
    run(tmp / 'readback', opts.lvp, fixtures, READY_TEST_4K='1', seconds=450, **env)
    packets = sorted(fixtures.glob('*.packet'))
    if len(packets) != 40:
        raise RuntimeError('Expected forty frames from the Vulkan encoder')
    run(tmp / 'metal-frames', *packets, seconds=450, **env)
    for backend in ('darwin', 'linux'):
        for mode, scheduling, direct in (('auto', 'on', '1'), ('auto', 'on', '0'), ('immediate', 'on', '1'),
                                         ('mailbox', 'on', '1'), ('fifo', 'on', '1'), ('fifo', 'off', '1')):
            print('Checking', backend, mode, scheduling, direct, flush=True)
            clock = tmp / f'{backend}-{mode}-{scheduling}-{direct}.bin'
            run(tools / 'live', opts.lvp, lib / 'ReadyVulkanPresent.dylib', clock,
                *(['darwin'] if backend == 'darwin' else []), READY_PRESENT_MODE=mode, READY_PRESENT_ASYNC=scheduling,
                READY_PYROWAVE_PREPARED=direct, seconds=360, **env)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--work', type=Path, help='parent directory for temporary builds')
    parser.add_argument('--app', type=Path, help='Ready.app or ReadyEngine.app for offscreen Metal checks')
    parser.add_argument('--sdk', type=Path, help='Ready Vulkan build directory containing include/')
    parser.add_argument('--source', type=Path, help='patched PyroWave source tree prepared by build.py')
    parser.add_argument('--lvp', type=Path, help='macOS libvulkan_lvp.dylib for the CPU encoder')
    opts = parser.parse_args()
    inputs = ('app', 'sdk', 'source', 'lvp')
    if any(getattr(opts, item) for item in inputs):
        for item in inputs:
            path = getattr(opts, item)
            if not path:
                parser.error('Offscreen tests require --app, --sdk, --source and --lvp together')
            setattr(opts, item, path.resolve(strict=True))
    with tempfile.TemporaryDirectory(dir=opts.work, prefix='pyrowave-') as name:
        tmp = Path(name).resolve()
        check_cpu(tmp)
        if opts.app:
            check_metal(opts, tmp)
        print('PyroWave checks passed', flush=True)


if __name__ == '__main__':
    main()
