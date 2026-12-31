#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Build Ready's Wine from source: Wine 12.0-rc1 + patches/, macOS arm64 Unix side,
aarch64 / ARM64EC / i386 PE side (llvm-mingw).

usage: build.py --work DIR --mingw DIR --dependencies DIR --output PREFIX --vulkan-loader DIR [--jobs N]
  --work           keeps versioned source and object directories between builds
  --mingw          llvm-mingw root (Engine/Toolchain)
  --dependencies   installation prefix of the source-built Wine dependencies (Engine/Dependencies)
  --output         installation prefix (bin/, lib/wine/, share/wine/)
  --vulkan-loader  directory holding libvulkan.dylib (Engine/Vulkan), for winevulkan
"""
import argparse, hashlib, inspect, json, os, shutil, subprocess, sys, tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parents[1] / 'Scripts'))
from wine_addons import install_darwin_addons

MINIMUM_MACOS = '27.0'
CONTROLLER_BUS = HERE.parent.parent / 'Sources/ReadyInput/include/ready_input_protocol.h'
NETWORK_POLICY = HERE.parent / 'Host/ReadyWineNetworkSocket.h'
CONFIGURE = [
    '--enable-archs=arm64ec,aarch64,i386', '--disable-tests', '--disable-winedbg', '--disable-win16',
    '--disable-winebth_sys', '--with-coreaudio', '--with-freetype', '--with-gnutls', '--with-sdl', '--with-vulkan',
    '--with-pthread', '--without-x', '--without-wayland', '--without-fontconfig', '--without-cups', '--without-dbus',
    '--without-pulse', '--without-alsa', '--without-oss', '--without-udev', '--without-usb', '--without-v4l2',
    '--without-krb5', '--without-gssapi', '--without-pcap', '--without-sane', '--without-gphoto',
    '--without-opencl', '--without-netapi', '--without-capi', '--without-hwloc', '--without-inotify',
    '--without-pcsclite', '--without-gstreamer', '--without-ffmpeg']


def build_directory(entry, work, output):
    fingerprint = hashlib.sha256()
    fingerprint.update(entry['commit'].encode())
    digest = hashlib.sha256(NETWORK_POLICY.read_bytes()).hexdigest()
    if digest != entry["networkPolicySHA256"]:
        raise SystemExit("Unexpected Wine network policy digest")
    fingerprint.update(bytes.fromhex(digest))
    fingerprint.update(inspect.getsource(stage_network).encode())
    fingerprint.update(b'\0')
    fingerprint.update(os.fsencode(output))
    for patch in entry['patches']:
        fingerprint.update(b'\0')
        fingerprint.update(patch.encode())
        fingerprint.update(hashlib.sha256((HERE / patch).read_bytes()).digest())
    return work / 'revisions' / fingerprint.hexdigest()


def stage_network(tree):
    shutil.copyfile(NETWORK_POLICY, tree / "include/wine/ready_wine_network.h")
    # makedep finds only the headers that include/Makefile.in lists.
    listed = tree / "include/Makefile.in"
    contents = listed.read_text()
    neighbour = "\twine/ready_input_protocol.h \\\n"
    if contents.count(neighbour) != 1:
        raise SystemExit("Unexpected list of headers in include/Makefile.in")
    listed.write_text(contents.replace(neighbour, neighbour + "\twine/ready_wine_network.h \\\n"))
    # Winsock establishes connections in wineserver and sends datagrams
    # from ntdll. The host launcher alone cannot set both families' routes.
    for file, system, arguments, count in [
        ("server/sock.c", "connect", "( unix_fd, &unix_addr.addr, unix_len )", 3),
        ("dlls/ntdll/unix/socket.c", "sendmsg", "( fd, &hdr, async->unix_flags )", 1),
    ]:
        path = tree / file
        contents = path.read_text()
        old = system + arguments
        include = '#include "ntstatus.h"'
        if contents.count(old) != count or contents.count(include) != 1:
            raise SystemExit(f"Unexpected pinned Wine socket implementation in {file}")
        wrapper = "ready_wine_network_" + system
        contents = contents.replace(include, include + f"""
