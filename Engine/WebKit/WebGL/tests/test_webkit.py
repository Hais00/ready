#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Run the WKWebView switch test with the patched frameworks and SwiftShader."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
ENGINE = HERE.parents[2]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('program', 'vulkan', 'driver', 'frameworks'):
        parser.add_argument('--' + name, type=Path, required=True)
    args = parser.parse_args()
    driver = args.driver.resolve(strict=True)
    if driver.name != 'libvk_swiftshader.dylib' or b'SwiftShader' not in driver.read_bytes():
        raise ValueError('This test requires the Ready test SwiftShader driver')
    sdk = args.vulkan.resolve()
    with tempfile.TemporaryDirectory(dir=args.program.resolve().parent) as tmp:
        client, host = Path(tmp) / 'mock.dylib', Path(tmp) / 'webgl'
        subprocess.run(['xcrun', 'clang++', '-std=c++20', '-O2', '-I', sdk / 'include', '-I', ENGINE / 'Host/DirectVulkan',
                        '-dynamiclib', ENGINE / 'WebKit/Raster/tests/mock_pages.cpp', '-o', client], check=True)
        subprocess.run(['xcrun', 'clang++', '-std=c++20', '-fobjc-arc', '-framework', 'AppKit', '-framework', 'WebKit',
                        HERE / 'webgl.mm', '-o', host], check=True)
        frameworks = str(args.frameworks.resolve())
        subprocess.run([host, '--webkit', args.program.resolve(), sdk / 'lib/libvulkan.1.dylib', client, driver],
                       check=True, timeout=90, env=dict(os.environ, DYLD_FRAMEWORK_PATH=frameworks, DYLD_LIBRARY_PATH=frameworks))


if __name__ == '__main__':
    main()
