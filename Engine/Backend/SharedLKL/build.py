#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Build the owner of an NVIDIA card and the driver library of its clients.

  ReadyGPUOwner          claims the card, runs the Linux kernel and the kernel driver, serves every program that
                         joins (--service, --join) or starts one program (--program)
  ReadyGPUOwner.dylib    ReadyGPU.dylib with the typed requests of the clients (Control.c)
  ReadyGPUClient.dylib   ReadyGPU.dylib's entry points over the user-space driver alone: it cannot claim a card
  ReadyModernGPUClient.dylib   the same for a program with the present macOS ABI and the hardened runtime, with the
                         drivers translated ahead of time by Engine/NativeGames/aot (--modern-client-only)

Engine/Host/ReadySeparateWine.m uses them. They follow one another's protocol: always build the three together.

usage: build.py --engine-build DIR --output DIR [--nv-archive FILE] [--modern-client-only]
  --engine-build  the engine's outputs (kernel, nvidia, vulkan)
  --nv-archive    the pinned open-gpu-kernel-modules archive, for an nvidia output without the ioctl headers
"""
import argparse, hashlib, json, plistlib, re, shutil, subprocess, sys, tarfile, tempfile
from pathlib import Path

SHARED = Path(__file__).resolve().parent
BACKEND = SHARED.parent
ENGINE = BACKEND.parent
SRC, TESTS, DIRECT = BACKEND / 'src', BACKEND / 'tests', ENGINE / 'Host/DirectVulkan'
CONTROL = '-DREADY_LKL_CONTROL_LAB'
OWNER, OWNER_BACKEND, CLIENT = 'ReadyGPUOwner', 'ReadyGPUOwner.dylib', 'ReadyGPUClient.dylib'
MODERN_CLIENT = 'ReadyModernGPUClient.dylib'
# OpenPCI serves only a process with both. No system extension is installed and no VM is run.
OWNER_RIGHTS = {'com.apple.security.hypervisor': True,
                'com.apple.developer.driverkit.userclient-access': ['org.openpci.driver']}
UAPI = {'kernel-open/common/inc': ('nv-ioctl.h', 'nv-ioctl-numbers.h', 'nv-ioctl-numa.h', 'nvtypes.h', 'cpuopsys.h',
                                    'nv_uvm_user_types.h', 'nvCpuUuid.h'),
        'kernel-open/nvidia-uvm': ('uvm_ioctl.h', 'uvm_linux_ioctl.h', 'uvm_types.h'),
        'src/nvidia/arch/nvalloc/unix/include': ('nv_escape.h', 'nv-unix-nvos-params-wrappers.h')}
FLAGS = ['-std=gnu11', '-O2', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-I' + str(SRC),
         '-I' + str(BACKEND / 'openpci'), '-I' + str(ENGINE.parent / 'Sources/ReadyTelemetry/include')]
SDK11 = ['-Wl,-platform_version,macos,11.0,11.0', '-Wl,-no_fixup_chains']
LAYOUT = ['-Wl,-segalign,0x4000,-pagezero_size,0x200000000', '-Wl,-x86_64_layout_emulation', *SDK11]
# Service.c asks the Security framework whose code a title runs (SignedAdmission.h).
SERVICE = [*(SHARED / f'{n}.c' for n in ('Service', 'Join', 'Window', 'RangeGrant')),
           '-framework', 'Security', '-framework', 'CoreFoundation']
MODERN_EXPORTS = ('_ready_direct_vulkan_acquire_backend_v1', '_ready_vulkan_modern_abi_v1')
KERNEL_NAMES = ('_opci_claim', '_ready_linux_gpu_start', '_lkl_start_kernel', '_ready_lkl_control_v1')


def ioctl_headers(source, archive, destination):
    """The public MIT headers of the driver's ioctl interface, and nothing else next to them."""
    destination.mkdir(mode=0o700, parents=True)
    wanted = {f'{folder}/{name}': name for folder, names in UAPI.items() for name in names}
    if all((source / path).is_file() for path in wanted):
        for path, name in wanted.items():
            shutil.copyfile(source / path, destination / name)
        return
    lock = json.loads((ENGINE / 'NVIDIA/source.json').read_text())['open-gpu-kernel-modules']
    if not archive or hashlib.sha256(Path(archive).read_bytes()).hexdigest() != lock['sha256']:
        raise SystemExit('the NVIDIA output has no ioctl headers: give the pinned archive with --nv-archive')
    with tarfile.open(archive, 'r|*') as tar:
        for member in tar:
            name = wanted.pop(member.name.partition('/')[2], None)
            if name:
                if not member.isfile():
                    raise SystemExit(f'unexpected entry for {name}')
                (destination / name).write_bytes(tar.extractfile(member).read())
            if not wanted:
                return
    raise SystemExit('incomplete NVIDIA source archive')


