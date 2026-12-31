#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Headless NVIDIA investigation. The default action is offline preparation."""
from __future__ import annotations

import argparse
import hashlib
import json
import math
import os
from pathlib import Path
import plistlib
import re
import subprocess
import sys
import tarfile

from test_multiprocess import BACKEND, ENGINE, DIRECT, POLICY, ROOT, TESTS, Suite, counters, digest, offline, write_json
from test_shared_lkl import SHARED, CPU_POLICY, LAB
import test_gpu_service
import test_recording
sys.path.insert(0, str(SHARED))
import build as shared

NO_NETWORK = POLICY + ' (deny file-read* file-write* (subpath "/Users"))'
MIB = 1048576
LOCAL = 384 * MIB
NV = json.loads((ENGINE / 'NVIDIA/source.json').read_text())
VERSION = NV['driver']['file'].removeprefix('NVIDIA-Linux-aarch64-').removesuffix('.run')
OWNER_RIGHTS = shared.OWNER_RIGHTS
# FFmpeg's nv-codec-headers (MIT), only for the offline NVENC/NVDEC probe: never copied into Ready.
NVCODEC_HEADERS = ('nv-codec-headers-n13.0.19.0', '86d15d1a7c0ac73a0eafdfc57bebfeba7da8264595bf531cf4d8db1c22940116')
# libva 2.24.1 (MIT, the version Mesa 26.3.1 pins; Engine/RADV/build-linux.sh), only for the headers of the offline VA probe.
LIBVA = ('libva-2.24.1', '0b4a3649ee8d683b9cce2ef094df4fb039d276c0cef7e49337c43d3b297b9f42')
VA_IMAGES = ('libva.so.2', 'libva-drm.so.2', 'libgallium_drv_video.so')


def require(condition, reason):
    if not condition:
        raise ValueError(reason)


def registry(name):
    return plistlib.loads(subprocess.check_output(['/usr/sbin/ioreg', '-a', '-l', '-r', '-n', name]))


def children(node):
    return node.get('IORegistryEntryChildren', [])


def descendants(node):
    yield node
    for child in children(node):
        yield from descendants(child)


def le(node, key, width):
    value = node.get(key)
    require(isinstance(value, bytes) and len(value) == width, 'Missing PCI/DART field')
    return int.from_bytes(value, 'little')


def geometry():
    """Correlate the single display function, mapper and firmware geometry.

    The page range bounds this function. It never indicates the current
    free space or the private implementation cost of an individual map.
    """
    names = subprocess.check_output(['/usr/sbin/ioreg', '-p', 'IOService', '-w0'], text=True)
    roots = set(re.findall(r'\bdart-(apciec[0-9]+)\b', names))
    matches = []
    for root in sorted(roots):
        for tree in registry(root):
            for d in descendants(tree):
                if d.get('IOObjectClass') != 'IOPCIDevice' or d.get('IOPCITunnelled') is not True:
                    continue
                if le(d, 'vendor-id', 4) != 0x10de or le(d, 'class-code', 4) >> 16 != 3:
                    continue
                endpoints = [p for p in children(d) if p.get('IOObjectClass') == 'IOUserService'
                             and p.get('IORegistryEntryName') == 'VFIOUserPCIDriver']
                if len(endpoints) == 1:
                    matches.append((root, d))
    require(len(matches) == 1, 'Expected one external NVIDIA display function offered by OpenPCI')
    root, gpu = matches[0]
    require(gpu.get('iommu-parent') == 'IODARTMapper is not serializable', 'Unrecognized PCI mapper')
    reg = int.from_bytes(gpu['reg'][:4], 'little')
    bdf = (reg >> 16 & 255, reg >> 11 & 31, reg >> 8 & 7)
    dart, = registry('dart-' + root)
    require(dart.get('compatible') == b'dart,t8110\0', 'Unsupported DART geometry')
    mapper = 'mapper-' + root + '-' + '-'.join(map(str, bdf))
    nub, = [child for child in descendants(dart) if child.get('IORegistryEntryName') == mapper]
    require(nub.get('IOObjectClass') == 'IODARTMapperNub' and nub.get('iommu-dart-dynamic') is True
            and sum(c.get('IOObjectClass') == 'IODARTMapper' for c in children(nub)) == 1,
            'No unique active mapper for the selected function')
    page, base, size = le(dart, 'page-size', 4), le(dart, 'vm-base', 8), le(dart, 'vm-size', 8)
    forced = le(nub, 'vm-force', 8)
    require(page == 16384 == gpu['IOPCIDeviceMapperPageSize'] and forced >= 1 << 32
            and not (forced & (forced - 1)) and forced <= base < 2 * forced and base + size <= 2 * forced
            and gpu['IOPCIDeviceMemoryMapBase'] * page == base
            and gpu['IOPCIDeviceMemoryMapSize'] * page == size
            and LOCAL * 4 <= size <= 2047 * MIB, 'The DART and PCI bounds do not agree')
    return gpu['IORegistryEntryID'], dict(page=page, aperture=size, device=le(gpu, 'device-id', 4),
                                           vendor=0x10de, max_charge=LOCAL, measured_dart_usage=False)


def availability(tool, device):
    output = subprocess.check_output([tool], text=True, env={'PATH': '/usr/bin:/bin'})
    candidates = [s for s in output.splitlines() if s.startswith(f'nvidia 10de:{device:04x} ')]
    require(len(candidates) == 1, 'The selected NVIDIA endpoint is absent or ambiguous')
    row = candidates[0]
    require('quarantined=0' in row.split(), 'Quarantined NVIDIA endpoint. Do not retry.')
    require('open=0' in row.split(), 'The NVIDIA endpoint is owned')
    generation = re.search(r'\bgeneration=([0-9]+)\b', row)
    require(generation and int(generation.group(1)), 'No OpenPCI generation')
    return int(generation.group(1))


def inputs(work, out):
    return dict(owner=work / 'shared-owner', client=work / 'shared-elf', backend=work / 'ReadyGPU.dylib',
                loader=out / 'vulkan/lib/libvulkan.1.dylib',
                module=out / f'nvidia/modules/nvidia-{VERSION}.ko',
                icd=out / f'nvidia/lib/libEGL_nvidia.so.{VERSION}', kernel=out / 'kernel/lkl/liblkl.a')


