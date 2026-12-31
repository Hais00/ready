#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Build libdrm.so.2 for NVIDIA's user-space driver.

NVIDIA's driver dlopens libdrm.so.2 to find the DRM device nvidia-drm creates for
the GPU (VK_EXT_physical_device_drm, dma-buf export for Direct Display). It is a
Linux AArch64 library. On macOS it is cross compiled as RADV is: same archive, same
Debian files, same compiler (Engine/RADV/cross.py and source.json). On Linux AArch64
build-libdrm-linux.sh compiles it with the system's gcc; --vm runs that script from
macOS in the Lima virtual machine of Engine/RADV/build.py --vm.
usage: build_libdrm.py --output DIR [--work DIR] [--vm [--instance NAME]]
"""
import argparse, json, os, platform, shutil, subprocess, sys, tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
SCRIPT = HERE / 'build-libdrm-linux.sh'
PACKAGES = ['build-essential', 'meson', 'ninja-build', 'pkg-config', 'curl', 'xz-utils', 'ca-certificates']


def cross_build(output, work):
    sys.dont_write_bytecode = True
    sys.path.insert(0, str(HERE.parent / 'RADV'))
    import cross
    spec = json.loads((HERE.parent / 'RADV/source.json').read_text())
    sources = work / 'sources'
    sources.mkdir(parents=True, exist_ok=True)
    archive = cross.fetch(spec['archives']['libdrm'], sources)
    packages = [cross.obtain(record, sources, True) for name, record in spec['debian'].items()
                if name in ('libc6', 'libc6-dev', 'linux-libc-dev', 'libgcc-s1', 'libgcc-14-dev')]
    options = [option for option in cross.DRM if option not in ('-Ddefault_library=static', '-Damdgpu=enabled')]
    with tempfile.TemporaryDirectory(dir=work) as folder:
        stage = Path(folder).resolve()
        cross.sysroot(packages, stage / 'root')
        source = cross.unpack(archive, stage / 'libdrm')
        cross.cross_file(stage / 'cross.ini', stage / 'root', stage / 'none')
        cross.run('meson', 'setup', stage / 'build', source, '--cross-file', stage / 'cross.ini', '-Ddefault_library=shared',
                  '-Damdgpu=disabled', '-Dudev=false', *options)
        cross.run('ninja', '-C', stage / 'build')
        for name, file in (('libdrm.so.2', stage / 'build/libdrm.so.2'), ('libdrm-LICENSE', source / 'LICENSE')):
            (output / name).unlink(missing_ok=True)  # a new file, never written into a library that may be in use
            if file.exists():
                shutil.copy(file, output / name)
            else:  # older archives carry the notice only in the sources
                (output / name).write_text(''.join((source / 'xf86drm.c').read_text().splitlines(True)[:24]))


def lima(*args, check=True, capture=False):
    return subprocess.run(['limactl', *args], check=check, text=True, capture_output=capture)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--work', type=Path, help='downloads of the macOS cross build (default: OUTPUT-work)')
    parser.add_argument('--vm', action='store_true', help='on macOS: build with gcc in a Lima virtual machine')
    parser.add_argument('--instance', default=os.environ.get('READY_LIMA_INSTANCE', 'ready-builder'))
    args = parser.parse_args()
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    if platform.system() == 'Linux' and platform.machine() == 'aarch64':
        subprocess.run([str(SCRIPT), str(output)], check=True)
        return
    if platform.system() == 'Darwin' and not args.vm:
        cross_build(output, (args.work or output.with_name(output.name + '-work')).resolve())
        print(f'libdrm: {output / "libdrm.so.2"}')
        return
    if not shutil.which('limactl'):
        raise SystemExit('--vm needs Lima (brew install lima).')
    listed = lima('list', '--format', '{{.Name}} {{.Status}}', capture=True).stdout.split('\n')
    status = dict(line.split(' ', 1) for line in listed if ' ' in line)
    if args.instance not in status:
        lima('create', '--tty=false', f'--name={args.instance}', '--arch=aarch64', '--vm-type=vz', '--cpus=8',
             '--memory=8', '--disk=40', '--mount-none', 'template://debian-13')
        status[args.instance] = 'Stopped'
    started_here = status[args.instance] != 'Running'
    if started_here:
        lima('start', '--tty=false', args.instance)
    try:
        shell = ['limactl', 'shell', args.instance, '--']
        subprocess.run(shell + ['sudo', 'env', 'DEBIAN_FRONTEND=noninteractive', 'apt-get', 'install', '-y', '-qq',
                                '--no-install-recommends', *PACKAGES], check=True)
        subprocess.run(shell + ['rm', '-rf', '/dev/shm/ready-libdrm-out'], check=True)
        lima('copy', str(SCRIPT), f'{args.instance}:/dev/shm/{SCRIPT.name}')
        subprocess.run(shell + ['bash', f'/dev/shm/{SCRIPT.name}', '/dev/shm/ready-libdrm-out', '/dev/shm'], check=True)
        for name in ('libdrm.so.2', 'libdrm-LICENSE'):
            lima('copy', f'{args.instance}:/dev/shm/ready-libdrm-out/{name}', str(output / name))
    finally:
        if started_here:
            lima('stop', args.instance, check=False)
    print(f'libdrm: {output / "libdrm.so.2"}')


if __name__ == '__main__':
    sys.exit(main())