def control_flags(out, uapi, *extra):
    return [CONTROL, *(f'-I{p}' for p in (*extra, uapi, out / 'kernel/lkl/include',
            out / 'nvidia/source/src/common/sdk/nvidia/inc', TESTS, SHARED, DIRECT)), *vulkan(out), '-Wno-missing-field-initializers']


def vulkan(out):
    return ['-I', str(out / 'vulkan/include')]


def owner_arguments(out, uapi, *extra):
    return [*FLAGS, *vulkan(out), *LAYOUT, *control_flags(out, uapi, *extra), '-DREADY_DEVICE_PROBE',
            f'-I{DIRECT}', f'-I{ENGINE / "Host"}', TESTS / 'device_handoff.c', TESTS / 'path_bench.c',
            *SERVICE, *(DIRECT / f'ReadyDirectVulkan{n}.c' for n in ('', 'Handoff', 'Readback'))]


def client_arguments(out, uapi, aot=False):
    """The client library. `aot`: its Linux libraries are translated ahead of time, so nothing here generates code,
    wraps a call or needs macOS to preserve x18."""
    x18 = ['-DREADY_ELF_AOT=1'] if aot else ['-DLEGACY_X18']
    code = ['elf_static.S'] if aot else ['elf_host_veneer.S', 'elf_tlsdesc_veneer.S']
    # 14.4 is the first macOS with os_sync_wait_on_address.
    target = ['-mmacosx-version-min=14.4'] if aot else SDK11
    return [*FLAGS, *vulkan(out), *control_flags(out, uapi), '-fblocks', '-DLKL_HOST_CONFIG_POSIX', '-DLKL_MMU_HOST_ACCESS',
            '-DLKL_USER_PAGE_SIZE=65536', f'-I{ENGINE / "Kernel/host-include"}', '-Wno-missing-declarations',
            '-fno-stack-protector', '-fvisibility=hidden', '-DNVML_EMBEDDED', '-DVULKAN_ELF_PROBE', '-DREADY_ICD_BACKEND',
            '-DREADY_ISOLATED_ICD_LAB', '-DREADY_SHARED_LKL_LAB=1', *x18, f'-I{DIRECT}', f'-I{ENGINE / "Host"}',
            TESTS / 'lab_icd.c', *(SRC / n for n in ('ready_driver_memory.c', 'lkl_linux_varargs.c', 'nvml_unresolved.S',
            'nvml_varargs_thunks.S', 'varargs_thunks.S', 'elf_setjmp.S', *code, 'nvml_elf_probe.c')),
            *(SHARED / n for n in ('ClientBackend.c', 'Peer.c', 'DriverClient.c', 'RangeGrant.c', 'ScanoutPort.c')),
            '-Wl,-dead_strip', *target, '-dynamiclib', '-Wl,-install_name,@rpath/' + (MODERN_CLIENT if aot else CLIENT)]


def clang(*args):
    subprocess.run(['clang', *map(str, args)], check=True)