def environment(work, files, out):
    # Positive list only. No sampler, inherited mapping probes, application
    # profile, monitor modeset, UVM, performance settings or cache in HOME.
    return dict(PATH='/usr/bin:/bin', HOME=str(work), TMPDIR=str(work) + '/',
                READY_LINUX_GPU_VENDOR='nvidia', READY_DMA_DYNAMIC='1', READY_LINUX_GPU_MEM_MB='4096',
                READY_LINUX_GPU_DMA_BUDGET_MB=str(LOCAL // MIB), READY_LINUX_GPU_DMA_WINDOW_MB='128',
                READY_DMA_BUS_ALIGN_KB='64', READY_NVIDIA_KMOD='open', READY_NVIDIA_MODESET_MODULE='none',
                READY_NVIDIA_DRM_MODULE='none', READY_NVIDIA_UVM_MODULE='none',
                # The driver's own pools hand one client's freed pages to the next one.
                READY_NVIDIA_PARAMETERS='NVreg_EnableSystemMemoryPools=0',
                READY_NVIDIA_MODULE=str(files['module']), READY_NVIDIA_ICD=str(files['icd']),
                READY_NVIDIA_FIRMWARE_DIR=str(out / 'nvidia/firmware/nvidia' / VERSION),
                READY_LINUX_GPU_PROFILE='/dev/null')


def check(work, files, out):
    for kind in ('owner', 'client', 'backend', 'loader'):
        offline(work, ['codesign', '--verify', '--strict', files[kind]])
    rights = offline(work, ['codesign', '-d', '--entitlements', '-', '--xml', files['owner']])
    require(plistlib.loads(rights.stdout.encode()) == OWNER_RIGHTS,
            'The diagnostic owner needs the public OpenPCI user-client entitlements')
    env = environment(work, files, out)
    r = subprocess.run(['/usr/bin/sandbox-exec', '-p', CPU_POLICY, files['owner'],
                        '--preflight', files['loader'], files['backend']],
                       cwd=work, text=True, capture_output=True, check=True, env=env)
    row, = counters(r.stdout, 'RK_DEVICE_PREFLIGHT')
    require(row['cap'] == LOCAL and row['window'] == 128 * MIB and row['host_page'] in (4096, 16384),
            'Invalid test layout')
    return dict(version=VERSION, files={k: digest(v) for k, v in files.items()}, preflight=row)


def control_flags(s, work, out, hdr):
    return shared.control_flags(out, hdr, work)


def owner_arguments(s, work, out, hdr):
    """Sources and flags of the physical owner, for both kinds of client."""
    return shared.owner_arguments(out, hdr, work)


def prepare(work, args):
    out = args.engine_build
    hdr = work / 'uapi'
    shared.ioctl_headers(out / 'nvidia/source', args.nv_archive, hdr)
    # The controls RM exports, which the client answers like RM for any other command.
    s0 = subprocess.run([sys.executable, '-B', ENGINE / 'NVIDIA/tools/rm_exports.py', args.nv_archive, '--check',
                         SHARED / 'NVExports.h'], capture_output=True, text=True)
    require(s0.returncode == 0, 'Engine/Backend/SharedLKL/NVExports.h does not match the pinned driver: ' + s0.stdout + s0.stderr)
    s = Suite(work, args)
    s.shell([sys.executable, '-B', BACKEND / 'build.py', '--kernel', out / 'kernel',
             '--nvidia-glue', out / 'nvidia/glue', '--nvidia-source', out / 'nvidia/source',
             '--vulkan', args.sdk, '--app-sources', ENGINE / 'Host', '--output', work,
             '--client-headers', hdr])
    # Inside the owner these names are the Linux kernel's, not libc's.
    for source in (*SHARED.glob('NV*.inc'), SHARED / 'AMDSession.inc', SHARED / 'Control.c', SHARED / 'ExportReserve.c', SHARED / 'RangeGrant.c',
                   SHARED / 'Window.c'):
        require(not re.search(r'(?<![\w])v?s(n|c)?printf\(', source.read_text()), f'Kernel printf called by {source.name}')
    for stage in ('vert', 'frag'):
        name = 'client_triangle_' + stage
        s.shell(['glslangValidator', '-V', '--quiet', '--target-env', 'vulkan1.0', '--vn', name,
                 '-o', work / f'{name}.h', TESTS / f'client_triangle.{stage}'])
    common = control_flags(s, work, out, hdr)
    s.compile('range-grant', [*s.c, SHARED / 'RangeGrant.c', TESTS / 'range_grant_test.c'])
    s.execute('range-grant')
    s.compile('export-reserve', [*s.kernel_link(), '-Wno-unused-function', TESTS / 'export_reserve_test.c',
                                 SHARED / 'ExportReserve.c', SHARED / 'RangeGrant.c'])
    s.execute('export-reserve')
    # The address space of a client process (Engine/Kernel/client-mm.patch) in the real kernel: revocations, custody,
    # and after each one ends the kernel's and the shared mm's page tables still work (they once did not, on the card).
    s.compile('client-mm', [*s.kernel_link(), '-Wno-unused-function', TESTS / 'client_mm_test.c'])
    s.execute('client-mm')
    s.compile('lent-file', [*s.kernel_link(), '-Wno-unused-function', TESTS / 'lent_file_test.c'])
    s.execute('lent-file')
    s.compile('cpu-load', [*s.c, '-I', SHARED, TESTS / 'cpu_load_test.c'])
    s.execute('cpu-load')
    s.compile('nv-control-test', [*s.c, *common, TESTS / 'nv_control_test.c'])
    s.execute('nv-control-test')
    s.compile('lent-memory', [*s.lkl, *common, '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                              TESTS / 'lent_memory_test.c', SHARED / 'Scanout.c', SHARED / 'Pages.c', SHARED / 'RangeGrant.c', SHARED / 'Window.c'])
    s.execute('lent-memory')
    s.compile('shared-elf', [*s.icd_args(True), LAB, *common, SHARED / 'Peer.c', SHARED / 'DriverClient.c',
                             SHARED / 'RangeGrant.c', TESTS / 'client_device.c', TESTS / 'path_bench.c',
                             TESTS / 'shared_elf.c'])
    s.verify('shared-elf')
    symbols = s.shell(['nm', work / 'shared-elf'])
    for item in ('_opci_claim', '_ready_linux_gpu_start', '_lkl_start_kernel', '_ready_lkl_control_v1'):
        require(item not in symbols, 'Kernel ownership leaked into a client')
    s.compile('shared-owner', [*s.kernel_link(), *common, TESTS / 'device_handoff.c', SHARED / 'Control.c', SHARED / 'Scanout.c', SHARED / 'Pages.c',
                               *shared.SERVICE, SHARED / 'ExportReserve.c',
                               TESTS / 'lab_dma.c', *s.iokit])
    s.verify('shared-owner')
    files = inputs(work, out)
    cpu = subprocess.run(['/usr/bin/sandbox-exec', '-p', CPU_POLICY, files['owner'], files['icd']],
                         cwd=work, env=dict(PATH='/usr/bin:/bin', HOME=str(work), TMPDIR=str(work) + '/'),
                         capture_output=True, text=True, timeout=90, check=True)
    control = counters(cpu.stdout, 'RK_CONTROL')
    group, = counters(cpu.stdout, 'RK_CONTROL_GROUP')
    dma, = counters(cpu.stderr, 'LAB_DMA')
    for line in cpu.stdout.splitlines():
        if line.startswith('CALL_TIME '):
            print('time', line[10:], flush=True)
    require(len(control) == 2 and group == dict(separate_tasks=1, status=0) and
            all(r['opened'] == r['closed'] and r['refused'] >= 5 and r['fd_updates'] and
                not r['exit'] for r in control)
            and dma['claims'] == dma['releases'] == 1 and not dma['residual'] and not dma['uncertain'],
            'Control protocol did not pass the offline gate')
    test_gpu_service.over_lkl(work, files['owner'], files['client'], files['icd'])
    files['owner'].rename(work / 'offline-owner')
    test_gpu_service.run(work, out, hdr)
    s.compile('shared-owner', owner_arguments(s, work, out, hdr))
    # OpenPCI requires both the Ready host capability and the user client
    # entitlement scoped to the installed driver. No VM is created or run.
    # No system extension installation entitlement is requested.
    rights = work / 'owner.entitlements'
    rights.write_bytes(plistlib.dumps(OWNER_RIGHTS))
    s.shell(['codesign', '--force', '--sign', '-', '--timestamp=none', '--entitlements', rights, files['owner']])
    # The engine's backend for a process that does not own the card.
    client = work / 'client'
    client.mkdir(mode=0o700)
    s.compile('client/ReadyGPU.dylib', shared.client_arguments(out, hdr))
    symbols = s.shell(['nm', client / 'ReadyGPU.dylib'])
    for item in ('_opci_claim', '_ready_linux_gpu_start', '_lkl_start_kernel', '_ready_lkl_control_v1'):
        require(item not in symbols, 'Kernel ownership leaked into the client backend')
    s.shell(['codesign', '--force', '--sign', '-', '--timestamp=none', client / 'ReadyGPU.dylib'])
    uvm = cuda_offline(s, work, out, common, files)
    if host_tool('ffmpeg'):
        (work / 'recording').mkdir(mode=0o700)
        test_recording.encoders(work / 'recording', args.sdk)
    else:
        print('skip the encoder of recordings: no host ffmpeg', flush=True)
    extra = dict(va=va_offline(s, work, out, hdr)) if args.amd_profile else {}
    if args.mesa_source:
        extra['radv'] = radv_offline(s, work, out, hdr)
    receipt = check(work, files, out)
    write_json(work / 'offline.json', dict(control=control, group=group, dma=dma, uvm=uvm,
               negotiation=counters(cpu.stdout, 'NEGOTIATE'), files=counters(cpu.stdout, 'RK_VFS'),
               boundary=counters(cpu.stdout, 'BOUNDARY'), **extra))
    write_json(work / 'receipt.json', receipt)
    print('ok two isolated ELF clients on CPU, signed owner and backend, no physical access', flush=True)


# RM controls the drivers were seen to send and the owner now answers through RM or its firmware (Docs/SHARED_LKL.md,
# "Comandi che RM non conosce"): wherever one is asked in a simulator run it has to be admitted.
RM_FORWARDED = {0x13a: 'SYSTEM_GET_P2P_CAPS_MATRIX', 0x3d0e: 'OS_UNIX_MEMACCT_GET_LIMITS', 0x20803002: 'NVLINK_GET_NVLINK_STATUS',
                0x20808159: 'firmware', 0x20808162: 'firmware', 0x20808163: 'firmware', 0x20808164: 'firmware', 0x20808165: 'firmware',
                0x20809001: 'firmware', 0x20809009: 'firmware', 0x20809063: 'firmware', 0x20809064: 'firmware',
                0x2080a006: 'firmware', 0x2080a028: 'firmware', 0x20810107: 'BINAPI', 0x20810108: 'BINAPI', 0x20810109: 'BINAPI'}
# The one control still not sent to the owner: GPU_ATTACH_IDS with the 128 bytes of an older record, which RM answers
# with NV_ERR_INVALID_ARGUMENT before it does anything. The client gives that answer (RK_RM_WRONG_SIZE).
RM_WRONG_SIZE = {(0x215, 128)}


def rm_answers(text, where, asked=()):
    """No RM control of a simulator run may end in an answer nobody at RM gave: none refused (admitted=0) apart from
    RM_WRONG_SIZE, none answered as unknown to RM, none of a BINAPI object or of the firmware left unanswered, no
    release refused, and nothing reached the made-up RM that the owner should have answered. `asked`: commands this
    run is known to send, which must be there and admitted."""
    seen, bad = {}, []
    for line in text.splitlines():
        if line.startswith('RK_RM_QUERY command='):
            fields = dict(f.split('=', 1) for f in line.split()[1:])
            key = (int(fields['command']), int(fields['bytes']))
            seen[key[0]] = seen.get(key[0], True) and fields['admitted'] == '1'
            if fields['admitted'] != '1' and key not in RM_WRONG_SIZE:
                bad.append(line)
        elif line.startswith(('RK_RM_UNKNOWN ', 'RK_RM_BINAPI ', 'RK_RM_ORDER_REFUSED ', 'RK_NV_FREE_REFUSED ', 'RK_REFUSED nr=41 ',
                              'RK_REFUSED nr=42 ', 'SIM_FIRMWARE_UNKNOWN ', 'SIM_CONTROL_UNKNOWN ', 'RK_NV_SYS_PARAMS ')):
            bad.append(line)  # the last one: the made-up kernel has no memory blocks either, so nobody asks
        elif line.startswith('RK_REFUSED_IOCTL ') and (' nr=53 ' in line or ' nr=214 ' in line):
            bad.append(line)  # NV_ESC_RM_SHARE and NV_ESC_SYS_PARAMS have answers now
        elif line.startswith('RK_NV_SHARE ') and ' status=0 ' not in line:
            bad.append(line)  # a share policy is answered in the record's status, like RM
    wrong = text.count('RK_RM_WRONG_SIZE ')
    refused = sum(1 for line in text.splitlines() if line.startswith('RK_RM_QUERY ') and line.endswith('admitted=0'))
    missing = [hex(c) for c in asked if c not in seen]
    unanswered = [hex(c) for c in RM_FORWARDED if c in seen and not seen[c]]
    require(not bad and not missing and not unanswered and wrong == refused,
            f'RM controls without RM\'s answer in {where}: missing {missing}, refused {unanswered}, {wrong} of {refused} sizes answered\n' +
            '\n'.join(sorted(set(bad))[:20]))
    return sorted(hex(c) for c in seen if c in RM_FORWARDED)


def cuda_offline(s, work, out, common, files):
    """UVM for clients: every typed request, then the real libcuda against a made-up card."""
    place = work / 'uvm'
    place.mkdir(mode=0o700)
    s.compile('uvm/shared-owner', [*s.kernel_link(), *common, '-Wno-unused-function', TESTS / 'nv_uvm_test.c',
                                   SHARED / 'RangeGrant.c', SHARED / 'Window.c', SHARED / 'Scanout.c', SHARED / 'Pages.c'])
    s.compile('uvm/cuda-probe', [*s.c, *common, *s.sdk11, TESTS / 'cuda_probe.c'])
    result = subprocess.run(['/usr/bin/sandbox-exec', '-p', CPU_POLICY, place / 'shared-owner', './cuda-probe',
                             work / 'client/ReadyGPU.dylib', files['icd']], cwd=place, capture_output=True, text=True, errors='replace',
                            timeout=300, env=dict(PATH='/usr/bin:/bin', HOME=str(place), TMPDIR=str(place) + '/'))
    rows = {name: counters(result.stdout, name) for name in ('UVM_REQUESTS', 'UVM_CLIENT', 'UVM_GROUP', 'UVM_TEST')}
    (place / 'cuda.log').write_text(result.stdout + result.stderr)
    if result.returncode:
        lines = [line for line in result.stdout.splitlines() if line.startswith(('UVM_', 'CUDA_PROBE', 'SIM_'))]
        raise RuntimeError(f'UVM test: exit {result.returncode}\n' + '\n'.join(lines[-20:]))
    # libcuda's own questions to RM and to the firmware, each with RM's answer.
    rows['rm'] = rm_answers(result.stdout + result.stderr, place / 'cuda.log', (0x13a, 0x3d0e, 0x20803002, 0x20808159, 0x20808162, 0x20810108))
    # cuIpcGetMemHandle asks RM to open its memory to every process (RS_SHARE_TYPE_ALL). RM takes any policy for a
    # caller's own object, the owner forwards it with RM's names, and CUDA gives a handle (0; 304 with the old ENOTTY).
    # No other client could name that memory: nv_uvm_test.c checks that after such a policy.
    shared = [line for line in result.stdout.splitlines() if line.startswith('RK_NV_SHARE ')]
    require(len(shared) >= 3 and set(shared) == {'RK_NV_SHARE type=1 action=0 rights=1 target=1 on_root=0 status=0 rm_status=0'} and
            result.stdout.count('CUDA_PROBE ipc result=0') == len(shared), 'The share policy of CUDA IPC changed:\n' + '\n'.join(sorted(set(shared))))
    print('ok UVM requests, libcuda in isolated clients, two of five killed at work', flush=True)
    # Managed memory (Docs/SHARED_LKL.md, "Memoria gestita"): every CUDA probe wrote, moved and read it back; the
    # made-up kernel waited for each revocation, a silent client was ended after one wait, and nothing stayed held.
    managed = counters(result.stdout, 'UVM_MANAGED')
    direct, = counters(result.stdout, 'UVM_MANAGED_REQUESTS')
    probes = [line for line in result.stdout.splitlines() if line.startswith('CUDA_PROBE managed ')]
    require(managed and probes and all(' back_wrong=0 ' in line and ' again_wrong=0 ' in line for line in probes) and
            all(not r['held'] and not r['foreign'] and not r['reused_in_custody'] and not r['mms'] and r['late'] == r['silent']
                for r in managed) and any(r['silent'] and r['late'] == 1 for r in managed) and
            direct['custody'] == 1 and not direct['reused'] and direct['waited_ms'] >= 30,
            'Managed memory did not pass:\n' + '\n'.join(probes + [line for line in result.stdout.splitlines() if line.startswith('UVM_MANAGED')]))
    rows['managed'] = dict(direct=direct, runs=managed)
    print(f'ok managed memory in clients: {len(probes)} probes wrote, moved and read it back; custody held a page while '
          f'its client had not answered ({direct["waited_ms"]} ms); a silent client ended after one wait; nothing held', flush=True)
    rows['generations'] = cuda_generations(place, files)
    rows['linux_x64'] = cuda_linux_wire(s, place, files)
    rows['nvcodec'] = nvcodec_offline(s, place, files)
    rows['linux_view'] = linux_view_offline(s, work, out, place, files)
    return rows


def linux_view_offline(s, work, out, place, files):
    """The files and system calls of the Linux drivers in a client (tests/linux_view_probe.c): the client's sources with
    the test's import hook, one client of the made-up card. Every answer is the one Docs/SHARED_LKL.md lists: a private
    Linux HOME on the Mac where a cache can be made, renamed and removed; the owner's own files read through the owner;
    nothing of the owner's made, removed or mounted (the errno of an ordinary Linux user, never ENOSYS); timers, AF_UNIX
    sockets and POSIX shared memory that stay in the process; the process's own /proc and the Mac's processors and memory;
    no call left without an answer (no RK_MISSING)."""
    probe = [a for a in shared.client_arguments(out, work / 'uapi') if a != '-dynamiclib' and not str(a).startswith('-Wl,-install_name')]
    s.compile('uvm/linux-view-probe', [*probe, '-DREADY_ELF_TEST_IMPORTS', TESTS / 'linux_view_probe.c'])
    outdir = place / 'linux-view'
    outdir.mkdir(mode=0o700)
    result = subprocess.run(['/usr/bin/sandbox-exec', '-p', CPU_POLICY, place / 'shared-owner', './linux-view-probe',
                             work / 'client/ReadyGPU.dylib', files['icd']], cwd=place, capture_output=True, text=True, errors='replace',
                            timeout=300, env=dict(PATH='/usr/bin:/bin', HOME=str(outdir), TMPDIR=str(outdir) + '/', SIM_CHIP='tu102',
                                                  NVCODEC_PROBE_OUTPUT=str(outdir)))  # the variable only asks for one client
    (place / 'linux-view.log').write_text(result.stdout + result.stderr)
    facts = [line for line in result.stdout.splitlines() if line.startswith('LINUX_VIEW ')]
    wrong = [line for line in facts if line.endswith(' ok=0') or ' missing' in line]
    missing = sorted({line for line in (result.stdout + result.stderr).splitlines() if line.startswith('RK_MISSING ')})
    clients = counters(result.stdout, 'UVM_CLIENT')
    require(not result.returncode and not wrong and 'LINUX_VIEW done failures=0' in facts and sum(line.endswith(' ok=1') for line in facts) >= 80 and
            not missing and len(clients) == 1 and clients[0]['ok'] and clients[0]['objects'] == clients[0]['freed'],
            f'The drivers\' files and system calls changed (log {place / "linux-view.log"}):\n' + '\n'.join(wrong + missing + facts[-3:]))
    print(f'ok files and system calls of the drivers in a client: {sum(line.endswith(" ok=1") for line in facts)} answers as documented, '
          'no call without an answer', flush=True)
    return dict(facts=len(facts), missing=missing)


def nvcodec_headers(archive, destination):
    """The pinned nv-codec-headers, extracted by name: include/ffnvcodec/*.h and nothing else."""
    name, sha256 = NVCODEC_HEADERS
    require(hashlib.sha256(Path(archive).read_bytes()).hexdigest() == sha256, f'{archive} is not {name}')
    folder = destination / 'ffnvcodec'
    folder.mkdir(mode=0o700, parents=True)
    with tarfile.open(archive, 'r:gz') as tar:
        for member in tar.getmembers():
            path = member.name.split('/')
            if path[:3] == [name, 'include', 'ffnvcodec'] and len(path) == 4 and path[3].endswith('.h'):
                require(member.isfile(), f'unexpected entry {member.name}')
                (folder / path[3]).write_bytes(tar.extractfile(member).read())
    require((folder / 'nvEncodeAPI.h').is_file() and (folder / 'dynlink_nvcuvid.h').is_file(), 'incomplete nv-codec-headers')
    return destination


def nvcodec_offline(s, place, files):
    """NVENC (libnvidia-encode) and NVDEC (libnvcuvid) beside libcuda in isolated clients on a made-up ga102: one
    client, then two. With the libraries every import resolves (no stub), every entry point comes through
    ready_linux_nvcodec_symbol_v1 and NvEncodeAPIGetMaxSupportedVersion answers; with the pinned headers also the
    function list, the H.264 parser on a one-frame stream and cuvidGetDecoderCaps on a CUDA context. Without the
    libraries (an engine build before them) the resolver must give nothing."""
    lib = (s.args.nv_codec_lib or files['icd'].parent).resolve()
    icd = lib / files['icd'].name
    present = all((lib / f'{name}.so.{VERSION}').is_file() for name in ('libnvcuvid', 'libnvidia-encode'))
    flags = []
    if s.args.nv_codec_headers:
        flags = ['-DREADY_NVCODEC_HEADERS', '-I', nvcodec_headers(s.args.nv_codec_headers, place / 'nvcodec-include')]
    s.compile('uvm/nvcodec-probe', [*s.c, *s.sdk11, *flags, TESTS / 'nvcodec_probe.c'])
    if flags:  # the card mode (--nvcodec) is only built here, so it cannot rot offline
        s.compile('uvm/nvcodec-probe-hw', [*s.c, *s.sdk11, *flags, '-DREADY_NVCODEC_HARDWARE', '-I', TESTS / 'video',
                                           TESTS / 'nvcodec_probe.c', TESTS / 'video/h264_pcm.c'])
    result = subprocess.run(['/usr/bin/sandbox-exec', '-p', CPU_POLICY, place / 'shared-owner', './nvcodec-probe',
                             place.parent / 'client/ReadyGPU.dylib', icd], cwd=place, capture_output=True, text=True, errors='replace',
                            timeout=300, env=dict(PATH='/usr/bin:/bin', HOME=str(place), TMPDIR=str(place) + '/', SIM_CHIP='ga102'))
    clients = counters(result.stdout, 'UVM_CLIENT')
    groups = counters(result.stdout, 'UVM_GROUP')
    probe = [line for line in result.stdout.splitlines() if line.startswith('NVCODEC_PROBE ')]
    loader = [line for line in result.stderr.splitlines() if line.startswith('READY_ELF nvcodec ')]
    stubs = sorted({line for line in loader if ' stub=' in line})
    (place / 'nvcodec.log').write_text(result.stdout + result.stderr)
    found = dict(exit=result.returncode, present=present, headers=bool(flags), clients=clients, groups=groups,
                 probe=sorted(set(probe)), loader=sorted(set(loader)))
    # With the libraries and the headers libnvcuvid opens the card for cuvidGetDecoderCaps: its clock and performance
    # reads of the firmware are then asked and answered.
    found['rm'] = rm_answers(result.stdout + result.stderr, place / 'nvcodec.log',
                             (0x20809001, 0x20809009, 0x20809064, 0x2080a028) if present and flags else ())
    require(not result.returncode and len(clients) == 3 and all(r['ok'] and not r['killed'] and r['objects'] == r['freed'] for r in clients) and
            len(groups) == 2 and not any(r['foreign'] or r['names'] or r['scoped'] or r['left'] or r['unknown'] for r in groups) and
            result.stdout.count('NVCODEC_PROBE done=0') == 3,
            f'The NVENC/NVDEC probe did not pass (log {place / "nvcodec.log"}):\n' + '\n'.join(probe[-12:] + loader[-12:]))
    if not present:
        require(loader.count('READY_ELF nvcodec cuvid=0 encode=0 stubs=0') == 3 and result.stdout.count('NVCODEC_PROBE open=-1 early=0 cuda=1 nvenc=0/2 nvdec=0/18') == 3,
                'The resolver answered without the codec libraries')
        print('ok no NVENC/NVDEC libraries beside the ICD: the resolver gives nothing, libcuda unchanged', flush=True)
        found['verify_selftest'] = nvcodec_verify_selftest(place)
        return found
    require(not stubs and loader.count('READY_ELF nvcodec cuvid=1 encode=1 stubs=0') == 3 and
            result.stdout.count('NVCODEC_PROBE open=0 early=0 cuda=1 nvenc=2/2 nvdec=18/18') == 3 and
            result.stdout.count('NVCODEC_PROBE max_version status=0') == 3,
            'NVENC/NVDEC libraries did not load cleanly:\n' + '\n'.join(stubs + probe[-12:]))
    if flags:
        require(result.stdout.count('NVCODEC_PROBE cuda_destroy=0') == 3, 'The NVENC/NVDEC calls without an engine did not pass')
        # libnvcuvid's reads the owner answers: the old class list, the clock pairs, the device's GR caps.
        asked = [line for line in result.stdout.splitlines() if line.startswith('RK_RM_QUERY command=') and
                 int(line.split()[1].partition('=')[2]) in (0x800201, 0x20800406, 0x801109)]
        require(asked and all(line.endswith('admitted=1') for line in asked), 'libnvcuvid reads refused:\n' + '\n'.join(asked[-6:]))
        # With its VRAM duplicated between its own address spaces, cuvid reads the NVDEC caps and answers.
        caps = [line for line in result.stdout.splitlines() if line.startswith('NVCODEC_PROBE decoder_caps ')]
        require(len(caps) == 9 and all(' result=0 supported=1 engines=1 ' in line for line in caps),
                'cuvidGetDecoderCaps did not answer:\n' + '\n'.join(caps[-6:]))
    for line in sorted(set(probe)):
        print('  ', line, flush=True)
    print(f'ok NVENC/NVDEC libraries in isolated clients on a made-up ga102: one client, then two; no stub; headers {bool(flags)}', flush=True)
    if flags:
        found['card_mode'] = nvcodec_card_mode(place, files, icd)
    found['verify_selftest'] = nvcodec_verify_selftest(place)
    return found


def radv_offline(s, work, out, hdr):
    """RADV itself on made-up cards (Engine/Backend/tests/radv_offline.c), with Mesa's table of real ones from the source
    tree of the same release (--mesa-source). The profile's driver records and submits command buffers on the graphics and
    compute queues; the packets of a barrier's signal are run. By default the signals of Vega are in the upload buffer;
    with RADV_PERFTEST=eopvram (Engine/RADV/radv-eop-fence-in-vram.patch) every one is in video memory, on Vega and on
    RDNA 2, whatever memory RADV chooses for the rest; the RX 580 takes none for these barriers; integrated graphics
    changes nothing. With RADV_PERFTEST=ncl2 (Engine/RADV/radv-gfx9-nc-l2.patch) the graphics queue of Vega empties only the
    lines of ordinary memory from the L2, then the L1 with a packet of its own. No wait may be left without its signal, no
    signal may start from an old value, and no buffer may be left behind."""
    mesa, icd = s.args.mesa_source, s.args.amd_profile / 'libvulkan_radeon.so'
    place = work / 'radv'
    place.mkdir(mode=0o700)
    includes = [f'-I{mesa / folder}' for folder in ('src/amd', 'src/amd/common', 'src', 'include')]
    ours = ('lab_icd.c', 'ClientBackend.c', 'Peer.c', 'DriverClient.c', 'RangeGrant.c', 'ScanoutPort.c')
    client = [a for a in shared.client_arguments(out, hdr)
              if a != '-dynamiclib' and not str(a).startswith('-Wl,-install_name') and Path(str(a)).name not in ours]
    s.compile('radv/cards.o', ['-std=gnu11', '-O1', '-w', *includes, '-c', mesa / 'src/amd/common/amdgpu_devices.c'])
    s.compile('radv/radv-offline', [*client, *includes, TESTS / 'radv_offline.c', work / 'radv/cards.o'])
    seen = {}
    for card, options, expected in (('vega10', '', 'gtt'), ('vega10', 'eopvram', 'vram'), ('vega10', 'dmashaders,eopvram', 'vram'),
                                    ('polaris10', 'eopvram', 'vram'), ('navi21', 'eopvram', 'vram'), ('raven', 'eopvram', 'gtt'),
                                    ('vega10', 'eopvram,sam', 'vram'), ('vega10', 'dmashaders,eopvram,ncl2', 'vram'),
                                    ('vega20', 'ncl2', 'gtt'), ('polaris10', 'eopvram,ncl2', 'vram'), ('navi21', 'eopvram,ncl2', 'vram')):
        name = f'{card}-{options.replace(",", "-") or "default"}'
        result = subprocess.run(['/usr/bin/sandbox-exec', '-p', CPU_POLICY, place / 'radv-offline', icd, card, expected], cwd=place,
                                capture_output=True, text=True, errors='replace', timeout=300,
                                env=dict(PATH='/usr/bin:/bin', HOME=str(place), TMPDIR=str(place) + '/', RADV_PERFTEST=options))
        (place / f'{name}.log').write_text(result.stdout + result.stderr)
        counts = counters(result.stdout, 'SEEN')
        require(not result.returncode and len(counts) == 1 and
                f'RADV_OFFLINE card={card} expected={expected} unmet=0 failures=0' in result.stdout.splitlines() and
                bool(counts[0]['signals']) == (card != 'polaris10'), f'RADV on a made-up {name} did not pass (log {place / name}.log)')
        seen[name] = counts[0]
    print(f'ok RADV on made-up cards: {len(seen)} runs, {seen["vega10-default"]["signals"]} signals of barriers on Vega, '
          f'{seen["vega10-eopvram"]["signals_vram"]} of them in video memory with eopvram, none without', flush=True)
    return seen


def nvcodec_card_mode(place, files, icd):
    """The --nvcodec probe (nvcodec_hardware.inc) on a made-up tu102, one client, in the order of the RTX 2080 Ti log:
    the encoder session is refused for lack of RM session accounting (21, NV_ENC_ERR_INCOMPATIBLE_CLIENT_KEY: see
    Docs/SHARED_LKL.md); the decoder is created (its 176-byte and 384 KiB views, its context DMA, its 512-byte video
    buffer seen by the CPU, its channel and NVDEC object) and one I_PCM picture goes through decode and display. The
    made-up card runs no NVDEC, so pixels are not compared and the decoder is left to the owner when the process ends."""
    outdir = place / 'nvcodec-card-mode'
    outdir.mkdir(mode=0o700)
    result = subprocess.run(['/usr/bin/sandbox-exec', '-p', CPU_POLICY, place / 'shared-owner', './nvcodec-probe-hw',
                             place.parent / 'client/ReadyGPU.dylib', icd], cwd=place, capture_output=True, text=True, errors='replace',
                            timeout=600, env=dict(PATH='/usr/bin:/bin', HOME=str(place), TMPDIR=str(place) + '/', SIM_CHIP='tu102',
                                                  NVCODEC_PROBE_OUTPUT=str(outdir)))
    (place / 'nvcodec-card-mode.log').write_text(result.stdout + result.stderr)
    rm_answers(result.stdout + result.stderr, place / 'nvcodec-card-mode.log', (0x20808163, 0x20808165, 0x20809001, 0x20809009, 0x2080a028))
    steps = [line for line in result.stdout.splitlines() if line.startswith('NVCODEC_HW ')]
    clients, groups = counters(result.stdout, 'UVM_CLIENT'), counters(result.stdout, 'UVM_GROUP')
    require(not result.returncode and len(clients) == 1 and clients[0]['ok'] and clients[0]['objects'] == clients[0]['freed'] and
            len(groups) == 1 and not any(groups[0][k] for k in ('foreign', 'names', 'scoped', 'left', 'unknown', 'faults')) and
            'NVCODEC_HW step=encode_session result=21' in steps and
            'NVCODEC_HW decoder coded=256x128 target=256x128 surfaces=17 result=0' in steps and
            'NVCODEC_HW decode frames=1 decoded=1 shown=1 wrong=49152 compared=0 result=0' in steps,
            f'The card mode of the NVENC/NVDEC probe changed on the made-up card (log {place / "nvcodec-card-mode.log"}):\n' +
            '\n'.join(steps[-12:]))
    print('ok NVENC/NVDEC card mode on a made-up tu102: no encoder session from the made-up RM (21), decoder created, one picture '
          'decoded and shown', flush=True)
    return dict(steps=steps, clients=clients, groups=groups)


def libva_headers(archive, destination):
    """libva's public headers from the pinned archive, by name (va/*.h), with va_version.h made from its template."""
    name, sha256 = LIBVA
    require(hashlib.sha256(Path(archive).read_bytes()).hexdigest() == sha256, f'{archive} is not {name}')
    folder = destination / 'va'
    folder.mkdir(mode=0o700, parents=True)
    with tarfile.open(archive, 'r:gz') as tar:
        for member in tar.getmembers():
            path = member.name.split('/')
            if path[:2] == [name, 'va'] and len(path) == 3 and (path[2].endswith('.h') or path[2] == 'va_version.h.in'):
                require(member.isfile(), f'unexpected entry {member.name}')
                (folder / path[2]).write_bytes(tar.extractfile(member).read())
    template = folder / 'va_version.h.in'
    require(template.is_file() and (folder / 'va.h').is_file() and (folder / 'va_backend.h').is_file(), 'incomplete libva headers')
    text = template.read_text()
    for key, value in (('VA_API_MAJOR_VERSION', '1'), ('VA_API_MINOR_VERSION', '24'), ('VA_API_MICRO_VERSION', '0'),
                       ('VA_API_VERSION', '1.24.0')):
        text = text.replace(f'@{key}@', value)
    require('@' + 'VA_API' not in text, 'unexpected va_version.h.in')
    (folder / 'va_version.h').write_text(text)
    template.unlink()
    return destination


def va_offline(s, work, out, hdr):
    """VA-API beside RADV (--amd-profile: libvulkan_radeon.so with va/ beside it), through the client's ELF loader with
    no owner and no card (Engine/Backend/tests/va_probe.c). libva, libva-drm and the radeonsi VA driver load before RADV
    with no stub, run their initializers, and their functions come through ready_linux_va_symbol_v1; no render node can be
    opened. With the pinned libva archive (--libva-source) vaInitialize also runs: libva dlopens the driver, which the
    loader admits, finds __vaDriverInit_1_24 and calls it; with no DRM file the driver answers INVALID_PARAMETER. The same
    RADV without va/ must load as before, with nothing from the resolver."""
    profile = s.args.amd_profile
    icd = profile / 'libvulkan_radeon.so'
    require(icd.is_file() and all((profile / 'va' / name).is_file() for name in VA_IMAGES),
            f'{profile} needs libvulkan_radeon.so and va/{{{",".join(VA_IMAGES)}}}')
    place = work / 'va'
    place.mkdir(mode=0o700)
    flags = []
    if s.args.libva_source:
        flags = ['-DREADY_VA_HEADERS', '-I', libva_headers(s.args.libva_source, place / 'include')]
    probe = [a for a in shared.client_arguments(out, hdr) if a != '-dynamiclib' and not str(a).startswith('-Wl,-install_name')]
    s.compile('va/va-probe', [*probe, *flags, TESTS / 'va_probe.c'])
    bare = place / 'without-va'
    bare.mkdir(mode=0o700)
    (bare / icd.name).symlink_to(icd)

    def run(*extra):
        result = subprocess.run(['/usr/bin/sandbox-exec', '-p', CPU_POLICY, place / 'va-probe', *extra], cwd=place,
                                capture_output=True, text=True, errors='replace', timeout=300,
                                env=dict(PATH='/usr/bin:/bin', HOME=str(place), TMPDIR=str(place) + '/'))
        (place / ('va-absent.log' if 'absent' in extra else 'va.log')).write_text(result.stdout + result.stderr)
        probe_lines = [line for line in result.stdout.splitlines() if line.startswith('VA_PROBE ')]
        loader = [line for line in result.stderr.splitlines() if line.startswith('READY_ELF va ')]
        return result, probe_lines, loader

    result, lines, loader = run(icd)
    stubs = [line for line in loader if ' stub=' in line]
    headers = bool(flags)
    require(not result.returncode and not stubs and loader.count('READY_ELF va libva=1 drm=1 driver=1 stubs=0') == 1 and
            'VA_PROBE symbols=21/21 foreign=0' in lines and 'VA_PROBE display=0 fd=-1' in lines and 'VA_PROBE done=0' in lines and
            (not headers or ('VA_PROBE initialize=18 invalid_parameter=1 api=1.24 text=invalid parameter' in lines and
                             'NVML_ELF_DLSYM_RESOLVED name=__vaDriverInit_1_24' in result.stderr)),
            f'The VA probe did not pass (log {place / "va.log"}):\n' + '\n'.join(lines + loader))
    absent, absent_lines, absent_loader = run(bare / icd.name, 'absent')
    require(not absent.returncode and not absent_loader and 'VA_PROBE symbols=0/21 foreign=0' in absent_lines and
            'VA_PROBE absent display=0 fd=-1' in absent_lines,
            f'RADV without va/ did not load as before (log {place / "va-absent.log"}):\n' + '\n'.join(absent_lines + absent_loader))
    for line in lines:
        print('  ', line, flush=True)
    print(f'ok VA-API beside RADV through the ELF loader: three images, no stub, resolver, no render node without an owner; '
          f'vaInitialize {headers}; RADV alone unchanged', flush=True)
    return dict(lines=lines, loader=loader, absent=absent_lines, headers=headers)


def cuda_linux_wire(s, place, files):
    """The CUDA path of Linux x86-64 titles without FEX or LKD: the guest libcuda.so.1 code over the real messages
    to the host side, and the real libcuda of a client behind it. One program, then two at once, on two generations."""
    LW = ENGINE / 'LinuxWine'
    s.compile('uvm/cuda-wire', [*s.c, *s.sdk11, '-DREADY_CUDA_NATIVE=1', '-I', LW / 'bridge', '-I', LW / 'cuda',
                                LW / 'tests/cuda_wire.c', LW / 'cuda/guest.c', LW / 'cuda/ReadyLinuxCudaHost.c'])
    found = {}
    for chip in ('tu102', 'ga102'):
        result = subprocess.run(['/usr/bin/sandbox-exec', '-p', CPU_POLICY, place / 'shared-owner', './cuda-wire',
                                 place.parent / 'client/ReadyGPU.dylib', files['icd']], cwd=place, capture_output=True, text=True,
                                errors='replace', timeout=300,
                                env=dict(PATH='/usr/bin:/bin', HOME=str(place), TMPDIR=str(place) + '/', SIM_CHIP=chip))
        clients = counters(result.stdout, 'UVM_CLIENT')
        wire = [line for line in result.stdout.splitlines() if line.startswith('CUDA_WIRE messages=')]
        (place / f'cuda-wire-{chip}.log').write_text(result.stdout + result.stderr)
        found[chip] = dict(exit=result.returncode, clients=clients, wire=wire)
        require(not result.returncode and len(clients) == 3 and all(r['ok'] for r in clients) and
                result.stdout.count('CUDA_PROBE done=0') == 3 and result.stdout.count('copy pageable_to_locked bytes=4194304 wrong=0') == 3 and
                result.stdout.count('copy locked_to_pageable bytes=4194304 wrong=0') == 3 and result.stdout.count('callback=42 host=7') == 3 and
                result.stdout.count('cuStreamSynchronize(forged) result=400') == 3 and result.stdout.count('cuMemAllocManaged result=801') == 3,
                f'The Linux x86-64 CUDA path did not pass on a made-up {chip}:\n' + '\n'.join(result.stdout.splitlines()[-30:]))
        found[chip]['rm'] = rm_answers(result.stdout + result.stderr, place / f'cuda-wire-{chip}.log')
        print(f'ok Linux x86-64 CUDA path on a made-up {chip}: one program, then two together', wire[0] if wire else '', flush=True)
    return found


def cuda_generations(place, files):
    """The same real libcuda against an Ampere, an Ada and a Blackwell card made up from the pinned
    driver's class lists: one client, then two at work together. Requests the owner refuses are kept."""
    found = {}
    for chip in ('ga102', 'ad102', 'gb202'):
        result = subprocess.run(['/usr/bin/sandbox-exec', '-p', CPU_POLICY, place / 'shared-owner', './cuda-probe',
                                 place.parent / 'client/ReadyGPU.dylib', files['icd']], cwd=place, capture_output=True, text=True,
                                errors='replace', timeout=300,
                                env=dict(PATH='/usr/bin:/bin', HOME=str(place), TMPDIR=str(place) + '/', SIM_CHIP=chip))
        text = result.stdout + result.stderr
        (place / f'cuda-{chip}.log').write_text(text)
        clients = counters(result.stdout, 'UVM_CLIENT')
        groups = counters(result.stdout, 'UVM_GROUP')
        refused = sorted({line for line in text.splitlines() if line.startswith(('RK_MISSING ', 'RK_SHAPE_DENIED ', 'RK_NAME_DENIED ',
                          'RK_REFUSED_IOCTL ', 'RK_UVM_REFUSED ', 'RK_UVM_NOT_OFFERED ')) or ('admitted=0' in line and line.startswith('RK_RM_'))})
        rm_answers(text, place / f'cuda-{chip}.log')  # on every generation, also where cuInit stops (gb202)
        steps = [line for line in result.stdout.splitlines() if line.startswith('CUDA_PROBE version=')]
        found[chip] = dict(exit=result.returncode, clients=clients, groups=groups, refused=refused, devices=sorted(set(steps)))
        if chip == 'gb202':
            # The known limit: from Hopper on libcuda wants the doorbell page through BAR1
            # (HOPPER_USERMODE_A, bBar1Mapping=1). The owner lends no BAR1 page that is not
            # VRAM in custody, so cuInit answers "no device". Nothing else may differ.
            require(result.returncode == 5 and 'CUDA_PROBE call=cuInit result=100' in result.stdout and
                    f'RK_SHAPE_REFUSED kind={0xc661} place=18 parents=2 plain=0 first=1' in result.stderr and
                    len(clients) == 1 and clients[0]['objects'] == clients[0]['freed'] and
                    not any(r['foreign'] or r['names'] or r['scoped'] or r['left'] or r['unknown'] for r in groups),
                    'libcuda on a made-up gb202 changed: see Docs/SHARED_LKL.md, CUDA on Blackwell')
            print('ok libcuda on a made-up gb202 stops where documented: BAR1 doorbell page refused, cuInit 100', flush=True)
            continue
        if result.returncode:
            lines = [line for line in result.stdout.splitlines() if line.startswith(('UVM_', 'CUDA_PROBE', 'SIM_'))]
            raise RuntimeError(f'UVM test on {chip}: exit {result.returncode}\n' + '\n'.join(lines[-24:]) + '\n' + '\n'.join(refused))
        require(len(clients) == 3 and all(r['ok'] and not r['killed'] and r['objects'] == r['freed'] for r in clients) and
                len(groups) == 2 and not any(r['foreign'] or r['names'] or r['scoped'] or r['left'] or r['unknown'] for r in groups) and
                result.stdout.count('CUDA_PROBE done=0') == 3 and ' copy bytes=4194304 wrong=0' in result.stdout and
                'compute=8' in result.stdout, f'libcuda on a made-up {chip} did not pass the offline gate')
        print(f'ok libcuda on a made-up {chip}: one client, then two together; refused kinds {len(refused)}', flush=True)
        for line in refused:
            print('  refused', line, flush=True)
    return found


def validate_dma(path, device):
    baseline = json.loads(path.read_text())
    require(not baseline['hardware'] and not baseline['incomplete'] and 'sanitized' in baseline['controls'],
            'Run the full offline DMA checks with sanitizers first')
    d = baseline['dma']
    boundary, = d['boundary']
    worst, = d['random']
    require(boundary['limit'] == 2047 * MIB and not boundary['residual'] and boundary['refused'] >= 6
            and worst['checks'] >= 16000 and not worst['residual'] and worst['charged_peak'] == worst['fake_peak']
            and min(i['logical_bytes'] for i in d['stream']) == 8 * 1024 * MIB
            and len({i['sha256'] for i in d['stream']}) == 1 and len(d['fault']) >= 5,
            'Incomplete DMA proof')
    for sim in d['simulated_sessions']:
        require(sim['claims'] == sim['releases'] == 1 and not sim['uncertain'] and not sim['residual'],
                'Simulated session did not release')
    require(any(i['vendor'] == device['vendor'] for i in d['simulated_sessions']), 'Vendor control absent')


def client_result(results):
    """What the clients did by themselves, apart from process exits and the owner's copies."""
    views = [v for v in results.get('rk_memory_lent', []) if not v['status']]
    require(not any(v['writable'] for v in views if v['kind'] == 0xde) and
            all(v['reserve'] for v in views if v['kind'] != 0xde), 'Unsafe system memory view')
    for lost in ('client_pixels', 'client_mismatch', 'client_step'):
        if results.get(lost):
            return 'wrong_gpu_result'
    devices = [d for d in results.get('client_device', []) if d['created'] and not d['result']]
    copies = [c for c in results.get('client_copy', []) if not c['stage'] and c['rounds'] == 32 and c['bytes'] == 32 * 65536]
    frames = {(f['role'], f['phase']): f for f in results.get('client_frames', [])
              if f['frames'] == 120 and f['pixels'] == 120 * 64 * 64}
    window, = results.get('rk_window') or [dict(clean=0)]
    settled, = results.get('rk_registers') or [dict(settled=0)]
    clean = (window['clean'] and settled['settled'] and settled['granted'] == settled['retired'] and
             not settled['outstanding'] and settled['references'] == settled['baseline'] and settled['replace_refused'])
    if len(devices) == len(copies) == 3 and set(frames) == {(0, 0), (1, 0), (1, 1), (1, 2), (2, 2)} and clean:
        def together(a, b):
            return min(frames[a]['ended'], frames[b]['ended']) - max(frames[a]['began'], frames[b]['began'])
        results['overlap_ns'] = [together((0, 0), (1, 0)), together((1, 2), (2, 2))]
        results['alone_after_exit'] = frames[1, 1]['began'] > frames[0, 0]['ended']
        if min(results['overlap_ns']) > 0 and results['alone_after_exit']:
            return 'native_multiprocess'
    if devices and copies:
        return 'native_devices'
    if any(not a['status'] for a in results.get('negotiate', [])):
        return 'negotiated_only'
    return 'incomplete_discovery'


def collect(log, info, status):
    """Typed counters only. The raw log never leaves the private directory."""
    data = log.read_text(errors='replace')
    results = dict(schema=1, gpu=info, exit=status, nvidia=VERSION,
                   released=data.count('READY_LINUX_GPU openpci_released=1'),
                   endpoint_opened=data.count('READY_LINUX_GPU openpci_endpoint='),
                   acquired=data.count('READY_LINUX_GPU openpci_claimed=1'),
                   halt=data.count('READY_LINUX_GPU lkl_halt=0'),
                   bus_master_off=data.count('READY_LINUX_GPU bus_master_off=1'),
                   incomplete=[], after_available=False)
    for name in ('RK_DEVICE_ACQUIRE', 'RK_DEVICE_DMA', 'RK_DEVICE_BEGIN', 'RK_DEVICE_COPY',
                 'RK_DEVICE_DONE', 'RK_CONTROL', 'RK_CONTROL_GROUP', 'RK_VFS', 'RK_REFUSED_IOCTL',
                 'RK_NV_CARDS', 'RK_NV_VERSION', 'RK_DISCOVERY', 'RK_ELF', 'NEGOTIATE', 'INSTANCE',
                 'ADAPTER', 'BOUNDARY', 'READY_DMA', 'RK_RM_ALLOC', 'RK_RM_QUERY', 'RK_RM_STATUS',
                 'RK_NV_OBJECT', 'RK_NV_DEVICE', 'RK_NV_VA', 'RK_NV_HEAP', 'RK_NV_RESERVE',
                 'RK_NV_MEMORY', 'RK_NV_ATTACH', 'RK_NV_EXPORT', 'RK_NV_EXPORTED', 'RK_NV_DUPLICATE',
                 'RK_NV_FD', 'RK_NV_DUP_CLASS', 'RK_MISSING', 'RK_NV_SYSTEM', 'RK_NV_SYSTEM_RESULT',
                 'RK_OWNER_MEMORY', 'RK_OWNER_USERMODE', 'RK_NV_SPACE', 'RK_NV_MAPPED', 'RK_NV_VIEW',
                 'RK_NV_UNMAPPED', 'RK_REGISTERS_LENT', 'RK_REGISTERS_DENIED', 'RK_REGISTERS_OPEN', 'RK_MEMORY_LENT', 'RK_EXPORT_HELD', 'RK_VIRTUAL', 'RK_WINDOW', 'RK_WINDOW_LENT', 'RK_CUSTODY_REFUSED', 'RK_CUSTODY_FAILED',
                 'CLIENT_GPU', 'CLIENT_DEVICE', 'CLIENT_COPY', 'CLIENT_SUBMIT', 'CLIENT_CLOSED', 'CLIENT_FRAMES', 'CLIENT_PIXELS', 'CLIENT_STEP', 'CLIENT_MISMATCH', 'RK_HEAP', 'RK_BIND_DENIED', 'RK_NAME_DENIED', 'RK_SHAPE_DENIED', 'RK_NV_EVENT', 'RK_NV_EVENT_FD',
                 'RK_NV_CONTEXT', 'RK_NV_BOUND', 'RK_REGISTERS', 'RK_REFUSED_OBJECT', 'RK_EVENTS', 'RK_VULKAN', 'READY_LOCAL_TRIANGLE'):
        results[name.lower()] = counters(data, name)
    return results


def run_device(work, args):
    out = args.engine_build
    files = inputs(work, out)
    require(check(work, files, out) == json.loads((work / 'receipt.json').read_text()),
            'The prepared artifacts have changed')
    endpoint, info = geometry()
    validate_dma(args.dma_results, info)
    before = availability(args.query, info['device'])
    env = environment(work, files, out)
    env.update(READY_LINUX_GPU_PCI_ID=str(endpoint), READY_ELF_IOSTATS='1')
    command = ['/usr/bin/sandbox-exec', '-p', NO_NETWORK, files['owner'],
               '--device', files['loader'], files['backend']]
    log = work / 'private-device.log'
    # Exclusive one-shot log. No automatic retry, timeout or kill. The
    # owner waits on its own fence and preserves any uncertain backing.
    with log.open('xb') as f:
        print('device start', info['vendor'], info['device'], 'local cap', info['max_charge'], flush=True)
        task = subprocess.Popen(command, cwd=work, env=env, stdin=subprocess.DEVNULL,
                                stdout=f, stderr=subprocess.STDOUT, start_new_session=True)
        status = task.wait()
    results = collect(log, info, status)
    write_json(work / 'device.json', results)
    after = availability(args.query, info['device'])
    results['after_available'] = True
    results['generation_changed'] = before != after
    if status or results['released'] != 1 or results['halt'] != 1 or results['acquired'] != 1:
        results['incomplete'].append('owner lifecycle')
    if not results['bus_master_off'] or not results['generation_changed']:
        results['incomplete'].append('release evidence')
    if len(results['rk_device_copy']) != 2 or any(
            x['bytes'] != 256 or x['expected'] != x['observed'] for x in results['rk_device_copy']):
        results['incomplete'].append('owner readback')
    if len(results['ready_dma']) != 1 or any(
            x['peak'] + x['reserve'] + x['margin_min'] != x['limit'] or x['limit'] > LOCAL or
            x['residual'] or x['uncertain'] for x in results['ready_dma']):
        results['incomplete'].append('DMA accounting')
    if len(results['rk_control']) != 3 or any(
            x['exit'] or x['status'] or x['opened'] != x['closed'] or x['objects'] != x['freed'] or
            x['sessions'] != x['retired'] for x in results['rk_control']):
        results['incomplete'].append('isolated clients')
    results['client_result'] = client_result(results)
    if results['client_result'] == 'incomplete_discovery':
        results['incomplete'].append('driver discovery')
    results['independent_device_submissions'] = results['client_result'] in ('native_devices', 'native_multiprocess')
    write_json(work / 'device.json', results)
    print('device exit', status, 'release markers', results['released'], 'available', results['after_available'],
          'readbacks', len(results['rk_device_copy']), 'control clients', len(results['rk_control']), flush=True)
    print('client result', results['client_result'], 'overlap_ns', results.get('overlap_ns'), flush=True)
    require(not results['incomplete'], ', '.join(results['incomplete']))


def run_cuda(work, args):
    """One owner, one client that uses CUDA. The same checks before and after as the device run."""
    out = args.engine_build
    files = inputs(work, out)
    require(check(work, files, out) == json.loads((work / 'receipt.json').read_text()), 'The prepared artifacts have changed')
    endpoint, info = geometry()
    validate_dma(args.dma_results, info)
    before = availability(args.query, info['device'])
    env = environment(work, files, out)
    env.update(READY_LINUX_GPU_PCI_ID=str(endpoint), READY_LKL_EXPORT_MB='1024', READY_LINUX_GPU_DMA_BUDGET_MB='1024',
               READY_NVIDIA_UVM_MODULE=str(out / f'nvidia/modules/nvidia-uvm-{VERSION}.ko'))
    command = ['/usr/bin/sandbox-exec', '-p', NO_NETWORK, files['owner'], '--program', files['loader'], files['backend'],
               work / 'uvm/cuda-probe', work / 'client/ReadyGPU.dylib']
    log = work / 'private-cuda.log'
    with log.open('xb') as f:
        status = subprocess.Popen(command, cwd=work, env=env, stdin=subprocess.DEVNULL, stdout=f, stderr=subprocess.STDOUT,
                                  start_new_session=True).wait()
    text = log.read_text(errors='replace')
    # Refused calls by kind. Those of the offline run are expected, see Docs/SHARED_LKL.md.
    refused = {}
    for line in text.splitlines():
        if (line.startswith(('RK_UVM_REFUSED ', 'RK_UVM_NOT_OFFERED ', 'RK_CUDA_MEMORY_REFUSED ', 'RK_CUDA_PAGES_REFUSED ', 'RK_MISSING ',
                             'RK_SHAPE_DENIED ', 'RK_SHAPE_REFUSED ', 'RK_NAME_DENIED ', 'RK_BIND_DENIED ', 'RK_REGISTERS_DENIED ',
                             'RK_REFUSED_IOCTL ', 'RK_RM_UNKNOWN ', 'RK_RM_WRONG_SIZE ', 'RK_RM_BINAPI ', 'RK_RM_ORDER_REFUSED ',
                             'RK_NV_FREE_REFUSED ', 'RK_NV_SYS_PARAMS ', 'RK_NV_SHARE '))
                or ('admitted=0' in line and line.startswith('RK_RM_'))):
            refused[line] = refused.get(line, 0) + 1
    steps = [line for line in text.splitlines() if line.startswith('CUDA_PROBE ')]
    result = dict(schema=1, gpu=info, exit=status, steps=steps, refused=refused,
                  released=text.count('READY_LINUX_GPU openpci_released=1'), halt=text.count('READY_LINUX_GPU lkl_halt=0'),
                  control=counters(text, 'RK_CONTROL'), dma=counters(text, 'READY_DMA'), passed='CUDA_PROBE done=0' in steps)
    write_json(work / 'cuda.json', result)
    after = availability(args.query, info['device'])
    for line in steps:
        print(line)
    for line, count in sorted(refused.items()):
        print('refused', count, line)
    require(not status and result['passed'] and result['released'] == 1 and result['halt'] == 1 and before != after,
            f'CUDA in a client did not pass, see {log}')


NVCODEC_SIZE, NVCODEC_FRAMES, NVCODEC_PSNR_MIN = (256, 128), 8, 30.0
PCM_DECODED_BYTES = 6 * 256 * 128 * 3 // 2  # tests/video/h264_pcm.h: PCM_FRAMES pictures of PCM_WIDTH x PCM_HEIGHT


def host_tool(name):
    """ffmpeg/ffprobe of the host (Homebrew), offline: run in the no-network sandbox."""
    for folder in ('/opt/homebrew/bin', '/usr/local/bin'):
        if (Path(folder) / name).is_file():
            return Path(folder) / name
    return None


def verify_nvcodec(outdir):
    """The NVENC stream with the host's ffmpeg, against the pictures the probe encoded: H.264, the size and frame count
    asked, and every picture's luma PSNR at least NVCODEC_PSNR_MIN. The NVDEC pictures were compared byte for byte by
    the probe itself (NVCODEC_HW shown ... wrong=0); here only their size."""
    ffmpeg, ffprobe = host_tool('ffmpeg'), host_tool('ffprobe')
    require(ffmpeg and ffprobe, 'No host ffmpeg/ffprobe to verify the NVENC stream')
    (width, height), frames = NVCODEC_SIZE, NVCODEC_FRAMES
    picture = width * height * 3 // 2
    source = (outdir / 'nvenc_source.nv12').read_bytes()
    stream = outdir / 'nvenc.h264'
    require(len(source) == frames * picture and stream.is_file() and stream.stat().st_size, f'Incomplete NVENC output in {outdir}')
    sandbox = ['/usr/bin/sandbox-exec', '-p', NO_NETWORK]
    probe = subprocess.run([*sandbox, ffprobe, '-v', 'error', '-count_frames', '-select_streams', 'v:0', '-show_entries',
                            'stream=codec_name,profile,width,height,pix_fmt,nb_read_frames', '-of', 'json', stream],
                           capture_output=True, text=True, check=True, timeout=120)
    info = json.loads(probe.stdout)['streams'][0]
    decoded = subprocess.run([*sandbox, ffmpeg, '-v', 'error', '-i', stream, '-f', 'rawvideo', '-pix_fmt', 'nv12', '-'],
                             capture_output=True, check=True, timeout=120).stdout
    psnr = []
    for k in range(min(frames, len(decoded) // picture)):
        a, b = source[k * picture:k * picture + width * height], decoded[k * picture:k * picture + width * height]
        error = sum((x - y) * (x - y) for x, y in zip(a, b)) / (width * height)
        psnr.append(99.0 if not error else round(10 * math.log10(255 * 255 / error), 2))
    nvdec = outdir / 'nvdec.nv12'
    result = dict(codec=info.get('codec_name'), profile=info.get('profile'), width=info.get('width'), height=info.get('height'),
                  frames=int(info.get('nb_read_frames', 0)), decoded_bytes=len(decoded), psnr_y=psnr,
                  nvdec_bytes=nvdec.stat().st_size if nvdec.exists() else None)
    require(result['codec'] == 'h264' and (result['width'], result['height']) == NVCODEC_SIZE and result['frames'] == frames and
            len(decoded) == len(source) and min(psnr) >= NVCODEC_PSNR_MIN, f'The NVENC stream does not verify: {result}')
    print(f"ok NVENC stream: {result['codec']} {result['profile']} {result['width']}x{result['height']}, {result['frames']} frames, "
          f"psnr_y_min={min(psnr)}", flush=True)
    return result


def nvcodec_verify_selftest(place):
    """verify_nvcodec() on a stream the host makes (libx264, the probe's pictures and QP): the checker itself, offline."""
    ffmpeg = host_tool('ffmpeg')
    if not ffmpeg:
        print('skip NVENC stream checker: no host ffmpeg', flush=True)
        return None
    outdir = place / 'nvcodec-verify-selftest'
    outdir.mkdir(mode=0o700)
    (width, height), frames = NVCODEC_SIZE, NVCODEC_FRAMES
    data = bytearray()
    for frame in range(frames):  # nvcodec_hardware.inc, hw_picture()
        for y in range(height):
            data += bytes(235 if 0 <= x - frame * 8 < 48 and 0 <= y - frame * 4 < 48 else 16 + (x + y + frame * 3) % 200
                          for x in range(width))
        for y in range(height // 2):
            for x in range(width // 2):
                data += bytes((64 + (x * 2 + frame * 5) % 128, 64 + (y * 2 + frame * 7) % 128))
    (outdir / 'nvenc_source.nv12').write_bytes(data)
    subprocess.run(['/usr/bin/sandbox-exec', '-p', NO_NETWORK, ffmpeg, '-v', 'error', '-f', 'rawvideo', '-pix_fmt', 'nv12',
                    '-s', f'{width}x{height}', '-i', outdir / 'nvenc_source.nv12', '-c:v', 'libx264', '-qp', '24', '-g', str(frames),
                    '-bf', '0', '-profile:v', 'main', '-f', 'h264', outdir / 'nvenc.h264'], check=True, timeout=120)
    return verify_nvcodec(outdir)


def run_nvcodec(work, args):
    """One owner, one client that encodes with NVENC and decodes with NVDEC through the SDK libraries (nvcodec_probe.c with
    nvcodec_hardware.inc). The same checks before and after as --cuda; the host verifies the stream with ffmpeg afterwards."""
    out = args.engine_build
    files = inputs(work, out)
    require(check(work, files, out) == json.loads((work / 'receipt.json').read_text()), 'The prepared artifacts have changed')
    require(args.nv_codec_headers, '--nvcodec needs --nv-codec-headers')
    lib = (args.nv_codec_lib or files['icd'].parent).resolve()
    icd = lib / files['icd'].name
    require(icd.is_file() and all((lib / f'{name}.so.{VERSION}').is_file() for name in ('libnvcuvid', 'libnvidia-encode')),
            f'No NVENC/NVDEC libraries beside {icd}: give --nv-codec-lib')
    n = 1
    while (work / f'nvcodec-{n}').exists() or (work / f'private-nvcodec-{n}.log').exists():
        n += 1
    outdir, binary = work / f'nvcodec-{n}', work / f'nvcodec-{n}-bin'
    binary.mkdir(mode=0o700)
    s = Suite(work, args)
    include = nvcodec_headers(args.nv_codec_headers, binary / 'include')
    s.compile(f'nvcodec-{n}-bin/nvcodec-probe', [*s.c, *s.sdk11, '-DREADY_NVCODEC_HEADERS', '-DREADY_NVCODEC_HARDWARE', '-I', include,
                                                  '-I', TESTS / 'video', TESTS / 'nvcodec_probe.c', TESTS / 'video/h264_pcm.c'])
    endpoint, info = geometry()
    validate_dma(args.dma_results, info)
    before = availability(args.query, info['device'])
    env = environment(work, files, out)
    env.update(READY_LINUX_GPU_PCI_ID=str(endpoint), READY_LKL_EXPORT_MB='1024', READY_LINUX_GPU_DMA_BUDGET_MB='1024',
               READY_NVIDIA_UVM_MODULE=str(out / f'nvidia/modules/nvidia-uvm-{VERSION}.ko'), READY_NVIDIA_ICD=str(icd))
    outdir.mkdir(mode=0o700)
    command = ['/usr/bin/sandbox-exec', '-p', NO_NETWORK, files['owner'], '--program', files['loader'], files['backend'],
               binary / 'nvcodec-probe', work / 'client/ReadyGPU.dylib', outdir]
    log = work / f'private-nvcodec-{n}.log'
    print('nvcodec start', hex(info['device']), 'icd', icd, 'output', outdir, flush=True)
    with log.open('xb') as f:  # one-shot; no retry, timeout or kill
        status = subprocess.Popen([str(c) for c in command], cwd=work, env=env, stdin=subprocess.DEVNULL, stdout=f,
                                  stderr=subprocess.STDOUT, start_new_session=True).wait()
    text = log.read_text(errors='replace')
    after = availability(args.query, info['device'])
    refused = {}
    for line in text.splitlines():
        if (line.startswith(('RK_UVM_REFUSED ', 'RK_UVM_NOT_OFFERED ', 'RK_CUDA_MEMORY_REFUSED ', 'RK_CUDA_PAGES_REFUSED ', 'RK_MISSING ',
                             'RK_SHAPE_DENIED ', 'RK_SHAPE_REFUSED ', 'RK_NAME_DENIED ', 'RK_BIND_DENIED ', 'RK_REGISTERS_DENIED ',
                             'RK_REFUSED_IOCTL ', 'RK_RM_UNKNOWN ', 'RK_RM_WRONG_SIZE ', 'RK_RM_BINAPI ', 'RK_RM_ORDER_REFUSED ',
                             'RK_NV_FREE_REFUSED ', 'RK_NV_SYS_PARAMS ', 'RK_NV_SHARE ', 'RK_NV_DUP_CLASS '))
                or ('admitted=0' in line and line.startswith('RK_RM_'))):
            refused[line] = refused.get(line, 0) + 1
    steps = [line for line in text.splitlines() if line.startswith(('NVCODEC_PROBE ', 'NVCODEC_HW ', 'READY_ELF nvcodec '))]
    result = dict(schema=1, gpu=info, exit=status, steps=steps, refused=refused, icd=str(icd),
                  released=text.count('READY_LINUX_GPU openpci_released=1'), halt=text.count('READY_LINUX_GPU lkl_halt=0'),
                  control=counters(text, 'RK_CONTROL'), generation_changed=before != after,
                  passed='NVCODEC_PROBE done=0' in steps)
    # Both halves have to pass: six pictures decoded and equal, eight encoded and good after the host's ffmpeg.
    result['decoded'] = any(line.startswith('NVCODEC_HW decode frames=6 decoded=6 shown=6 wrong=0 compared=1 result=0')
                            for line in steps)
    result['encoded'] = any(line.startswith('NVCODEC_HW encode frames=8 written=8 ') and line.endswith(' result=0') for line in steps)
    try:
        result['verify'] = verify_nvcodec(outdir) if result['encoded'] else dict(error='nothing encoded')
    except (RuntimeError, ValueError, OSError, subprocess.CalledProcessError, KeyError, IndexError) as error:
        result['verify'] = dict(error=str(error))
    write_json(work / f'nvcodec-{n}.json', result)
    for line in steps:
        print(line)
    for line, count in sorted(refused.items()):
        print('refused', count, line)
    require(not status and result['released'] == 1 and result['halt'] == 1 and before != after, f'Owner lifecycle incomplete, see {log}')
    print('nvcodec decode', 'pass' if result['decoded'] else 'FAIL', '| encode',
          'pass' if result['encoded'] and 'error' not in result['verify'] else 'FAIL', flush=True)
    require(result['decoded'] and result['encoded'] and 'error' not in result['verify'],
            f'NVENC/NVDEC on the card did not pass, see {log}')


def run_cuda_pair(work, args):
    """The production service with two programs that use CUDA at the same time, each with its own driver
    in its own process. One owner, one acquisition, one DMA budget. Run in the background until it ends."""
    out = args.engine_build
    files = inputs(work, out)
    require(check(work, files, out) == json.loads((work / 'receipt.json').read_text()), 'The prepared artifacts have changed')
    endpoint, info = geometry()
    validate_dma(args.dma_results, info)
    before = availability(args.query, info['device'])
    env = environment(work, files, out)
    env.update(READY_LINUX_GPU_PCI_ID=str(endpoint), READY_LKL_EXPORT_MB='1024', READY_LINUX_GPU_DMA_BUDGET_MB='1024',
               READY_NVIDIA_UVM_MODULE=str(out / f'nvidia/modules/nvidia-uvm-{VERSION}.ko'),
               READY_SHARED_GPU=f"{info['vendor']}:{info['device']}".replace('0x', ''))
    folder = work / 'pair'
    folder.mkdir(mode=0o700)
    socket = folder / 'owner'
    log = work / 'private-cuda-pair.log'
    repeat = str(args.repeat)
    with log.open('xb') as f:
        service = subprocess.Popen(['/usr/bin/sandbox-exec', '-p', NO_NETWORK, files['owner'], '--service', socket, files['loader'],
                                    files['backend']], cwd=work, env=env, stdin=subprocess.PIPE, stdout=f, stderr=subprocess.STDOUT)
        # Same session as the programs that join: the service reads each one's process group, which
        # macOS does not tell a process of another session (getpgid, EPERM). Ready does the same.
        # The socket appears when the card is owned and the service listens. Never a signal to the owner.
        import time
        for _ in range(1200):
            if socket.exists() or service.poll() is not None:
                break
            time.sleep(0.25)
        joined = []
        if socket.exists():
            for seed in (1, 2):
                logs = (work / f'private-cuda-{seed}.log').open('xb')
                joined.append((subprocess.Popen(['/usr/bin/sandbox-exec', '-p', NO_NETWORK, files['owner'], '--join', socket, 'game',
                                                 work / 'uvm/cuda-probe', work / 'client/ReadyGPU.dylib'], cwd=work,
                                                env=dict(env, CUDA_PROBE_SEED=str(seed), CUDA_PROBE_REPEAT=repeat),
                                                stdin=subprocess.DEVNULL, stdout=logs, stderr=subprocess.STDOUT), logs))
            codes = [task.wait() for task, _ in joined]
            for _, logs in joined:
                logs.close()
        else:
            codes = []
        service.stdin.close()  # as when Ready ends: the service lets every program go and releases the card
        status = service.wait()
    text = log.read_text(errors='replace')
    programs = [(work / f'private-cuda-{seed}.log').read_text(errors='replace') if (work / f'private-cuda-{seed}.log').exists() else ''
                for seed in (1, 2)]
    windows = [[{k: float(v) for k, v in re.findall(r'(\w+)=([0-9.]+)', line)} for line in p.splitlines()
                if line.startswith('CUDA_PROBE window ')] for p in programs]
    result = dict(schema=1, gpu=info, exit=status, codes=codes, repeat=args.repeat,
                  steps=[[line for line in p.splitlines() if line.startswith('CUDA_PROBE ')] for p in programs],
                  refused=sorted({line for p in (text, *programs) for line in p.splitlines()
                                  if line.startswith(('RK_MISSING ', 'RK_UVM_REFUSED ', 'RK_SHAPE_DENIED ', 'RK_NAME_DENIED ', 'RK_REFUSED_IOCTL '))
                                  or ('admitted=0' in line and line.startswith('RK_RM_'))}),
                  released=text.count('READY_LINUX_GPU openpci_released=1'), halt=text.count('READY_LINUX_GPU lkl_halt=0'),
                  bus_master_off=text.count('bus_master_off=1'), service=[l for l in text.splitlines() if l.startswith('RK_SERVICE')],
                  dma=[l for l in text.splitlines() if l.startswith(('READY_DMA', 'RK_SERVICE_DMA'))])
    passed = (len(codes) == 2 and codes == [0, 0] and all('CUDA_PROBE done=0' in p and 'copy bytes=4194304 wrong=0' in p and
              re.search(r'kernel values=1048576 wrong=0 seed=%d\b' % seed, p) for seed, p in zip((1, 2), programs)))
    if all(len(w) == 1 for w in windows):
        a, b = windows[0][0], windows[1][0]
        result['overlap_ns'] = min(a['end_ns'], b['end_ns']) - max(a['begin_ns'], b['begin_ns'])
        result['gpu_ms'] = [a['gpu_ms'], b['gpu_ms']]
    result['passed'] = bool(passed) and result.get('overlap_ns', 0) > 0
    write_json(work / 'cuda-pair.json', result)
    after = availability(args.query, info['device'])
    for n, steps in enumerate(result['steps']):
        for line in steps:
            if not line.startswith('CUDA_PROBE call='):
                print(n + 1, line)
    for line in result['refused']:
        print('refused', line)
    print('overlap_ns', result.get('overlap_ns'), 'gpu_ms', result.get('gpu_ms'), 'released', result['released'], 'halt', result['halt'],
          'bus_master_off', result['bus_master_off'], 'exit', status, flush=True)
    require(not status and result['passed'] and result['released'] == 1 and result['halt'] == 1 and before != after,
            f'Two CUDA programs did not pass, see {log}')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--work', type=Path, required=True)
    parser.add_argument('--engine-build', type=Path, required=True)
    parser.add_argument('--nv-archive', type=Path, help='pinned NVIDIA open source archive for preparation')
    parser.add_argument('--query', type=Path, help='existing read-only query_openpci_gpus tool')
    parser.add_argument('--dma-results', type=Path, help='results.json for test_multiprocess.py --only dma --sanitize')
    parser.add_argument('--nv-codec-lib', type=Path, help='NVIDIA library folder with libnvcuvid and libnvidia-encode '
                        '(default: the engine build\'s) for the offline NVENC/NVDEC probe')
    parser.add_argument('--nv-codec-headers', type=Path, help=f'{NVCODEC_HEADERS[0]}.tar.gz: the probe also calls NVENC/NVDEC')
    parser.add_argument('--amd-profile', type=Path, help='libvulkan_radeon.so with va/ (libva, libva-drm, the radeonsi VA driver) '
                        'beside it: the offline VA-API probe')
    parser.add_argument('--libva-source', type=Path, help=f'{LIBVA[0]}.tar.gz: the VA probe also runs vaInitialize')
    parser.add_argument('--mesa-source', type=Path, help='source tree of Mesa 26.3.1: --amd-profile\'s RADV also runs on made-up cards')
    parser.add_argument('--repeat', type=int, default=4000, help='kernel launches each CUDA program times with events (--cuda-pair)')
    actions = parser.add_mutually_exclusive_group()
    actions.add_argument('--hardware', action='store_true', help='one foreground-independent real owner session')
    actions.add_argument('--cuda', action='store_true', help='one real owner session with a client that uses CUDA')
    actions.add_argument('--cuda-pair', action='store_true', help='the service with two CUDA programs at the same time')
    actions.add_argument('--check', action='store_true', help='check the offline receipt and live read-only geometry')
    actions.add_argument('--nvcodec', action='store_true', help='one real owner session with a client that encodes (NVENC) and '
                         'decodes (NVDEC) through the SDK libraries; needs --nv-codec-headers and libraries beside the ICD')
    actions.add_argument('--nvcodec-verify', type=Path, metavar='DIR', help='offline: check an nvcodec-N output with the host ffmpeg')
    args = parser.parse_args()
    require(sys.platform == 'darwin' and os.uname().machine == 'arm64' and __debug__, 'Native Apple Silicon only')
    os.umask(0o077)
    work = args.work.resolve()
    require(not work.is_relative_to('/Users'), 'The sandbox denies user data')
    args.engine_build = args.engine_build.resolve(strict=True)
    if args.amd_profile:
        args.amd_profile = args.amd_profile.resolve(strict=True)
    if args.mesa_source:
        args.mesa_source = args.mesa_source.resolve(strict=True)
        if not args.amd_profile:
            parser.error('--mesa-source needs --amd-profile')
    args.sdk = args.engine_build / 'vulkan'
    args.qt = None
    if args.nvcodec_verify:
        verify_nvcodec(args.nvcodec_verify.resolve(strict=True))
        return
    if not (args.hardware or args.check or args.cuda or args.cuda_pair or args.nvcodec):
        if not args.nv_archive:
            parser.error('Preparation needs --nv-archive')
        work.mkdir(mode=0o700)
        prepare(work, args)
        return
    require(work.stat().st_uid == os.geteuid() and not work.stat().st_mode & 0o077,
            'Use the private output of the preparation command')
    if not args.query or not args.dma_results:
        parser.error('Readiness checks need --query and --dma-results')
    args.query = args.query.resolve(strict=True)
    if args.check:
        _, info = geometry()
        validate_dma(args.dma_results, info)
        availability(args.query, info['device'])
        require(check(work, inputs(work, args.engine_build), args.engine_build) ==
                json.loads((work / 'receipt.json').read_text()), 'Incorrect receipt')
        print('ok geometry, availability, preflight and DMA suite', info)
        return
    (run_cuda_pair if args.cuda_pair else run_cuda if args.cuda else run_nvcodec if args.nvcodec else run_device)(work, args)


if __name__ == '__main__':
    main()
