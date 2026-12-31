#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Build Wine's x86-64 Linux console test payload on macOS."""

import argparse
import filecmp
import json
import os
import shutil
import subprocess
import tempfile
import time
from pathlib import Path

from build_host import HERE, git, pinned_checkout
from build_tls import verify as verify_tls, verify_client
from wine_layout import PREFIX_GRAPHICS, WOW64, install_loaders, prefix_graphics_receipt, verify_wine


# The upstream Linux build links the static PIE preloader directly and aligns
# background modules to the Apple Silicon host page size.
LINUX_CC = r'''#!/bin/sh
for argument do
    case "$argument" in
        -static-pie) static_pie=1 ;;
        -nostartfiles) no_start=1 ;;
        -shared) shared=1 ;;
    esac
done
if [ "${static_pie:-0}${no_start:-0}" = 11 ]; then
    # Keep only link inputs and the output option. The preloader uses no CRT.
    remaining=$#
    while [ "$remaining" -gt 0 ]; do
        argument=$1; shift; remaining=$((remaining - 1))
        case "$argument" in
            -o) set -- "$@" "$argument" "$1"; shift; remaining=$((remaining - 1)) ;;
            *.o) set -- "$@" "$argument" ;;
        esac
    done
    exec "$READY_WINE_LLD" -pie --no-dynamic-linker -z norelro -z max-page-size=16384 "$@"
fi
if [ "${shared:-0}" = 1 ]; then
    set -- "$@" -L"$READY_WINE_TARGET_LIB" -Wl,--as-needed -lgcc_s
fi
exec "$READY_WINE_ZIG" cc -target "$READY_WINE_TARGET" "$@"
'''

NO_GRAPHICS = ('x', 'fontconfig', 'freetype', 'gstreamer', 'pulse', 'alsa', 'cups', 'sdl', 'vulkan',
               'opengl', 'dbus', 'udev', 'usb', 'v4l2', 'gphoto', 'sane', 'pcap', 'krb5', 'oss', 'capi',
               'netapi', 'unwind', 'wayland', 'inotify', 'gnutls')
TOOLS = ('makedep', 'install', 'make_xftmpl', 'sfnt2fon/sfnt2fon', 'widl/widl', 'wine/wine',
         'winebuild/winebuild', 'winegcc/winegcc', 'wmc/wmc', 'wrc/wrc')


def configured_tree(directory):
    """The source tree that a build directory was configured for, or None."""
    makefile = directory / 'Makefile'
    if not makefile.is_file():
        return None
    for line in makefile.read_text().splitlines():
        if line.startswith('srcdir = '):
            return (directory / line.removeprefix('srcdir = ')).resolve()
    raise SystemExit(f'{makefile} does not name its source tree')


def mark_changed(previous, tree):
    """Give new times to the files that differ from the previous tree: make goes by times only,
    and a file that lost a patch has the old time of its commit."""
    now = time.time()
    for folder, _, names in os.walk(tree):
        for name in names:
            file = Path(folder, name)
            old = previous / file.relative_to(tree)
            if file.is_file() and not file.is_symlink() and not (
                    old.is_file() and filecmp.cmp(old, file, shallow=False)):
                os.utime(file, (now, now))


def build_directory(tree, directory, env, flags, targets, jobs):
    directory.mkdir(parents=True, exist_ok=True)
    previous = configured_tree(directory)
    # Every set of patches has its own source tree. A directory configured for another one would
    # build that one again, without a word.
    if previous != tree.resolve():
        if previous:
            mark_changed(previous, tree)
        subprocess.run([tree / 'configure', '--disable-tests', *flags], cwd=directory, env=env, check=True)
        if configured_tree(directory) != tree.resolve():
            raise SystemExit(f'{directory} is not configured for {tree}')
    subprocess.run(['make', f'-j{jobs}', *targets], cwd=directory, env=env, check=True)


