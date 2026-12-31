#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Cross-build the offline AArch64 Linux libdrm fixture from the same release as RADV."""
from pathlib import Path
import re
import tarfile

from test_multiprocess import ENGINE, TESTS, digest


def build(suite, archive, zig):
    recipe = (ENGINE / 'RADV/build-linux.sh').read_text()
    lock = re.search(r'^fetch https://dri\.freedesktop\.org/libdrm/(libdrm-[\d.]+)\.tar\.xz libdrm\.tar\.xz '
                     r'([a-f0-9]{64})$', recipe, re.M)
    if not lock or digest(archive) != lock[2]:
        raise ValueError('libdrm does not match the RADV lock')
    if suite.shell([zig, 'version']).strip() != '0.16.0':
        raise ValueError('Use the Zig toolchain pinned for Linux Wine')
    work = suite.work / 'drm'
    work.mkdir(mode=0o700)
    env = dict(ZIG_LOCAL_CACHE_DIR=str(work / 'cache'), ZIG_GLOBAL_CACHE_DIR=str(work / 'global'),
               HOME=str(work))
    with tarfile.open(archive, 'r:xz') as tar:
        tar.extractall(work, filter='data')
    source = work / lock[1]
    out = work / 'obj'
    ini = work / 'linux.ini'
    cc = [str(zig), 'cc', '-target', 'aarch64-linux-gnu.2.36', '-ffixed-x18', '-mno-outline-atomics']
    ini.write_text(f"""[binaries]
c = {cc!r}
ar = '/opt/homebrew/opt/llvm@19/bin/llvm-ar'
strip = '/opt/homebrew/opt/llvm@19/bin/llvm-strip'
[host_machine]
system = 'linux'
cpu_family = 'aarch64'
cpu = 'aarch64'
endian = 'little'
""")
    # Keep host tools and generated files out of the production RADV build.
    flags = [f'-D{name}=disabled' for name in ('intel', 'radeon', 'nouveau', 'vmwgfx', 'etnaviv',
             'freedreno', 'vc4', 'omap', 'exynos', 'tegra', 'cairo-tests', 'man-pages', 'valgrind')]
    suite.shell(['meson', 'setup', '--cross-file', ini, '--wrap-mode=nodownload', out, source,
                 '-Dbuildtype=release', '-Ddefault_library=static', '-Damdgpu=enabled', *flags,
                 '-Dtests=false', '-Dc_args=-fPIC -ffunction-sections -fdata-sections -g0'], env=env)
    suite.shell(['ninja', '-C', out, '-j', '2', 'libdrm.a'], env=env)
    symbols = work / 'symbols.map'
    symbols.write_text('{ global: ready_drm_probe; local: *; };\n')
    probe = work / 'libdrm-probe.so'
    suite.shell([*cc, '-shared', '-fPIC', '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections',
                 f'-Wl,--version-script={symbols}', '-fvisibility=hidden', '-O2', '-g0', '-I', source,
                 '-I', source / 'include/drm', TESTS / 'libdrm_linux.c', out / 'libdrm.a', '-o', probe],
                env=env)
    suite.results['libdrm'] = dict(version=lock[1], archive=lock[2], elf=digest(probe))
    return probe
