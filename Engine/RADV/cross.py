# SPDX-License-Identifier: MIT
"""Cross build of RADV and VA-API for Linux AArch64 on macOS, without a virtual machine (build.py runs it).

Homebrew's clang and lld compile against a small Debian 13 root unpacked from the packages pinned in
source.json; nothing of that root is ever executed. The Mesa options are those of build-linux.sh.
The work directory keeps its build trees: a changed patch recompiles only what it touches.
"""
import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile

HERE = Path(__file__).resolve().parent
import mesa_license
sys.path.insert(0, str(HERE.parent / 'LinuxWine'))
from build_tls import obtain  # noqa: E402  the pinned Debian packages, checked, from the pool or Debian's archive

CODECS = 'h264dec,h264enc,h265dec,h265enc,av1dec,av1enc,vp9dec'
MESA = ['-Dbuildtype=release', '-Db_ndebug=true', '-Dprefer_static=true', '-Dplatforms=', '-Dglx=disabled', '-Degl=disabled',
        '-Dgbm=disabled', '-Dopengl=false', '-Dgles1=disabled', '-Dgles2=disabled', '-Dllvm=disabled', f'-Dvideo-codecs={CODECS}',
        '-Dzstd=disabled', '-Dexpat=disabled', '-Dxmlconfig=disabled', '-Dvalgrind=disabled', '-Dlibunwind=disabled',
        '-Dlmsensors=disabled', '-Dbuild-tests=false', '-Dvulkan-layers=', '-Dtools=', '-Dandroid-libbacktrace=disabled']
DRM = ['-Dbuildtype=release', '-Ddefault_library=static', '-Damdgpu=enabled', '-Dtests=false',
       *(f'-D{name}=disabled' for name in ('intel', 'radeon', 'nouveau', 'vmwgfx', 'etnaviv', 'freedreno', 'vc4', 'omap',
                                           'exynos', 'tegra', 'cairo-tests', 'man-pages', 'valgrind'))]
# libdrm_amdgpu's private handle_table_* have the names of Mesa's own (other signatures). The VA driver links both.
RENAMED = ' '.join(f'-Dhandle_table_{name}=drm_amdgpu_handle_table_{name}' for name in ('insert', 'remove', 'lookup', 'fini'))
# elfutils' tsearch wrappers: Debian ships them in libdw, not in the static libelf.
EU_SEARCH = '''#define _GNU_SOURCE
#include <search.h>
typedef struct { void *root; } search_tree_prefix;
typedef int (*cmp_fn)(const void *, const void *);
void *eu_tsearch(const void *key, search_tree_prefix *tree, cmp_fn compare) { return tsearch(key, &tree->root, compare); }
void *eu_tfind(const void *key, search_tree_prefix *tree, cmp_fn compare) { return tfind(key, &tree->root, compare); }
void *eu_tdelete(const void *key, search_tree_prefix *tree, cmp_fn compare) { return tdelete(key, &tree->root, compare); }
void eu_tdestroy(search_tree_prefix *tree, void (*free_node)(void *)) { tdestroy(tree->root, free_node); tree->root = 0; }
void eu_search_tree_init(search_tree_prefix *tree) { tree->root = 0; }
void eu_search_tree_fini(search_tree_prefix *tree, void (*free_node)(void *)) { tdestroy(tree->root, free_node); tree->root = 0; }
'''
LIB = 'usr/lib/aarch64-linux-gnu'


def run(*command, **options):
    subprocess.run([str(part) for part in command], check=True, **options)


def fetch(record, sources):
    target = sources / record['file']
    if not target.exists():
        partial = target.with_name(target.name + '.part')
        run('curl', '--fail', '--silent', '--show-error', '--location', '--proto', '=https', '--proto-redir', '=https',
            '--connect-timeout', '30', '--speed-limit', '1000', '--speed-time', '60', '--retry', '6', record['url'], '-o', partial)
        partial.replace(target)
    if hashlib.sha256(target.read_bytes()).hexdigest() != record['sha256']:
        raise SystemExit(f'Incorrect sha256 for {target}')
    return target


def unpack(archive, target):
    """The single top directory of a source archive becomes TARGET."""
    with tarfile.open(archive) as tar:
        tar.extractall(target.with_name(target.name + '.new'), filter='data')
    fresh = target.with_name(target.name + '.new')
    top, = fresh.iterdir()
    return top


