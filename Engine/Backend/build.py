#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Build ReadyGPU.dylib, the external-GPU backend of the in-process engine.

It links the in-process kernel (Engine/Kernel), starts it on the GPU that OpenPCI hands over,
loads the stock Linux drivers (NVIDIA modules, amdgpu) and runs their user-space Vulkan driver
through its ELF loader (src/nvml_elf_probe.c). Ready's Vulkan front end loads it at run time.

usage: build.py --kernel DIR --nvidia-glue DIR --nvidia-source DIR --vulkan DIR --app-sources DIR --output DIR
  --kernel         Engine/Kernel output (lkl/include, lkl/liblkl.a)
  --nvidia-glue    Engine/NVIDIA output glue/ (module_glue_nvidia.S, module_branch_names_nvidia.c)
  --nvidia-source  NVIDIA open-gpu-kernel-modules tree of the same release (NVKMS headers, for EDID)
  --vulkan         Engine/Vulkan output (include/)
  --app-sources    Engine/Host (ReadyDeviceAccess, Vulkan front-end headers)
"""
import argparse, subprocess
from pathlib import Path

HERE = Path(__file__).resolve().parent
SRC = HERE / 'src'
TELEMETRY = HERE.parent.parent / 'Sources/ReadyTelemetry'
MINIMUM_MACOS = '27.0'
EXPORTS = ('ready_direct_vulkan_acquire_backend_v1', 'ready_linux_gpu_emergency_release_v1', 'ready_linux_gpu_user_fault_v1',
           'ready_linux_elf_signal_v1', 'ready_linux_gpu_crash_v1', 'ready_linux_gpu_protected_fd_v1',
           'ready_linux_gpu_display_edid_v1', 'ready_linux_gpu_display_states_v1', 'ready_linux_cuda_symbol_v1',
           'ready_linux_nvcodec_symbol_v1', 'ready_linux_va_symbol_v1', 'ready_linux_va_display_v1',
           'ready_linux_va_display_close_v1', 'ready_linux_gpu_low_latency_boost_v1', 'ready_linux_gpu_low_latency_v1',
           'ready_gpu_backend_start_title_sampler_v1',
           'ready_gpu_backend_stop_title_sampler_v1', 'ready_gpu_backend_sensor_profile_v1',
           'ready_linux_gpu_dma_status_v1', 'ready_linux_gpu_termination_grace_v1')
SOURCES = ('ready_linux_gpu.c', 'ready_gpu_sensors.c', 'ready_driver_memory.c', 'ready_lkl_pages.c', 'ready_gpu_tuning.c', 'ready_gpu_led.c',
           'ready_display_probe.c', 'ready_display_state.c', 'ready_nvidia_vulkan_backend.c', 'lkl_openpci_bridge.c', 'lkl_firmware_stage.c',
           'lkl_darwin_exec.c', 'lkl_host_cpu.c', 'lkl_host_tls.c', 'lkl_host_vmap.c', 'lkl_linux_varargs.c', 'nvml_elf_probe.c',
           'nvml_unresolved.S', 'nvml_varargs_thunks.S', 'varargs_thunks.S', 'elf_setjmp.S', 'elf_host_veneer.S',
           'elf_tlsdesc_veneer.S', 'ready_openpci.c')


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    for name in ('kernel', 'nvidia-glue', 'nvidia-source', 'vulkan', 'app-sources', 'output'):
        parser.add_argument(f'--{name}', type=Path, required=True)
    parser.add_argument('--display-library', action='store_true',
                        help='include the link and connector probes for the Qt display renderer')
    parser.add_argument('--client-headers', type=Path,
                        help="NVIDIA's ioctl headers: also serve clients in other processes (SharedLKL/build.py)")
    args = parser.parse_args()
    out = args.output.resolve()
    objects = out / 'obj'
    objects.mkdir(parents=True, exist_ok=True)
    lkl = args.kernel.resolve() / 'lkl'
    vulkan = args.vulkan.resolve() / 'include'
    app = args.app_sources.resolve()
    sources = [SRC / name for name in SOURCES]
    exports = list(EXPORTS)
    if args.display_library:
        sources.append(app / 'DisplayLibrary/DisplayLibraryLink.c')
        sources.append(SRC / 'ready_kms_output.c')
        exports.extend(('ready_kms_modetest_v1', 'ready_kms_immediate_v1', 'ready_kms_generation_v1', 'ready_kms_connectors_v1',
                        'ready_kms_status_v1', 'ready_kms_scrambled_v1', 'ready_display_library_link', 'ready_display_library_nvidia_connector',
                        'ready_display_library_wake_dp_v1',
                        'ready_display_library_dp_compression_v1', 'ready_display_library_dp_caps_v1',
                        'ready_display_library_dp_link_v1', 'ready_display_library_drm_dp_compression_v1',
                        'ready_display_library_open_drm_connector', 'ready_display_library_close_drm',
                        'ready_display_library_drm_available',
                        'ready_probe_lkl_allocate', 'ready_probe_lkl_release', 'ready_kms_off_v1',
                        'ready_display_library_kms_modes_v1', 'ready_display_library_kms_size_v1',
                        'ready_display_library_kms_open_mode_v1'))
    target = ['-arch', 'arm64', f'-mmacosx-version-min={MINIMUM_MACOS}']
    warnings = ['-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-missing-declarations']

    if args.display_library:
        target.append('-DREADY_DISPLAY_LIBRARY_BUILD')

    client_objects = []
    if args.client_headers:
        # With --display-library this is the owner that lends its monitor too.
        # A separate object keeps the client protocol out of every production
        # source unit. This path does not link VGEM, simulated PCI or Qt.
        for source in ('Control', 'RangeGrant', 'Window', 'ExportReserve', 'Scanout', 'Pages', *(['ScanoutOwner'] if args.display_library else [])):
            control = objects / f'{source}.o'
            subprocess.run(['clang', *target, '-std=gnu11', '-O2', *warnings, '-fno-stack-protector',
                            '-DLKL_HOST_CONFIG_POSIX', '-DLKL_MMU_HOST_ACCESS', '-DLKL_USER_PAGE_SIZE=65536',
                            '-DREADY_LKL_CONTROL_LAB', '-I', args.client_headers.resolve(strict=True),
                            '-I', args.nvidia_source.resolve() / 'src/common/sdk/nvidia/inc',
                            '-I', lkl / 'include', '-I', SRC, '-I', HERE / 'tests',
                            '-I', HERE.parent / 'Kernel/host-include', '-I', app / 'DirectVulkan', '-isystem', vulkan,
                            '-c', HERE / f'SharedLKL/{source}.c',
                            '-o', control], check=True)
            client_objects.append(str(control))
        exports.append('ready_lkl_control_v1')
        if args.display_library:
            exports.extend(('ready_scanout_open_v1', 'ready_scanout_service_v1', 'ready_scanout_close_v1'))
        target.append('-DREADY_LKL_CONTROL_PROFILE=1')

    # The OpenPCI BAR signer (Swift, CryptoKit).
    signer = objects / 'direct_bar_sign.o'
    subprocess.run(['xcrun', 'swiftc', '-target', f'arm64-apple-macosx{MINIMUM_MACOS}', '-parse-as-library',
                    '-emit-object', str(SRC / 'direct_bar_sign.swift'), '-o', str(signer)], check=True)
    # Compile NVKMS monitor and modeset helpers with NVIDIA's pinned API headers.
    nv = args.nvidia_source.resolve() / 'src'
    nvkms = []
    for name in ('ready_display_edid', 'ready_nvkms_modeset'):
        obj = objects / f'{name}.o'
        subprocess.run(['clang', *target, '-std=c11', '-O2', *warnings, '-DLKL_HOST_CONFIG_POSIX', f'-I{lkl / "include"}',
                        f'-I{SRC}', f'-I{nv / "nvidia-modeset/interface"}', f'-I{nv / "common/sdk/nvidia/inc"}',
                        f'-I{nv / "common/inc"}', f'-I{nv / "common/unix/common/inc"}', '-c', str(SRC / f'{name}.c'),
                        '-o', str(obj)], check=True)
        nvkms.append(str(obj))
    glue = args.nvidia_glue.resolve()
    dylib = out / 'ReadyGPU.dylib'
    subprocess.run(['clang', *target, '-std=c11', '-O2', *warnings, '-fno-stack-protector', '-DLKL_HOST_CONFIG_POSIX',
                    '-DLKL_MMU_HOST_ACCESS', '-DLKL_USER_PAGE_SIZE=65536', '-fblocks', '-DNVML_EMBEDDED', '-DVULKAN_ELF_PROBE',
                    '-DLEGACY_X18', '-DREADY_ICD_BACKEND', f'-I{lkl / "include"}', f'-I{HERE / "openpci"}',
                    f'-I{HERE.parent / "Kernel/host-include"}', f'-I{SRC}', f'-I{app / "DirectVulkan"}', f'-I{app}', f'-I{TELEMETRY / "include"}',
                    '-isystem', str(vulkan), '-dynamiclib', '-Wl,-install_name,@rpath/ReadyGPU.dylib',
                    *[f'-Wl,-exported_symbol,_{name}' for name in exports],
                    *[str(path) for path in sources], str(app / 'ReadyDeviceAccess.c'), str(TELEMETRY / 'ReadyTelemetry.c'),
                    str(glue / 'module_branch_names_nvidia.c'), str(glue / 'module_glue_nvidia.S'),
                    str(signer), *nvkms, *client_objects, str(lkl / 'liblkl.a'),
                    '-framework', 'IOKit', '-framework', 'CoreFoundation', '-framework', 'Foundation', '-framework', 'CryptoKit',
                    '-o', str(dylib)], check=True)
    print(f'backend: {dylib}')


if __name__ == '__main__':
    main()
