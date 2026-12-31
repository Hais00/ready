#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Build RADV, and VA-API for the same AMD cards (libva + Mesa's radeonsi VA driver), for the in-process engine.

RADV is a Linux AArch64 shared library (Ready's ELF loader runs it inside the macOS process).
On macOS it is cross compiled with Homebrew's clang (cross.py, versions and hashes in source.json):
these are the libraries Ready ships. On Linux AArch64 build-linux.sh compiles it with the system's gcc;
--vm runs that same script from macOS in a Lima virtual machine (Debian 13, arm64, Apple Virtualization)
that is created once and reused. The VM is a build tool only; Ready itself never runs one.

usage: build.py --output DIR [--work DIR] [--jobs N] [--sources DIR] [--vm [--instance NAME]]
  --work:    kept between builds on macOS: a changed patch recompiles only what it touches
  --sources: directory with the source archives (mesa.tar.xz, libdrm.tar.xz, libva.tar.gz, and for macOS the
             other files of source.json); missing ones are downloaded, each is checked against its sha256
  environment: LIMA_HOME selects where Lima keeps the VM (default ~/.lima), READY_LIMA_INSTANCE its name
"""
import argparse, json, os, platform, shutil, subprocess, sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
PATCHES = tuple(HERE / name for name in (
    'radv-vm-pad-cpu-page-size.patch', 'radv-eop-fence-in-vram.patch', 'radv-gfx9-nc-l2.patch',
    'radv-pipeline-allocation.patch'))
HELPERS = (HERE / 'libelf-error-pic.py', HERE / 'mesa_license.py')


def lima(*args, check=True, capture=False):
    return subprocess.run(['limactl', *args], check=check, text=True, capture_output=capture)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--instance', default=os.environ.get('READY_LIMA_INSTANCE', 'ready-builder'))
    parser.add_argument('--sources', type=Path, help='directory with the source archives (offline build)')
    parser.add_argument('--work', type=Path, help='build trees of the macOS cross build (default: OUTPUT-work)')
    parser.add_argument('--jobs', type=int, default=os.cpu_count())
    parser.add_argument('--vm', action='store_true', help='on macOS: build with gcc in a Lima virtual machine')
    args = parser.parse_args()
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    packages = (HERE / 'packages.txt').read_text().split()

    if platform.system() == 'Linux' and platform.machine() == 'aarch64':
        env = dict(os.environ, READY_SOURCES=str(args.sources.resolve())) if args.sources else None
        subprocess.run([str(HERE / 'build-linux.sh'), str(output), *map(str, PATCHES)], check=True, env=env)
        return
    if platform.system() == 'Darwin' and not args.vm:
        sys.dont_write_bytecode = True
        import cross
        work = (args.work or output.with_name(output.name + '-work')).resolve()
        cross.build(output, work, json.loads((HERE / 'source.json').read_text()), PATCHES, args.jobs,
                    args.sources.resolve() if args.sources else None)
        print(f'radv: {output / "libvulkan_radeon.so"}\nva: {output / "va"}')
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
        subprocess.run(shell + ['sudo', 'apt-get', 'update', '-qq'], check=True)
        subprocess.run(shell + ['sudo', 'env', 'DEBIAN_FRONTEND=noninteractive', 'apt-get', 'install', '-y', '-qq',
                                '--no-install-recommends', *packages], check=True)
        subprocess.run(shell + ['rm', '-rf', '/tmp/ready-radv'], check=True)
        subprocess.run(shell + ['mkdir', '-p', '/tmp/ready-radv/out'], check=True)
        for path in (HERE / 'build-linux.sh', *PATCHES, *HELPERS):
            lima('copy', str(path), f'{args.instance}:/tmp/ready-radv/{path.name}')
        if args.sources:
            subprocess.run(shell + ['mkdir', '-p', '/tmp/ready-radv/sources'], check=True)
            for path in sorted(args.sources.resolve().iterdir()):
                if path.is_file():
                    lima('copy', str(path), f'{args.instance}:/tmp/ready-radv/sources/{path.name}')
        subprocess.run(shell + ['bash', '/tmp/ready-radv/build-linux.sh', '/tmp/ready-radv/out',
                                *(f'/tmp/ready-radv/{patch.name}' for patch in PATCHES)], check=True)
        for name in ('libvulkan_radeon.so', 'mesa-license.rst'):
            lima('copy', f'{args.instance}:/tmp/ready-radv/out/{name}', str(output / name))
        lima('copy', '-r', f'{args.instance}:/tmp/ready-radv/out/glibc-stubs', str(output))
        lima('copy', '-r', f'{args.instance}:/tmp/ready-radv/out/va', str(output))
    finally:
        if started_here:
            lima('stop', args.instance, check=False)
    print(f'radv: {output / "libvulkan_radeon.so"}')
    print(f'va: {output / "va"}')


if __name__ == '__main__':
    sys.exit(main())