def replace_tree(fresh, target):
    """Make TARGET equal to FRESH, touching only the files that differ, so that ninja rebuilds only those."""
    seen = set()
    for source in fresh.rglob('*'):
        name = source.relative_to(fresh)
        seen.add(name)
        kept = target / name
        if source.is_symlink():
            if not kept.is_symlink() or os.readlink(kept) != os.readlink(source):
                kept.unlink(missing_ok=True)
                kept.symlink_to(os.readlink(source))
        elif source.is_dir():
            kept.mkdir(parents=True, exist_ok=True)
        elif not kept.is_file() or kept.read_bytes() != source.read_bytes():
            kept.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy(source, kept)
    for kept in sorted(target.rglob('*'), reverse=True):
        if kept.relative_to(target) not in seen:
            kept.rmdir() if kept.is_dir() and not kept.is_symlink() else kept.unlink()


def sysroot(packages, root):
    """Debian's development files. Absolute links become relative: nothing may point into the Mac."""
    for archive in packages:
        with subprocess.Popen(['/usr/bin/ar', '-p', str(archive), 'data.tar.xz'], stdout=subprocess.PIPE) as data:
            with tarfile.open(fileobj=data.stdout, mode='r|xz') as tar:
                tar.extractall(root, filter='tar')
    for link in root.rglob('*'):
        if link.is_symlink() and os.readlink(link).startswith('/'):
            target = root / os.readlink(link).lstrip('/')
            link.unlink()
            link.symlink_to(os.path.relpath(target, link.parent))
    if not (root / 'lib').exists():
        (root / 'lib').symlink_to('usr/lib')  # libc.so names /lib/aarch64-linux-gnu/libc.so.6


def tools():
    """Homebrew's prefix, the folder of clang, the linker and the archiver."""
    brew = Path(subprocess.check_output(['brew', '--prefix'], text=True).strip())
    llvm, lld = brew / 'opt/llvm/bin', brew / 'bin/ld.lld'
    # The archive tools are the ones of the kernel's recipe: any version writes the same archives.
    ar = brew / 'opt/llvm@19/bin/llvm-ar'
    for tool in (llvm / 'clang', ar, lld, brew / 'bin/meson', brew / 'bin/ninja', brew / 'bin/pkg-config'):
        if not tool.exists():
            raise SystemExit(f'{tool} not found: brew install llvm llvm@19 lld meson ninja pkgconf bison flex glslang')
    return brew, llvm, lld, ar


def compiler(llvm, root, name='clang'):
    return [str(llvm / name), '--target=aarch64-linux-gnu', f'--sysroot={root}',
            f'--gcc-install-dir={root}/usr/lib/gcc/aarch64-linux-gnu/14']


def cross_file(path, root, packages):
    """Meson's description of the target: Debian's files in ROOT, and only the libraries described in PACKAGES."""
    brew, llvm, lld, ar = tools()
    path.write_text(f'''[binaries]
c = {compiler(llvm, root)}
cpp = {compiler(llvm, root, 'clang++')}
ar = '{ar}'
ranlib = '{ar.with_name('llvm-ranlib')}'
strip = '{ar.with_name('llvm-strip')}'
pkg-config = '{brew / 'bin/pkg-config'}'
[host_machine]
system = 'linux'
cpu_family = 'aarch64'
cpu = 'aarch64'
endian = 'little'
[properties]
needs_exe_wrapper = true
pkg_config_libdir = ['{packages}']
[built-in options]
c_link_args = ['--ld-path={lld}']
cpp_link_args = ['--ld-path={lld}']
''')


