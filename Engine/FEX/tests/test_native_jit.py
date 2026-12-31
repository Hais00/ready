#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Check Ready's native JIT Unix call table on macOS, without a GPU or a Wine prefix."""
import os
from pathlib import Path
import subprocess
import tempfile


def main():
    source = Path(__file__).with_name('native_jit_test.cpp').resolve()
    with tempfile.TemporaryDirectory() as folder:
        root = Path(folder).resolve()
        exe = root / 'test'
        wine = root / 'ntdll.so'
        alias = root / 'other.so'
        compiler = ['xcrun', 'clang++', '-std=c++20', '-Wall', '-Wextra', '-Werror', str(source)]
        subprocess.run([*compiler, '-o', exe], check=True)
        # A foreign library can advertise the expected path as its install name.
        for out, name in [(wine, '@rpath/ntdll.so'), (alias, wine)]:
            subprocess.run([*compiler, '-DTEST_WINE_ALLOCATOR', '-dynamiclib', '-install_name', name,
                            '-o', out], check=True)
        env = {k: v for k, v in os.environ.items() if not k.startswith(('TEST_', 'READY_FEX_'))}
        subprocess.run([exe, wine], env=env, check=True)
        for path, options in [('missing', {}), (alias, {}), (wine, {'READY_FEX_NATIVE_JIT': '0'}),
                              (wine, {'TEST_LARGE_PAGE': '1'})]:
            subprocess.run([exe, path], env=dict(env, TEST_FALLBACK='1', **options), check=True)
    print('Native JIT bridge tests passed')


if __name__ == '__main__':
    main()
