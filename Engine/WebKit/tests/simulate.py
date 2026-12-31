#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Exercise the Ready display path with local HTML and a software Vulkan device."""
import argparse
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
RASTER = HERE.parent / 'Raster'
ENGINE = HERE.parents[1]


def run(args, folder):
    products = args.products.resolve(strict=True)
    env = dict(os.environ, DYLD_FRAMEWORK_PATH=str(products), DYLD_LIBRARY_PATH=str(products))
    # No production display socket, driver, user profile or network page.
    mock = folder / 'mock-pages.dylib'
    output = folder / 'render.bgra'
    peer = folder / 'raster-client'
    sdk = args.vulkan.resolve(strict=True)
    driver = args.driver.resolve(strict=True)
    program = args.program.resolve(strict=True)
    subprocess.run(['xcrun', 'clang++', '-std=c++20', '-O2', '-I', sdk / 'include', '-I', ENGINE / 'Host/DirectVulkan',
                    '-dynamiclib', RASTER / 'tests/mock_pages.cpp', '-o', mock], check=True)
    command = ['env', 'RASTER_TEST_ICD=' + str(driver), 'RASTER_TEST_OUTPUT=' + str(output), str(program),
               str(sdk / 'lib/libvulkan.1.dylib'), str(mock)]
    peer.write_text('#!/bin/sh\nexec ' + shlex.join(command) + '\n')
    peer.chmod(0o700)
    env.update(READY_TEST_RASTER_PEER=str(peer), READY_TEST_RASTER_OUTPUT=str(output))
    test = 'ReadyControlsTests.BrowserTests/testWebKitVulkanRoundTrip'
    runner = subprocess.check_output(['xcrun', '--find', 'xctest'], text=True).strip()
    done = subprocess.run([runner, '-XCTest', test, args.tests.resolve(strict=True)], env=env, timeout=100,
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    print(done.stdout, flush=True)
    if done.returncode or "testWebKitVulkanRoundTrip]' passed" not in done.stdout or not output.exists():
        raise SystemExit('The live browser round trip did not pass')
    frame = 640 * 360 * 4
    if output.stat().st_size < 2 * frame:
        raise SystemExit('Expected at least two frames')
    if args.frames:
        args.frames.write_bytes(output.read_bytes())


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('products', 'tests', 'vulkan', 'driver', 'program'):
        parser.add_argument('--' + name, type=Path, required=True)
    parser.add_argument('--frames', type=Path, help='save the generated BGRA frames for inspection')
    arguments = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='ready-draw-') as folder:
        run(arguments, Path(folder))
