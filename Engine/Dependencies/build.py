#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Build the libraries Wine's macOS side loads at run time (FreeType for fonts, GnuTLS for secure
connections, SDL2 for game controllers) for arm64, from pinned source, and make them relocatable.

Dependencies come from macOS where it has them (zlib, bzip2, iconv); GnuTLS uses the macOS trust
store. The output directory holds the libraries Wine dlopens by name (source.json "load") and
everything they need, all with @loader_path install names, ready to sit in Wine's lib/wine/aarch64-unix.

usage: build.py --sources DIR --work DIR --output DIR [--jobs N]
"""
import argparse, hashlib, json, os, shutil, subprocess, sys, tarfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
from download import download  # noqa: E402
MINIMUM_MACOS = '14.0'


def fetch(item, sources):
    name = item['url'].rsplit('/', 1)[1]
    path = sources / name
    if not path.exists():
        download(item['url'], path)
    if hashlib.sha256(path.read_bytes()).hexdigest() != item['sha256']:
        raise SystemExit(f'{path}: sha256 does not match source.json')
    return path


def otool_deps(path):
    lines = subprocess.run(['otool', '-L', str(path)], check=True, capture_output=True, text=True).stdout.splitlines()[1:]
    return [line.split()[0] for line in lines]


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--sources', type=Path, required=True)
    parser.add_argument('--work', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--jobs', type=int, default=os.cpu_count())
    args = parser.parse_args()
    lock = json.loads((HERE / 'source.json').read_text())
    work = args.work.resolve()
    prefix = work / 'prefix'
    sdk = subprocess.run(['xcrun', '--show-sdk-path'], check=True, capture_output=True, text=True).stdout.strip()
    flags = f'-arch arm64 -mmacosx-version-min={MINIMUM_MACOS} -O2 -g0'
    env = {key: value for key, value in os.environ.items()
           if not key.startswith('DYLD_') and key not in ('CPATH', 'LIBRARY_PATH', 'PKG_CONFIG_PATH', 'C_INCLUDE_PATH')}
    env.update(CC='/usr/bin/clang', CXX='/usr/bin/clang++', CFLAGS=flags, CXXFLAGS=flags, CPPFLAGS=f'-I{prefix}/include',
               LDFLAGS=f'-arch arm64 -mmacosx-version-min={MINIMUM_MACOS} -L{prefix}/lib', SDKROOT=sdk,
               MACOSX_DEPLOYMENT_TARGET=MINIMUM_MACOS, PKG_CONFIG_LIBDIR=f'{prefix}/lib/pkgconfig',
               PATH=f'/opt/homebrew/bin:/usr/bin:/bin:/usr/sbin:/sbin')
    jobs = f'-j{args.jobs}'

    def autotools(source, build, options):
        subprocess.run([str(source / 'configure'), f'--prefix={prefix}', '--host=aarch64-apple-darwin', '--enable-shared',
                        '--disable-static', *options], check=True, cwd=build, env=env)
        subprocess.run(['make', jobs], check=True, cwd=build, env=env)
        subprocess.run(['make', 'install'], check=True, cwd=build, env=env)

    def cmake(source, build, options):
        subprocess.run(['cmake', '-S', str(source), '-B', str(build), '-G', 'Ninja', '-DCMAKE_BUILD_TYPE=Release',
                        f'-DCMAKE_INSTALL_PREFIX={prefix}', '-DCMAKE_OSX_ARCHITECTURES=arm64',
                        f'-DCMAKE_OSX_DEPLOYMENT_TARGET={MINIMUM_MACOS}', f'-DCMAKE_PREFIX_PATH={prefix}',
                        '-DCMAKE_IGNORE_PREFIX_PATH=/opt/homebrew;/usr/local;/opt/local', *options], check=True, env=env)
        subprocess.run(['cmake', '--build', str(build), '--target', 'install'], check=True, env=env)

    for item in lock['sources']:
        name = item['name']
        stamp = work / f'.{name}-{item["sha256"][:12]}'
        if stamp.exists():
            continue
        source = work / 'src' / name
        if source.exists():
            shutil.rmtree(source)
        source.mkdir(parents=True)
        with tarfile.open(fetch(item, args.sources.resolve())) as contents:
            contents.extractall(source, filter='tar')
        source = next(source.iterdir())
        build = work / 'build' / name
        if build.exists():
            shutil.rmtree(build)
        build.mkdir(parents=True)
        if name == 'libpng':
            cmake(source, build, ['-DPNG_SHARED=ON', '-DPNG_STATIC=OFF', '-DPNG_FRAMEWORK=OFF', '-DPNG_TESTS=OFF', '-DPNG_TOOLS=OFF'])
        elif name == 'freetype':
            cmake(source, build, ['-DBUILD_SHARED_LIBS=ON', '-DFT_REQUIRE_ZLIB=ON', '-DFT_REQUIRE_BZIP2=ON', '-DFT_REQUIRE_PNG=ON',
                                  '-DFT_DISABLE_BROTLI=ON', '-DFT_DISABLE_HARFBUZZ=ON'])
        elif name == 'gmp':
            autotools(source, build, ['--enable-cxx'])
        elif name in ('nettle', 'libtasn1'):
            autotools(source, build, ['--disable-doc'] if name == 'libtasn1' else ['--disable-documentation'])
        elif name == 'gnutls':
            autotools(source, build, ['--disable-doc', '--disable-tests', '--disable-libdane', '--without-p11-kit',
                                      '--without-idn', '--with-included-unistring', '--disable-cxx', '--disable-tools',
                                      '--without-zlib', '--without-zstd', '--without-brotli'])
        elif name == 'SDL2':
            cmake(source, build, ['-DSDL_SHARED=ON', '-DSDL_STATIC=OFF', '-DSDL_TEST=OFF'])
        stamp.write_text('ok\n')

    # The closure of the loaded libraries, made relocatable: every reference into the prefix becomes
    # @loader_path/<name>, so the set works from any directory Wine looks in.
    output = args.output.resolve()
    if output.exists():
        shutil.rmtree(output)
    output.mkdir(parents=True)
    pending, done = list(lock['load']), set()
    while pending:
        name = pending.pop()
        if name in done:
            continue
        done.add(name)
        real = (prefix / 'lib' / name).resolve()
        target = output / name
        shutil.copy2(real, target)
        target.chmod(0o755)
        subprocess.run(['install_name_tool', '-id', f'@loader_path/{name}', str(target)], check=True)
        for dependency in otool_deps(target):
            if dependency.startswith((str(prefix), '@rpath/')):
                base = dependency.rsplit('/', 1)[1]
                subprocess.run(['install_name_tool', '-change', dependency, f'@loader_path/{base}', str(target)], check=True)
                pending.append(base)
        subprocess.run(['codesign', '--force', '--sign', '-', str(target)], check=True)
    notices = output / 'notices'
    for item in lock['sources']:
        source = next((work / 'src' / item['name']).iterdir())
        for file in source.iterdir():
            if file.is_file() and any(word in file.name.upper() for word in ('COPYING', 'LICENSE', 'LICENCE')):
                (notices / item['name']).mkdir(parents=True, exist_ok=True)
                shutil.copy2(file, notices / item['name'] / file.name)
    print(f'dependencies: {output} ({", ".join(sorted(done))})')


if __name__ == '__main__':
    main()
