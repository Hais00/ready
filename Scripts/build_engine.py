#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Build Ready's in-process engine from source: ReadyEngine.app.

Every step is a recipe under Engine/ (pinned upstream source + Ready's patches + build script).
Steps keep their work trees under --work, so a rebuild only redoes what changed upstream of it.

  toolchain  llvm-mingw (PE compilers)                       Engine/Toolchain
  vulkan     Khronos headers and loader                      Engine/Vulkan
  kernel     in-process Linux kernel library                 Engine/Kernel
  nvidia     NVIDIA modules, glue, user-space driver, DLSS   Engine/NVIDIA
  libdrm     libdrm.so.2 for NVIDIA's driver (cross build)  Engine/NVIDIA/build_libdrm.py
  radv       AMD Vulkan driver and VA-API (cross build)      Engine/RADV
  kosmickrisp Vulkan driver for the Apple GPU                Engine/KosmicKrisp
  firmware   AMD GPU firmware                                Engine/Firmware
  backend    ReadyGPU.dylib                                  Engine/Backend
  shared     the card's owner, Wine's own driver library     Engine/Backend/SharedLKL
  pyrowave   frame stream encoder/decoder                    Engine/PyroWave
  dependencies FreeType, GnuTLS, SDL2 for Wine (arm64)       Engine/Dependencies
  wine       Wine (macOS arm64 + PE)                         Engine/Wine
  fex        x86 translation for Wine                        Engine/FEX
  windows    DXVK, vkd3d-proton, dxvk-nvapi                  Engine/Windows
  host       ReadyEngine.app with the staged payload         Engine/Host
  display    library client and module for the monitor (Qt)  Scripts/build_display_library.py
  resident   ReadyEngine.app of the complete app: OUT/resident, for build.sh --resident-engine

display and resident need Qt (--qt, Scripts/qt.lock.json) and a profile; without --qt the default leaves them out.

usage: build_engine.py [--work DIR] [--output DIR] [--profile FILE] [--qt DIR] [--steps a,b,...] [--jobs N]
The engine payload (Contents/Resources/Engine of the app):
  wine/                      Wine, with FEX in lib/wine/aarch64-windows
  linux/nvidia/{lib,firmware,modules}, linux/amd/, linux/firmware/amdgpu
  apple/                     the manifest of the Apple GPU's Vulkan driver (the driver is in Contents/Frameworks)
  windows/{dxvk,vkd3d-proton,nvapi,ngx}
  linux-gpu-profile.conf     driver paths ("@/..." relative to it) and kernel parameters
"""
import argparse, os, shutil, subprocess, sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
ENGINE = ROOT / 'Engine'
sys.path.insert(0, str(ENGINE / 'NVIDIA'))
import distribution  # noqa: E402
STEPS = ('toolchain', 'vulkan', 'kernel', 'nvidia', 'libdrm', 'radv', 'kosmickrisp', 'firmware', 'backend', 'shared', 'pyrowave', 'dependencies', 'wine', 'fex',
         'windows', 'host', 'display', 'resident')
NVIDIA_VERSION = '620.85.02'
AMD_CMDLINE = ('amdgpu.ppfeaturemask=0xfff7bfff amdgpu.runpm=0 amdgpu.aspm=0 amdgpu.pcie_gen_cap=0x70007 '
               'amdgpu.sched_hw_submission=8 amdgpu.dcdebugmask=0x200000')  # The GPU owner derives GTT from the DMA budget.
# dcdebugmask=0x200000: no trial link trainings at DisplayPort detection (ready_nvidia_vulkan_backend.c).


def run(step, *args):
    print(f'== {step}', flush=True)
    subprocess.run([sys.executable, *map(str, args)], check=True)


def profile_text():
    modules = '@/linux/nvidia/modules'
    lines = ['# Ready Linux GPU profile: the drivers for the GPU OpenPCI offers, chosen by vendor.',
             '# "@/..." is relative to this file.',
             f'nvidia.module={modules}/nvidia-{NVIDIA_VERSION}.ko',
             f'nvidia.modeset={modules}/nvidia-modeset-{NVIDIA_VERSION}.ko',
             f'nvidia.uvm={modules}/nvidia-uvm-{NVIDIA_VERSION}.ko',
             f'nvidia.drm={modules}/nvidia-drm-{NVIDIA_VERSION}.ko',
             f'nvidia.firmware=@/linux/nvidia/firmware/nvidia/{NVIDIA_VERSION}',
             f'nvidia.icd=@/linux/nvidia/lib/libEGL_nvidia.so.{NVIDIA_VERSION}',
             'amd.icd=@/linux/amd/libvulkan_radeon.so',
             'amd.firmware=@/linux/firmware',
             f'amd.cmdline={AMD_CMDLINE}']
    return '\n'.join(lines) + '\n'


def link_or_copy(source, destination):
    """Hard links: the payload is 1.5 GB and is never modified in place (only replaced)."""
    try:
        os.link(source, destination)
    except OSError:
        shutil.copy2(source, destination)


def tree(source, destination, *, ignore=None):
    shutil.copytree(source, destination, symlinks=True, copy_function=link_or_copy, ignore=ignore)


def stage(out, payload):
    """Assemble Contents/Resources/Engine from the step outputs."""
    if payload.exists():
        shutil.rmtree(payload)
    payload.mkdir(parents=True)
    tree(out / 'wine', payload / 'wine', ignore=shutil.ignore_patterns('*.pre-*', '*.1mstack'))
    for dll in (out / 'fex/aarch64-windows').iterdir():
        target = payload / 'wine/lib/wine/aarch64-windows' / dll.name
        target.unlink(missing_ok=True)  # never write through a hard link into out/wine
        link_or_copy(dll, target)
    unix = payload / 'wine/lib/wine/aarch64-unix'
    for library in (out / 'fex/aarch64-unix').glob('*.so'):  # FEX's Unix libraries (hardware TSO)
        (unix / library.name).unlink(missing_ok=True)
        link_or_copy(library, unix / library.name)
    for library in (out / 'dependencies').glob('*.dylib'):  # loaded by name by Wine's Unix side
        (unix / library.name).unlink(missing_ok=True)
        link_or_copy(library, unix / library.name)
    tree(out / 'dependencies/notices', payload / 'wine/share/notices')
    nvidia = payload / 'linux/nvidia'
    for name in ('lib', 'firmware', 'modules'):
        tree(out / 'nvidia' / name, nvidia / name)
    if (out / 'nvidia/share').is_dir():  # nvidia-application-profiles-*: read by the user-space driver
        tree(out / 'nvidia/share', nvidia / 'share')
    shutil.copy2(out / 'nvidia/LICENSE', nvidia / 'LICENSE')
    for stub in (out / 'radv/glibc-stubs').iterdir():  # NEEDED by NVIDIA's libraries, empty since glibc 2.34
        (nvidia / 'lib' / stub.name).unlink(missing_ok=True)
        link_or_copy(stub, nvidia / 'lib' / stub.name)
    # NVIDIA's driver finds nvidia-drm's device through libdrm (Direct Display, dma-buf).
    for name in ('libdrm.so.2', 'libdrm-LICENSE'):
        if (out / 'libdrm' / name).exists():
            shutil.copy2(out / 'libdrm' / name, nvidia / 'lib' / name)
    amd = payload / 'linux/amd'
    amd.mkdir(parents=True)
    for name in ('libvulkan_radeon.so', 'mesa-license.rst'):
        shutil.copy2(out / 'radv' / name, amd / name)
    # VA-API beside RADV (libva, libva-drm, Mesa's radeonsi VA driver): the ELF loader takes va/ next to the ICD.
    if (out / 'radv/va').is_dir():
        tree(out / 'radv/va', amd / 'va')
    tree(out / 'firmware', payload / 'linux/firmware')
    (payload / 'apple').mkdir()
    for name in ('kosmickrisp_icd.json', 'mesa-license.rst'):
        shutil.copy2(out / 'kosmickrisp' / name, payload / 'apple' / name)
    tree(out / 'windows', payload / 'windows')
    tree(out / 'nvidia/ngx', payload / 'windows/ngx')
    (payload / 'linux-gpu-profile.conf').write_text(profile_text())
    distribution.prepare(payload)  # no proprietary kernel modules, and the notices (Docs/NVIDIA_DRIVER.md)
    distribution.check(payload)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--work', type=Path, default=ROOT / 'Build/EngineWork')
    parser.add_argument('--output', type=Path, default=ROOT / 'Build/Engine')
    parser.add_argument('--profile', type=Path, default=os.environ.get('READY_ENGINE_PROFILE'),
                        help='development provisioning profile with cross-architecture support (READY_ENGINE_PROFILE)')
    parser.add_argument('--qt', type=Path, help='Qt prefix: also builds the host of the complete app (steps display, resident)')
    parser.add_argument('--steps', help='comma-separated subset of: ' + ', '.join(STEPS))
    parser.add_argument('--jobs', type=int, default=os.cpu_count())
    args = parser.parse_args()
    steps = args.steps.split(',') if args.steps else [s for s in STEPS if args.qt or s not in ('display', 'resident')]
    unknown = set(steps) - set(STEPS)
    if unknown:
        parser.error(f'unknown steps: {", ".join(sorted(unknown))}')
    if {'display', 'resident'} & set(steps) and not (args.qt and args.profile):
        parser.error('the steps display and resident need --qt and --profile')
    work, out = args.work.resolve(), args.output.resolve()
    sources = work / 'sources'
    jobs = ['--jobs', str(args.jobs)]
    mingw = work / 'llvm-mingw'

    if 'toolchain' in steps:
        run('toolchain', ENGINE / 'Toolchain/build.py', '--sources', sources, '--output', mingw)
    if 'vulkan' in steps:
        run('vulkan', ENGINE / 'Vulkan/build.py', '--sources', sources, '--work', work / 'vulkan', '--output', out / 'vulkan')
    if 'kernel' in steps:
        run('kernel', ENGINE / 'Kernel/build.py', '--sources', sources, '--work', work / 'kernel', '--output', out / 'kernel', *jobs)
    if 'nvidia' in steps:
        run('nvidia', ENGINE / 'NVIDIA/build.py', '--kernel-tree', work / 'kernel/tree', '--sources', sources,
            '--work', work / 'nvidia', '--output', out / 'nvidia', *jobs)
    if 'libdrm' in steps:
        run('libdrm', ENGINE / 'NVIDIA/build_libdrm.py', '--work', work / 'libdrm', '--output', out / 'libdrm')
    if 'radv' in steps:
        run('radv', ENGINE / 'RADV/build.py', '--work', work / 'radv', '--output', out / 'radv', *jobs)
    if 'kosmickrisp' in steps:
        run('kosmickrisp', ENGINE / 'KosmicKrisp/build.py', '--sources', sources, '--work', work / 'kosmickrisp', '--output',
            out / 'kosmickrisp', *jobs)
    if 'firmware' in steps:
        run('firmware', ENGINE / 'Firmware/build.py', '--work', work / 'firmware', '--output', out / 'firmware')
    if 'backend' in steps:
        run('backend', ENGINE / 'Backend/build.py', '--kernel', out / 'kernel', '--nvidia-glue', out / 'nvidia/glue',
            '--nvidia-source', out / 'nvidia/source', '--vulkan', out / 'vulkan', '--app-sources', ENGINE / 'Host',
            '--output', out / 'backend')
    if 'shared' in steps:
        run('shared', ENGINE / 'Backend/SharedLKL/build.py', '--engine-build', out, '--output', out / 'shared')
    if 'pyrowave' in steps:
        run('pyrowave', ENGINE / 'PyroWave/build.py', '--work', work / 'pyrowave', '--output', out / 'pyrowave', *jobs)
    if 'dependencies' in steps:
        run('dependencies', ENGINE / 'Dependencies/build.py', '--sources', sources, '--work', work / 'dependencies',
            '--output', out / 'dependencies', *jobs)
    if 'wine' in steps:
        run('wine', ENGINE / 'Wine/build.py', '--work', work / 'wine', '--mingw', mingw, '--output', out / 'wine',
            '--dependencies', work / 'dependencies/prefix', '--vulkan-loader', out / 'vulkan/lib', *jobs)
    if 'fex' in steps:
        run('fex', ENGINE / 'FEX/build.py', '--work', work / 'fex', '--mingw', mingw, '--output', out / 'fex', *jobs)
    if 'windows' in steps:
        run('windows', ENGINE / 'Windows/build.py', '--mingw', mingw, '--work', work / 'windows', '--output',
            out / 'windows', *jobs)
    if {'host', 'resident'} & set(steps):
        print('== payload', flush=True)
        stage(out, work / 'payload')
    if 'host' in steps:
        host = [ENGINE / 'Host/build.py', '--backend', out / 'backend', '--vulkan', out / 'vulkan', '--kosmickrisp', out / 'kosmickrisp', '--pyrowave',
                out / 'pyrowave', '--shared-gpu', out / 'shared', '--resources', work / 'payload', '--output', out]
        if args.profile:
            host += ['--profile', Path(args.profile).expanduser()]
        run('host', *host)
    if 'display' in steps:
        shutil.rmtree(out / 'display', ignore_errors=True)
        run('display', ROOT / 'Scripts/build_display_library.py', '--resident-module', '--engine-build', out, '--qt', args.qt,
            '--output', out / 'display')
    if 'resident' in steps:
        run('resident', ENGINE / 'Host/build.py', '--backend', out / 'display/ReadyExternalDisplay', '--vulkan', out / 'vulkan',
            '--kosmickrisp', out / 'kosmickrisp', '--pyrowave', out / 'pyrowave', '--shared-gpu', out / 'shared', '--resources', work / 'payload',
            '--profile', Path(args.profile).expanduser(), '--resident-display-assets', out / 'display', '--resident-qt', args.qt,
            '--output', out / 'resident')


if __name__ == '__main__':
    main()