def build_prefix_graphics(stage, mingw):
    """Build only in the new staging tree. Leave the upstream Wine files intact."""
    helper = stage / PREFIX_GRAPHICS
    helper.parent.mkdir()
    subprocess.run([mingw / 'x86_64-w64-mingw32-clang', '-O2', '-Wall', '-Wextra', '-Werror',
                    '-Wl,--no-insert-timestamp', HERE / 'prefix_graphics.c', '-ladvapi32', '-o', helper],
                   check=True)
    return prefix_graphics_receipt(stage)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for folder in ('work', 'output', 'root', 'zig', 'mingw'):
        parser.add_argument(f'--{folder}', required=True, type=Path)
    parser.add_argument('--vulkan', action='store_true', help='enable Linux Vulkan using the guest root loader')
    parser.add_argument('--wow64', action='store_true',
                        help='also build Windows i386 modules for 32-bit helpers in the 64-bit Linux process')
    parser.add_argument('--wine12-preview', action='store_true',
                        help='build the pinned Wine 12 integration for compatibility testing')
    parser.add_argument('--jobs', type=int, default=4, choices=range(1, 17), metavar='1–16')
    args = parser.parse_args()
    if args.wine12_preview and not (args.vulkan and args.wow64):
        parser.error('--wine12-preview requires --vulkan and --wow64')
    work = args.work.resolve() / 'wine12' if args.wine12_preview else args.work.resolve()
    output = args.output.resolve()
    if output.exists():
        parser.error('choose a new output directory for the Wine test build')
    tls = verify_tls(args.root)
    clients = verify_client(args.root)
    source = json.loads((HERE / 'source.json').read_text())
    if args.wine12_preview:
        from wine_preview import prepare_preview
        preview = source['winePreview']
        lock = preview['wine']
        tree = prepare_preview(work, preview)
    else:
        lock = source['wine']
        tree = work / 'wine-source' / lock['commit']
        pinned_checkout(tree, lock)
        if git(tree, 'status', '--porcelain'):
            parser.error('the Wine checkout must match its clean pinned revision')

    wrappers = work / 'target-tools/bin'
    libraries = work / 'target-tools/lib'
    wrappers.mkdir(parents=True, exist_ok=True)
    libraries.mkdir(parents=True, exist_ok=True)
    gcc = wrappers / 'x86_64-linux-gnu-gcc'
    gcc.write_text(LINUX_CC)
    gcc.chmod(0o755)
    mingw = args.mingw.resolve(strict=True) / 'bin'
    for tool in ('ar', 'ranlib', 'nm', 'objdump', 'readelf', 'strip', 'objcopy', 'ld'):
        wrapper = wrappers / f'x86_64-linux-gnu-{tool}'
        wrapper.unlink(missing_ok=True)
        wrapper.symlink_to(mingw / ('ld.lld' if tool == 'ld' else 'llvm-' + tool))
    libgcc = libraries / 'libgcc_s.so'
    libgcc.unlink(missing_ok=True)
    libgcc.symlink_to((args.root / 'usr/lib/x86_64-linux-gnu/libgcc_s.so.1').resolve(strict=True))

    path = '/opt/homebrew/opt/bison/bin:/opt/homebrew/opt/flex/bin:/usr/bin:/bin:/usr/sbin:/sbin'
    # Even a tools-only configure checks the build machine's PE compiler.
    # Prefer Apple's native tools, then resolve the prefixed llvm-mingw tools.
    env = dict(os.environ, PATH=f'{path}:{mingw}', CC='/usr/bin/clang', CXX='/usr/bin/clang++')
    tools = work / 'wine-tools'
    disabled = tuple(item for item in NO_GRAPHICS if not (args.wine12_preview and item == 'unwind'))
    build_directory(tree, tools, env, ['--enable-tools', *[f'--without-{item}' for item in disabled]],
                    [f'tools/{tool}' for tool in TOOLS], args.jobs)
    env.pop('CC')
    env.pop('CXX')
    env.update(PATH=f'{wrappers}:{mingw}:{path}', READY_WINE_ZIG=str(args.zig.resolve(strict=True)),
               READY_WINE_LLD=str(mingw / 'ld.lld'), READY_WINE_TARGET_LIB=str(libraries),
               READY_WINE_TARGET='x86_64-linux-gnu.2.41' if args.vulkan else 'x86_64-linux-gnu.2.36',
               ZIG_GLOBAL_CACHE_DIR=str(work / 'zig-cache'), ZIG_LOCAL_CACHE_DIR=str(work / 'zig-cache-local'))
    # A previous --without-gnutls configuration must never be reused.
    # Keep configured PE machine sets separate, including builds in the same work directory.
    archs = WOW64 if args.wow64 else ('x86_64',)
    build = work / ('wine-linux' + ('-vulkan' if args.vulkan else '') +
                    ('-wow64' if args.wow64 else '') + '-tls-obj')
    libdir = args.root.resolve(strict=True) / 'usr/lib/x86_64-linux-gnu'
    env.update(GNUTLS_CFLAGS=f'-I{args.root.resolve()}/usr/include', GNUTLS_LIBS=f'-L{libdir} -lgnutls')
    linker_flags = f'-Wl,-z,max-page-size=16384 -L{libdir}'
    without = set(disabled)
    without.remove('gnutls')
    if args.vulkan:
        if not (libdir / 'libvulkan.so').is_file():
            parser.error('--vulkan requires the Linux x86-64 libvulkan development package in --root')
        without.remove('vulkan')
    flags = ['--host=x86_64-linux-gnu', f'--with-wine-tools={tools}', '--prefix=/opt/wine', '--enable-win64',
             '--enable-archs=' + ','.join(archs), '--with-gnutls', 'LDFLAGS=' + linker_flags,
             *[f'--without-{item}' for item in disabled if item in without]]
    if args.vulkan:
        flags.append('--with-vulkan')
    build_directory(tree, build, env, flags, [], args.jobs)
    config = (build / 'include/config.h').read_text()
    if '#define SONAME_LIBGNUTLS "libgnutls.so.30"' not in config:
        raise SystemExit('Wine Schannel requires the pinned Linux GnuTLS headers and library')
    if not args.wine12_preview and '#define HAVE_GNUTLS_CIPHER_INIT 1' not in config:
        raise SystemExit('Wine 11 BCrypt requires GnuTLS cipher support')
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='.ready-linux-wine-', dir=output.parent) as temp:
        stage = Path(temp) / 'wine'
        paths = {'prefix': stage, 'bindir': stage / 'bin', 'libdir': stage / 'lib', 'dlldir': stage / 'lib/wine',
                 'datadir': stage / 'share', 'fontdir': stage / 'share/wine/fonts', 'nlsdir': stage / 'share/wine/nls'}
        subprocess.run(['make', 'install-lib', *[f'{key}={value}' for key, value in paths.items()]],
                       cwd=build, env=env, check=True)
        hashes = install_loaders(stage)
        for notice in ('LICENSE', 'COPYING.LIB', 'AUTHORS'):
            shutil.copy2(tree / notice, stage / notice)
        if args.wine12_preview:
            shutil.copy2(tree / 'libs/symcrypt/LICENSE.txt', stage / 'LICENSE.SymCrypt')
        receipt = {**lock, 'target': 'x86_64-linux', 'tlsSHA256': tls, 'clientLibrariesSHA256': clients,
                   'loaderSHA256': hashes,
                   'prefixGraphics': build_prefix_graphics(stage, mingw)}
        if args.vulkan:
            receipt['vulkan'] = True
        if args.wow64:
            receipt['windowsArchitectures'] = list(archs)
        (stage / 'build.json').write_text(json.dumps(receipt, indent=2) + '\n')
        verify_wine(stage, args.root, vulkan=args.vulkan)
        stage.rename(output)
    print(output / 'bin/wine')


if __name__ == '__main__':
    main()