def build(output, work, spec, patches, jobs, sources=None):
    brew, llvm, lld, ar = tools()
    work.mkdir(parents=True, exist_ok=True)
    sources = sources or work / 'sources'
    sources.mkdir(parents=True, exist_ok=True)
    archives = {name: fetch(record, sources) for name, record in spec['archives'].items()}
    packages = {name: obtain(record, sources, True) for name, record in spec['debian'].items()}
    # libelf and libzstd are for the VA driver only. In the sysroot Mesa would find them for RADV too.
    for_va = [packages.pop(name) for name in ('libelf-dev', 'libzstd-dev')]

    # Everything that a change of version, compiler or this file makes stale starts over; patches do not.
    pins = hashlib.sha256(repr((spec, Path(__file__).read_text())).encode()
                          + subprocess.check_output([llvm / 'clang', '--version'])).hexdigest()
    stamp = work / 'pins'
    if not stamp.is_file() or stamp.read_text() != pins:
        for name in ('sysroot', 'elf', 'prefix', 'objects', 'mesa', 'libdrm', 'libva', 'zlib', 'python', 'radv-build', 'va-build',
                     'libdrm-build', 'libdrm-va-build', 'libva-build'):
            shutil.rmtree(work / name, ignore_errors=True)
    root, elf, prefix, objects = (work / name for name in ('sysroot', 'elf', 'prefix', 'objects'))
    cc = compiler(llvm, root)
    env = dict(os.environ, PYTHONPATH=str(work / 'python'), PYTHONDONTWRITEBYTECODE='1',
               PATH=f'{brew}/opt/bison/bin:{brew}/opt/flex/bin:{brew}/bin:' + os.environ['PATH'])

    def setup(build_dir, source, *options):
        if not (work / build_dir / 'build.ninja').is_file():
            shutil.rmtree(work / build_dir, ignore_errors=True)
            run('meson', 'setup', work / build_dir, source, '--cross-file', work / 'cross.ini', *options, env=env)

    def package(name, version, libs, requires='', folder='pkgconfig'):
        (prefix / 'lib' / folder / f'{name}.pc').write_text(
            f'prefix={prefix}\nlibdir=${{prefix}}/lib\nincludedir=${{prefix}}/include\nName: {name}\nDescription: {name}\n'
            f'Version: {version}\n{requires}Libs: -L${{libdir}} {libs}\nCflags: -I${{includedir}}\n')

    link = f'--ld-path={lld}'
    if not stamp.is_file() or stamp.read_text() != pins:
        stamp.unlink(missing_ok=True)
        sysroot(packages.values(), root)
        sysroot(for_va, elf)
        run(sys.executable, '-m', 'pip', 'install', '--quiet', '--no-deps', '--no-compile', '--target', work / 'python',
            '--require-hashes', '--requirement', HERE / 'python-requirements.txt')
        for name in ('libdrm', 'zlib', 'libva'):
            unpack(archives[name], work / name).rename(work / name)
            (work / f'{name}.new').rmdir()
        cross_file(work / 'cross.ini', root, prefix / 'lib/pkgconfig')
        (work / 'va.ini').write_text(f"[properties]\npkg_config_libdir = ['{prefix}/lib/pkgconfig', '{prefix}/lib/pkgconfig-va']\n")
        (prefix / 'lib/pkgconfig').mkdir(parents=True)
        (prefix / 'lib/pkgconfig-va').mkdir()
        (prefix / 'include').mkdir()
        objects.mkdir()
        # zlib, static: Mesa's disk cache and libelf's compressed sections.
        units = ('adler32', 'compress', 'crc32', 'deflate', 'gzclose', 'gzlib', 'gzread', 'gzwrite', 'infback', 'inffast',
                 'inflate', 'inftrees', 'trees', 'uncompr', 'zutil')
        for unit in units:
            run(*cc, '-O2', '-fPIC', '-D_LARGEFILE64_SOURCE=1', '-DHAVE_HIDDEN', '-c', work / f'zlib/{unit}.c', '-o', objects / f'{unit}.o')
        run(ar, 'rcs', prefix / 'lib/libz.a', *(objects / f'{unit}.o' for unit in units))
        for header in ('zlib.h', 'zconf.h'):
            shutil.copy(work / 'zlib' / header, prefix / 'include')
        package('zlib', spec['archives']['zlib']['version'], '-lz')
        # libelf of Debian: elf_error.o keeps its number with local-exec TLS, which a shared library cannot have.
        for name in ('libelf.a', 'libzstd.a'):
            shutil.copy(elf / LIB / name, prefix / 'lib')
        for header in ('libelf.h', 'gelf.h', 'nlist.h', 'zstd.h', 'zstd_errors.h', 'zdict.h'):
            shutil.copy(elf / 'usr/include' / header, prefix / 'include')
        shutil.copytree(elf / 'usr/include/elfutils', prefix / 'include/elfutils')
        run(ar, 'x', prefix / 'lib/libelf.a', 'elf_error.o', cwd=objects)
        (objects / 'elf_error.c').write_bytes(subprocess.check_output(
            [sys.executable, '-I', HERE / 'libelf-error-pic.py', objects / 'elf_error.o']))
        run(*cc, '-O2', '-fPIC', '-c', objects / 'elf_error.c', '-o', objects / 'elf_error.o')
        run(ar, 'r', prefix / 'lib/libelf.a', objects / 'elf_error.o')
        package('libzstd', '1.5.7', '-lzstd', folder='pkgconfig-va')
        package('libelf', '0.192', '-lelf', 'Requires.private: zlib libzstd\n', folder='pkgconfig-va')
        (objects / 'eu_search.c').write_text(EU_SEARCH)
        run(*cc, '-O2', '-fPIC', '-fvisibility=hidden', '-c', objects / 'eu_search.c', '-o', objects / 'eu_search.o')
        setup('libdrm-build', work / 'libdrm', f'--prefix={prefix}', '--libdir=lib', *DRM, f'-Dc_args=-fPIC {RENAMED}')
        run('ninja', '-C', work / 'libdrm-build', f'-j{jobs}', 'install', env=env)
        setup('libva-build', work / 'libva', f'--prefix={prefix}', '--libdir=lib', '--sysconfdir=/etc', '-Dbuildtype=release',
              '-Db_ndebug=true', '-Ddefault_library=shared', '-Ddisable_drm=false', '-Dwith_x11=no', '-Dwith_glx=no',
              '-Dwith_wayland=no', '-Dwith_win32=no', '-Denable_docs=false', '-Ddriverdir=/usr/lib/aarch64-linux-gnu/dri',
              f'-Dc_link_args={link} -static-libgcc -Wl,--exclude-libs,ALL')
        run('ninja', '-C', work / 'libva-build', f'-j{jobs}', 'install', env=env)
        stamp.write_text(pins)

    fresh = unpack(archives['mesa'], work / 'mesa')
    for patch in patches:
        run('patch', '--quiet', '-d', fresh, '-p1', '--fuzz=0', '-i', patch)
    replace_tree(fresh, work / 'mesa')
    shutil.rmtree(work / 'mesa.new')
    def linked(*more):
        flags = ' '.join([link, '-static-libgcc', *map(str, more)])
        return [f'-Dcpp_link_args={flags} -static-libstdc++', f'-Dc_link_args={flags}']

    setup('radv-build', work / 'mesa', '-Dvulkan-drivers=amd', '-Dgallium-drivers=', *MESA, *linked())
    run('ninja', '-C', work / 'radv-build', f'-j{jobs}', 'src/amd/vulkan/libvulkan_radeon.so', env=env)
    setup('va-build', work / 'mesa', '--cross-file', work / 'va.ini', '-Dvulkan-drivers=', '-Dgallium-drivers=radeonsi', '-Dgallium-va=enabled',
          '-Dgallium-mediafoundation=disabled', '-Dgallium-rusticl=false', '-Dva-libs-path=/usr/lib/aarch64-linux-gnu/dri', *MESA,
          *linked(objects / 'eu_search.o'))
    run('ninja', '-C', work / 'va-build', f'-j{jobs}', 'src/gallium/targets/va/libgallium_drv_video.so', env=env)

    def put(source, name):
        target = output / name
        target.parent.mkdir(parents=True, exist_ok=True)
        target.unlink(missing_ok=True)  # a new file, never written into a library that may be in use
        shutil.copy(source, target)

    put(work / 'radv-build/src/amd/vulkan/libvulkan_radeon.so', 'libvulkan_radeon.so')
    mesa_license.write(work / 'mesa', output / 'mesa-license.rst', work / 'radv-build', work / 'va-build')
    for stub in ('libdl.so.2', 'libpthread.so.0', 'librt.so.1'):  # NVIDIA's driver names them, empty since glibc 2.34
        put(root / LIB / stub, f'glibc-stubs/{stub}')
    for name in ('libva.so.2', 'libva-drm.so.2'):
        put(work / 'libva-build/va' / name, f'va/{name}')
    put(work / 'va-build/src/gallium/targets/va/libgallium_drv_video.so', 'va/libgallium_drv_video.so')
    put(work / 'libva/COPYING', 'va/libva-license.txt')