#ifdef __APPLE__
# include "wine/ready_wine_network.h"
#else
# define {wrapper} {system}
#endif
""")
        path.write_text(contents.replace(old, wrapper + arguments))


def source(entry, build):
    tree = build / 'wine'
    stamp = tree / '.ready-patched'
    if stamp.is_file() and stamp.read_text() == build.name + '\n':
        return tree
    build.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='.ready-source-', dir=build) as temp:
        staged = Path(temp) / 'wine'
        subprocess.run(['git', 'clone', '--quiet', '--depth', '1', '--branch', entry['tag'], entry['git'], str(staged)], check=True)
        head = subprocess.run(['git', '-C', str(staged), 'rev-parse', 'HEAD'], check=True, capture_output=True, text=True).stdout.strip()
        if head != entry['commit']:
            raise SystemExit(f'{entry["tag"]} is {head}, source.json pins {entry["commit"]}')
        for patch in entry['patches']:
            subprocess.run(['git', '-C', str(staged), 'apply', '--whitespace=nowarn', str(HERE / patch)], check=True)
        stage_network(staged)
        (staged / stamp.name).write_text(build.name + '\n')
        try:
            staged.rename(tree)
        except OSError:
            if not stamp.is_file() or stamp.read_text() != build.name + '\n':
                raise
    return tree


def check_controller_bus(tree):
    # Wine and the launcher map the same memory: one layout, two copies of the header.
    if (tree / 'include/wine/ready_input_protocol.h').read_bytes() != CONTROLLER_BUS.read_bytes():
        raise SystemExit(f'patches/0010-ready-controller-bus.patch does not carry the current {CONTROLLER_BUS.name}')


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--work', type=Path, required=True)
    parser.add_argument('--mingw', type=Path, required=True)
    parser.add_argument('--dependencies', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--vulkan-loader', type=Path, required=True)
    parser.add_argument('--jobs', type=int, default=os.cpu_count())
    args = parser.parse_args()
    lock = json.loads((HERE / 'source.json').read_text())
    work = args.work.resolve()
    work.mkdir(parents=True, exist_ok=True)
    mingw = args.mingw.resolve()
    output = args.output.resolve()
    dependencies = args.dependencies.resolve()
    include = dependencies / 'include'
    libs = dependencies / 'lib'
    build = build_directory(lock['wine'], work, output)
    tree = source(lock['wine'], build)
    check_controller_bus(tree)

    sdk = subprocess.run(['xcrun', '--show-sdk-path'], check=True, capture_output=True, text=True).stdout.strip()
    brew = Path(os.environ.get('HOMEBREW_PREFIX', '/opt/homebrew'))
    clang = brew / 'opt/llvm/bin/clang'
    target = f'-target arm64-apple-darwin -mmacosx-version-min={MINIMUM_MACOS} -isysroot {sdk}'
    env = dict(os.environ, PATH=os.pathsep.join([str(mingw / 'bin'), str(brew / 'opt/bison/bin'), str(brew / 'opt/flex/bin'),
                                                  str(brew / 'bin'), os.environ['PATH']]))
    env.pop('PKG_CONFIG_PATH', None)
    env['PKG_CONFIG_LIBDIR'] = str(libs / 'pkgconfig')
    # FreeType's .pc lists zlib even when linking dynamically. The macOS SDK
    # supplies zlib without a .pc file, so pass the three library flags directly.
    # Only the native sfnt2fon build tool links FreeType directly. Give that
    # tool an rpath to the staged libraries without adding it to Wine itself.
    env.update(FREETYPE_CFLAGS=f'-I{include / "freetype2"}',
               FREETYPE_LIBS=f'-L{libs} -lfreetype -Wl,-rpath,{libs}',
               GNUTLS_CFLAGS=f'-I{include}', GNUTLS_LIBS=f'-L{libs} -lgnutls',
               SDL2_CFLAGS=f'-I{include / "SDL2"}', SDL2_LIBS=f'-L{libs} -lSDL2')
    obj = build / 'obj'
    obj.mkdir(exist_ok=True)
    if not (obj / 'Makefile').exists():
        subprocess.run([str(tree / 'configure'), f'--prefix={output}', *CONFIGURE,
                        f'CC={clang} {target}', f'CXX={clang}++ {target}', 'CFLAGS=-O2 -g0 -DTARGET_OS_BRIDGE=0',
                        f'LDFLAGS={target} -L{args.vulkan_loader.resolve()} -Wl,-headerpad_max_install_names',
                        'aarch64_CC=aarch64-w64-mingw32-clang', 'arm64ec_CC=arm64ec-w64-mingw32-clang',
                        'i386_CC=i686-w64-mingw32-clang', 'aarch64_CFLAGS=-O2', 'arm64ec_CFLAGS=-O2', 'i386_CFLAGS=-O2'],
                       check=True, cwd=obj, env=env)
    subprocess.run(['make', f'-j{args.jobs}'], check=True, cwd=obj, env=env)
    # Install into fresh inodes. The previous prefix may be hard-linked into
    # an already published ReadyEngine.app.
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='.ready-wine-', dir=output.parent) as temp:
        stage = Path(temp)
        subprocess.run(['make', 'install', f'DESTDIR={stage}'], check=True, cwd=obj, env=env)
        installation = stage / output.relative_to(output.anchor)
        install_darwin_addons(installation)
        previous = stage / 'previous'
        if output.exists():
            output.rename(previous)
        try:
            installation.rename(output)
        except OSError:
            if previous.exists():
                previous.rename(output)
            raise
    print(f'wine: {output}')


if __name__ == '__main__':
    main()