def sign(path, rights=None):
    extra = []
    if rights:
        entitlements = path.with_name('.rights')
        entitlements.write_bytes(plistlib.dumps(rights))
        extra = ['--entitlements', entitlements]
    subprocess.run(['/usr/bin/codesign', '--force', '--sign', '-', '--timestamp=none', *extra, path], check=True)
    if rights:
        entitlements.unlink()
    subprocess.run(['/usr/bin/codesign', '--verify', '--strict', path], check=True)


def build(out, output, archive=None):
    # Inside the owner these names are the Linux kernel's, not libc's.
    for source in (*SHARED.glob('NV*.inc'), SHARED / 'AMDSession.inc', *(SHARED / f'{n}.c' for n in ('Control', 'ExportReserve', 'RangeGrant', 'Window'))):
        if re.search(r'(?<![\w])v?s(n|c)?printf\(', source.read_text()):
            raise SystemExit(f'kernel printf called by {source.name}')
    work = output / 'obj'
    if work.exists():
        shutil.rmtree(work)
    uapi = work / 'uapi'
    ioctl_headers(out / 'nvidia/source', archive, uapi)
    subprocess.run([sys.executable, '-B', BACKEND / 'build.py', '--kernel', out / 'kernel', '--nvidia-glue', out / 'nvidia/glue',
                    '--nvidia-source', out / 'nvidia/source', '--vulkan', out / 'vulkan', '--app-sources', ENGINE / 'Host',
                    '--output', work, '--client-headers', uapi, '--display-library'], check=True)
    (work / 'ReadyGPU.dylib').replace(output / OWNER_BACKEND)
    clang('-arch', 'arm64', *owner_arguments(out, uapi), '-o', output / OWNER)
    clang('-arch', 'arm64', *client_arguments(out, uapi), '-o', output / CLIENT)
    symbols = subprocess.check_output(['nm', output / CLIENT], text=True)
    if any(name in symbols for name in KERNEL_NAMES):
        raise SystemExit('the client library can own a card')
    sign(output / OWNER_BACKEND)
    sign(output / CLIENT)
    sign(output / OWNER, OWNER_RIGHTS)
    shutil.rmtree(work)
    return output / OWNER, output / OWNER_BACKEND, output / CLIENT


def build_modern_client(out, output, archive=None):
    """ReadyModernGPUClient.dylib alone: no driver and no owner is built."""
    with tempfile.TemporaryDirectory(dir=output) as scratch:
        uapi, product = Path(scratch) / 'uapi', Path(scratch) / MODERN_CLIENT
        ioctl_headers(out / 'nvidia/source', archive, uapi)
        clang('-arch', 'arm64', *client_arguments(out, uapi, aot=True),
              *(f'-Wl,-exported_symbol,{name}' for name in MODERN_EXPORTS), '-o', product)
        symbols = subprocess.check_output(['nm', product], text=True)
        exports = subprocess.check_output(['nm', '-gUj', product], text=True).split()
        if any(name in symbols for name in (*KERNEL_NAMES, 'custom_x18', 'x18_swap')):
            raise SystemExit('the modern client can own a card or changes the x18 mode')
        if sorted(exports) != sorted(MODERN_EXPORTS):
            raise SystemExit(f'the modern client exports {exports}')
        sign(product)
        product.replace(output / MODERN_CLIENT)
    return output / MODERN_CLIENT


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--engine-build', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--nv-archive', type=Path)
    parser.add_argument('--modern-client-only', action='store_true', help=f'build {MODERN_CLIENT} and nothing else')
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    if args.modern_client_only:
        print('modern client:', build_modern_client(args.engine_build.resolve(), args.output.resolve(), args.nv_archive))
        return
    print('shared GPU:', *build(args.engine_build.resolve(), args.output.resolve(), args.nv_archive))


if __name__ == '__main__':
    main()
