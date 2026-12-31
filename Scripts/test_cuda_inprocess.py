#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""CUDA managed memory (cuMemAllocManaged) in the in-process path.

In process, one macOS program holds everything: it loads ReadyGPU.dylib (Engine/Backend/build.py, the
library ReadyEngine loads), which claims the card through OpenPCI, starts the Linux kernel (LKL) with
nvidia.ko and nvidia-uvm.ko, and loads libcuda beside the NVIDIA Vulkan driver with Ready's ELF loader.
The program then calls libcuda through ready_linux_cuda_symbol_v1. CPU faults on Linux pages are
resolved by the backend (ready_linux_gpu_user_fault_v1, LKL_SYSCALL_USER_FAULT). A client of a separate
owner is refused managed memory (Docs/SHARED_LKL.md, "Memoria gestita"); this run asks whether the
in-process path serves it. The probe is Engine/Backend/tests/cuda_managed_probe.c.

Offline, no card (the default with --offline): builds ReadyGPU.dylib from this tree against the engine
build, builds the probe as a program of the in-process kind (macOS 11 platform version, 8 GiB page zero,
x86-64 layout emulation, like ReadyGPUOwner and ReadyEngine) and signs it with the OpenPCI user-client
rights (SharedLKL/build.py OWNER_RIGHTS). Then, with IOKit and /Users denied by the sandbox: signatures,
entitlements, Mach-O layout, the backend's exports, libcuda's exports for every call of the probe, the
probe's own checks (--selftest), the backend loaded with nothing claimed (--preflight), and a --run
without the card's environment, which must stop before any claim. WORK must be new and outside /Users.

    python3 -B Scripts/test_cuda_inprocess.py --offline --work NEW_DIR --engine-build ENGINE_BUILD \\
        [--nvidia-lib DIR]   # default ENGINE_BUILD/nvidia/lib (libEGL_nvidia, libcuda, ptxjitcompiler)
        [--sim]              # also start the backend on OpenPCI's simulated TU102 (no hardware, IOKit denied)

Card run, for the lead only (announced to the user first; never by an agent). Ready closed, no other
owner. It checks the endpoint before (open=0 quarantined=0) and after (a new generation), starts the
probe in its own session with no timeout and never kills it, then reports every step. The probe
releases the card itself (openpci_released=1, lkl_halt=0); on a stuck CUDA step its watchdog releases
the crash way and exits 75. If the release were uncertain the probe would stay alive holding the
backing (as ReadyGPUOwner does): do not kill it, look at the log.

    python3 -B Scripts/test_cuda_inprocess.py --hardware --work WORK --engine-build ENGINE_BUILD \\
        --query QUERY_OPENPCI_GPUS --dma-results DMA_RESULTS_JSON
        [--step-seconds 120]   # the probe's watchdog per CUDA phase

WORK is the directory of the --offline run (its receipt must still match). It writes
WORK/private-managed-N.log and WORK/managed-N.json.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import plistlib
import re
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
ENGINE = ROOT / 'Engine'
BACKEND = ENGINE / 'Backend'
PROBE = BACKEND / 'tests/cuda_managed_probe.c'
sys.path.insert(0, str(BACKEND / 'SharedLKL'))
import build as shared  # noqa: E402  (OWNER_RIGHTS, the owner's link layout)

NV = json.loads((ENGINE / 'NVIDIA/source.json').read_text())
VERSION = NV['driver']['file'].removeprefix('NVIDIA-Linux-aarch64-').removesuffix('.run')
POLICY = '(version 1) (allow default) (deny network-outbound (remote ip)) (deny network-inbound (local ip))'
CPU_POLICY = POLICY + ' (deny iokit-open) (deny file-read* file-write* (subpath "/Users"))'
CFLAGS = ['-arch', 'arm64', '-std=gnu11', '-O2', '-g', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter']
LAYOUT = shared.LAYOUT  # -segalign 0x4000, page zero 0x200000000, x86-64 layout emulation, macOS 11.0, no fixup chains
EXPORTS = ('ready_direct_vulkan_acquire_backend_v1', 'ready_linux_cuda_symbol_v1', 'ready_linux_gpu_dma_status_v1',
           'ready_linux_gpu_emergency_release_v1', 'ready_linux_gpu_user_fault_v1')
OPCI_E_NOT_CLAIMED = -8
MIB = 1048576


def require(condition, reason):
    if not condition:
        raise SystemExit(f'FAIL {reason}')


def run(command, *, env=None, timeout=1800, check=True, cwd=None):
    return subprocess.run([str(c) for c in command], env=env, cwd=cwd, timeout=timeout, text=True, capture_output=True,
                          errors='replace', check=check)


def sandboxed(command, work, env=None, timeout=300):
    base = dict(PATH='/usr/bin:/bin', HOME=str(work), TMPDIR=str(work) + '/')
    base.update(env or {})
    return run(['/usr/bin/sandbox-exec', '-p', CPU_POLICY, *command], env=base, timeout=timeout, check=False, cwd=work)


def digest(path):
    with Path(path).open('rb') as binary:
        return hashlib.file_digest(binary, 'sha256').hexdigest()


def write_json(path, value):
    pending = path.with_suffix('.tmp')
    pending.write_text(json.dumps(value, indent=2, sort_keys=True) + '\n')
    pending.replace(path)


def inputs(work, out, nvidia_lib):
    """Everything the in-process run reads, by role."""
    return dict(probe=work / 'cuda-managed-probe', backend=work / 'backend/ReadyGPU.dylib',
                module=out / f'nvidia/modules/nvidia-{VERSION}.ko', uvm=out / f'nvidia/modules/nvidia-uvm-{VERSION}.ko',
                firmware=out / 'nvidia/firmware/nvidia' / VERSION, icd=nvidia_lib / f'libEGL_nvidia.so.{VERSION}',
                libcuda=nvidia_lib / f'libcuda.so.{VERSION}', ptxjit=nvidia_lib / f'libnvidia-ptxjitcompiler.so.{VERSION}',
                kernel=out / 'kernel/lkl/liblkl.a')


def environment(work, files, endpoint=None, simulated=None):
    """test_nvidia_lkl.py's positive list with its --cuda overrides, in one process: no modeset or DRM module,
    nvidia-uvm loaded, no profile, the exact endpoint. READY_ELF_UVMTRACE dumps every nvidia-uvm request."""
    env = dict(PATH='/usr/bin:/bin', HOME=str(work), TMPDIR=str(work) + '/',
               READY_LINUX_GPU_VENDOR='nvidia', READY_DMA_DYNAMIC='1', READY_LINUX_GPU_MEM_MB='4096',
               READY_LINUX_GPU_DMA_BUDGET_MB='1024', READY_LINUX_GPU_DMA_WINDOW_MB='128', READY_DMA_BUS_ALIGN_KB='64',
               READY_NVIDIA_KMOD='open', READY_NVIDIA_MODESET_MODULE='none', READY_NVIDIA_DRM_MODULE='none',
               READY_NVIDIA_UVM_MODULE=str(files['uvm']), READY_NVIDIA_MODULE=str(files['module']),
               READY_NVIDIA_PARAMETERS='NVreg_EnableSystemMemoryPools=0', READY_NVIDIA_ICD=str(files['icd']),
               READY_NVIDIA_FIRMWARE_DIR=str(files['firmware']), READY_LINUX_GPU_PROFILE='/dev/null',
               READY_ELF_UVMTRACE='1')
    if endpoint is not None:
        env['READY_LINUX_GPU_PCI_ID'] = str(endpoint)
    if simulated:
        env['READY_OPENPCI_SIM'] = simulated
    return env


def probe_calls():
    """The libcuda entry points the probe resolves (its GET lines)."""
    return sorted(set(re.findall(r'^\s*GET\((cu\w+),', PROBE.read_text(), re.M)))


def check_artifacts(work, files):
    """What can be known without a card. Returns the receipt."""
    for kind in ('probe', 'backend'):
        run(['/usr/bin/codesign', '--verify', '--strict', files[kind]])
    rights = run(['/usr/bin/codesign', '-d', '--entitlements', '-', '--xml', files['probe']]).stdout
    require(plistlib.loads(rights.encode()) == shared.OWNER_RIGHTS,
            'the probe must carry exactly the OpenPCI user-client rights of ReadyGPUOwner')
    print('ok signatures: backend ad hoc, probe with', ', '.join(sorted(shared.OWNER_RIGHTS)), flush=True)
    load = run(['otool', '-l', files['probe']]).stdout
    pagezero = re.search(r'segname __PAGEZERO\s+vmaddr 0x0+\s+vmsize (0x[0-9a-f]+)', load)
    build = re.search(r'cmd LC_BUILD_VERSION.*?platform (\d+)\s+minos ([\d.]+)', load, re.S)
    require(pagezero and int(pagezero.group(1), 16) == 0x200000000, 'the probe needs the 8 GiB page zero of the owner layout')
    require(build and build.group(1) == '1' and build.group(2) == '11.0', 'the probe must link as a macOS 11 program (x18)')
    print(f'ok probe layout: __PAGEZERO {pagezero.group(1)}, macOS minos {build.group(2)}', flush=True)
    exported = run(['nm', '-gU', files['backend']]).stdout
    missing = [name for name in EXPORTS if f' _{name}\n' not in exported]
    require(not missing, f'backend exports missing: {missing}')
    everything = run(['nm', files['backend']]).stdout
    require(all(f' _{name}\n' in everything for name in ('opci_claim', 'ready_linux_gpu_start', 'lkl_start_kernel')),
            'the backend cannot own a card: this is the client library, not the in-process one')
    require('_ready_lkl_control_v1' not in everything, 'the backend was built with --client-headers (an owner of clients)')
    print('ok backend: in-process kind (claims the card, runs LKL, no client protocol), exports', len(EXPORTS), flush=True)
    for kind in ('module', 'uvm', 'icd', 'libcuda', 'ptxjit', 'kernel'):
        require(files[kind].is_file(), f'missing {kind}: {files[kind]}')
    require(files['firmware'].is_dir() and any(files['firmware'].iterdir()), f"no firmware in {files['firmware']}")
    nm = shutil.which('llvm-nm') or run(['xcrun', '-f', 'llvm-nm']).stdout.strip()
    elf = set(re.findall(r'^\S+ T (\w+)$', run([nm, '-D', '--defined-only', files['libcuda']]).stdout, re.M))
    calls = probe_calls()
    absent = [name for name in calls if name not in elf]
    require(len(calls) >= 20 and not absent, f'libcuda {VERSION} does not export {absent}')
    print(f'ok libcuda {VERSION} exports all {len(calls)} calls of the probe', flush=True)
    return dict(version=VERSION, calls=calls, files={k: digest(v) for k, v in files.items() if v.is_file()},
                firmware=sorted(p.name for p in files['firmware'].iterdir()), rights=sorted(shared.OWNER_RIGHTS))


def lines(text, prefix):
    return [line for line in text.splitlines() if line.startswith(prefix)]


def offline_runs(work, files, args):
    """The probe without a card: its own checks, the backend loaded with nothing claimed, a refused --run."""
    result = sandboxed([files['probe'], '--selftest'], work)
    require(result.returncode == 0 and 'CUDA_MANAGED selftest=0' in result.stdout, 'probe self-test:\n' + result.stdout + result.stderr)
    print('ok probe self-test: expected values, host view of a range, three kernels', flush=True)
    result = sandboxed([files['probe'], '--preflight', files['backend']], work, environment(work, files))
    (work / 'preflight.log').write_text(result.stdout + result.stderr)
    require(result.returncode == 0 and f'CUDA_MANAGED preflight claim_state={OPCI_E_NOT_CLAIMED} not_claimed=1' in result.stdout,
            f'backend preflight failed (exit {result.returncode}), see {work / "preflight.log"}')
    print('ok backend loaded by the probe, every symbol found, nothing claimed', flush=True)
    bare = environment(work, files)
    result = sandboxed([files['probe'], '--run', files['backend']], work, bare)  # no READY_LINUX_GPU_PCI_ID
    require(result.returncode == 68 and 'CUDA_MANAGED environment=incomplete' in result.stdout and 'acquire=' not in result.stdout,
            'a --run without the exact endpoint must stop before any claim:\n' + result.stdout)
    print('ok --run without the exact endpoint stops before any claim (68)', flush=True)
    if not args.sim:
        return dict(sim=None)
    # OpenPCI's simulated TU102: anonymous BARs, no interrupt, no hardware enumerated; IOKit denied anyway.
    log = work / 'sim.log'
    try:
        result = sandboxed([files['probe'], '--run', files['backend']], work,
                           dict(environment(work, files, simulated='tu102'), CUDA_MANAGED_STEP_S='60'), timeout=900)
        text, code = result.stdout + result.stderr, result.returncode
    except subprocess.TimeoutExpired as expired:  # a simulation only: nothing real is owned
        text, code = (expired.stdout or '') + (expired.stderr or ''), 'timeout'
        text = text.decode(errors='replace') if isinstance(text, bytes) else text
    log.write_text(text)
    # The simulated card has no silicon: nvidia.ko stops at its probe (-19) and acquire fails. What counts is the
    # lifecycle around it: claimed once, Linux halted, released, and the simulated driver sees no quarantine.
    ending = [line for line in text.splitlines() if line.startswith('READY_OPENPCI_SIM exit ')]
    sim = dict(exit=code, steps=lines(text, 'CUDA_MANAGED'), acquired='CUDA_MANAGED acquire=0 ' in text,
               claimed=text.count('READY_LINUX_GPU openpci_claimed=1'), released=text.count('READY_LINUX_GPU openpci_released=1'),
               halt=text.count('READY_LINUX_GPU lkl_halt=0'), modules=lines(text, 'READY_LINUX_GPU module='), ending=ending)
    for line in sim['steps'] + sim['modules'] + ending:
        print('  sim', line, flush=True)
    require(code != 'timeout' and 'CUDA_MANAGED done=' in text and len(ending) == 1 and ' claimed=0 ' in ending[0] + ' '
            and ' quarantined=0 ' in ending[0] + ' ' and sim['claimed'] == sim['released'] == 1,
            f'the simulated run did not end by itself with the card free, see {log}')
    print(f"ok simulated TU102: exit {code}, acquired {int(sim['acquired'])}, claimed {sim['claimed']}, released {sim['released']}, "
          f"lkl_halt=0 x{sim['halt']}, simulated driver: claimed=0 quarantined=0", flush=True)
    return dict(sim=sim)


def offline(args):
    work, out = args.work, args.engine_build
    work.mkdir(mode=0o700)
    files = inputs(work, out, args.nvidia_lib)
    env = dict(os.environ, TMPDIR=str(work) + '/')
    # ReadyGPU.dylib exactly as Scripts/build_engine.py builds it (no --client-headers, no --display-library).
    built = run(['nice', sys.executable, '-B', BACKEND / 'build.py', '--kernel', out / 'kernel', '--nvidia-glue', out / 'nvidia/glue',
                 '--nvidia-source', out / 'nvidia/source', '--vulkan', out / 'vulkan', '--app-sources', ENGINE / 'Host',
                 '--output', work / 'backend'], env=env, check=False)
    (work / 'build-backend.log').write_text(built.stdout + built.stderr)
    require(built.returncode == 0, f'backend build failed, see {work / "build-backend.log"}')
    shutil.rmtree(work / 'backend/obj')
    run(['/usr/bin/codesign', '--force', '--sign', '-', '--timestamp=none', files['backend']])
    print('ok built ReadyGPU.dylib from this tree against', out, flush=True)
    run(['nice', 'clang', *CFLAGS, f'-I{BACKEND / "src"}', '-isystem', out / 'vulkan/include', f'-I{ENGINE / "Host/DirectVulkan"}',
         *LAYOUT, PROBE, '-o', files['probe']], env=env)
    rights = work / 'probe.entitlements'
    rights.write_bytes(plistlib.dumps(shared.OWNER_RIGHTS))
    run(['/usr/bin/codesign', '--force', '--sign', '-', '--timestamp=none', '--entitlements', rights, files['probe']])
    print('ok built and signed cuda-managed-probe', flush=True)
    receipt = check_artifacts(work, files)
    receipt['nvidia_lib'] = str(args.nvidia_lib)
    results = offline_runs(work, files, args)
    write_json(work / 'receipt.json', receipt)
    write_json(work / 'offline.json', dict(schema=1, receipt=receipt, **results))
    print('ok offline: no card claimed, IOKit denied for every run of the probe', flush=True)
    print('  probe   sha256', receipt['files']['probe'], flush=True)
    print('  backend sha256', receipt['files']['backend'], flush=True)


# --- card run (lead only) -------------------------------------------------------------------------------------
FAULTS = ('READY_LINUX_GPU user_fault_', 'lkl: user fault', 'READY_LINUX_GPU crash', 'READY_LINUX_GPU exit_release',
          'READY_LINUX_GPU termination', 'READY_LINUX_GPU unload_failed', 'ELF_ABORT', 'READY_LINUX_GPU_FAIL')


def next_slot(work):
    n = 1
    while (work / f'private-managed-{n}.log').exists():
        n += 1
    return n


# nvidia-uvm requests (kernel-open/nvidia-uvm/uvm_ioctl.h) that matter here; the rest print as numbers.
UVM_NAMES = {0x1b: 'REGISTER_CHANNEL', 0x19: 'REGISTER_GPU_VASPACE', 0x21: 'MAP_EXTERNAL_ALLOCATION', 0x22: 'FREE',
             0x23: 'MEM_MAP', 0x25: 'REGISTER_GPU', 0x27: 'PAGEABLE_MEM_ACCESS', 0x2a: 'SET_PREFERRED_LOCATION',
             0x2b: 'UNSET_PREFERRED_LOCATION', 0x2c: 'ENABLE_READ_DUPLICATION', 0x2d: 'DISABLE_READ_DUPLICATION',
             0x2e: 'SET_ACCESSED_BY', 0x2f: 'UNSET_ACCESSED_BY', 0x33: 'MIGRATE', 0x44: 'ALLOC_SEMAPHORE_POOL',
             0x47: 'POPULATE_PAGEABLE', 0x48: 'VALIDATE_VA_RANGE', 0x49: 'CREATE_EXTERNAL_RANGE', 0x4b: 'MM_INITIALIZE',
             0x50: 'DISCARD', 0x51: 'QUERY_RESIDENCY', 0x30000001: 'INITIALIZE'}


def summarize(text):
    """Typed facts of the log; the raw log stays in the private directory."""
    steps = lines(text, 'CUDA_MANAGED ')
    uvm_requests = {}
    for line in lines(text, 'NVML_ELF_UVM '):
        found = re.search(r'request=(0x[0-9a-f]+) words=([0-9a-f]+)', line)
        if found:
            key = UVM_NAMES.get(int(found.group(1), 16), found.group(1))
            uvm_requests[key] = uvm_requests.get(key, 0) + 1
    uvm_mmaps = []  # fixed mappings of a Linux file (MAP_FIXED, not anonymous): UVM's, for managed memory
    for line in lines(text, 'ELF_MMAP64 '):
        found = re.search(r' flags=0x([0-9a-f]+) fd=(-?\d+) ', line)
        if found and 'route=lkl' in line and int(found.group(1), 16) & 0x30 == 0x10 and int(found.group(2)) >= 0:
            uvm_mmaps.append(line)
    return dict(steps=steps, faults=[line for line in text.splitlines() if line.startswith(FAULTS)][:200],
                uvm_requests=uvm_requests, uvm_fixed_mmaps=uvm_mmaps[:50],
                uvm_kernel=[line for line in text.splitlines() if 'nvidia-uvm' in line or 'UVM:' in line][:100],
                released=text.count('READY_LINUX_GPU openpci_released=1'), halt=text.count('READY_LINUX_GPU lkl_halt=0'),
                backend_released=text.count('READY_NVIDIA_BACKEND released=0'),
                passed='CUDA_MANAGED done=0' in text, timeout=bool(lines(text, 'CUDA_MANAGED timeout')))


def hardware(args):
    sys.path.insert(0, str(ROOT / 'Scripts'))
    import test_nvidia_lkl as nv
    work, out = args.work, args.engine_build
    receipt = json.loads((work / 'receipt.json').read_text())
    files = inputs(work, out, Path(receipt['nvidia_lib']))
    require(check_artifacts(work, files)['files'] == receipt['files'], 'the artifacts changed since --offline: run it again')
    endpoint, info = nv.geometry()
    require(info['device'] and info['vendor'] == 0x10de, 'no NVIDIA endpoint')
    nv.validate_dma(args.dma_results, info)
    before = nv.availability(args.query, info['device'])  # open=0 quarantined=0, a generation
    n = next_slot(work)
    log = work / f'private-managed-{n}.log'
    command = ['/usr/bin/sandbox-exec', '-p', nv.NO_NETWORK, files['probe'], '--run', files['backend']]
    require(10 <= args.step_seconds <= 600, '--step-seconds between 10 and 600')
    print(f"managed start 10de:{info['device']:04x} endpoint {endpoint} generation {before} log {log}", flush=True)
    with log.open('xb') as f:  # one-shot log; no retry, no timeout, no kill: the probe releases the card itself
        env = dict(environment(work, files, endpoint), CUDA_MANAGED_STEP_S=str(args.step_seconds))
        status = subprocess.Popen([str(c) for c in command], cwd=work, env=env,
                                  stdin=subprocess.DEVNULL, stdout=f, stderr=subprocess.STDOUT, start_new_session=True).wait()
    text = log.read_text(errors='replace')
    after = nv.availability(args.query, info['device'])
    result = dict(schema=1, gpu=info, exit=status, generation_before=before, generation_after=after, **summarize(text))
    write_json(work / f'managed-{n}.json', result)
    for line in result['steps']:
        print(line)
    for line in result['faults'][:40]:
        print('fault', line)
    print('uvm requests', ' '.join(f'{k}x{v}' for k, v in sorted(result['uvm_requests'].items())))
    print(f"exit {status} released {result['released']} halt {result['halt']} generation changed {before != after} "
          f"passed {result['passed']} timeout {result['timeout']}", flush=True)
    require(result['released'] == 1 and before != after, f'owner lifecycle incomplete, see {log}')
    require(result['passed'] and not status and result['halt'] == 1, f'managed memory did not pass in process, see {log}')
    print('ok CUDA managed memory in process on the card', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument('--offline', action='store_true', help='build, sign and check without a card')
    mode.add_argument('--hardware', action='store_true', help='the card run (lead only, announced, in the background)')
    parser.add_argument('--work', type=Path, required=True)
    parser.add_argument('--engine-build', type=Path, required=True, help='kernel, nvidia (modules incl. nvidia-uvm), vulkan')
    parser.add_argument('--nvidia-lib', type=Path, help='NVIDIA user-space libraries (default ENGINE_BUILD/nvidia/lib)')
    parser.add_argument('--sim', action='store_true', help='offline: also run on the simulated TU102 of OpenPCI')
    parser.add_argument('--query', type=Path, help='read-only query_openpci_gpus tool (--hardware)')
    parser.add_argument('--dma-results', type=Path, help='results.json of test_multiprocess.py --only dma --sanitize (--hardware)')
    parser.add_argument('--step-seconds', type=int, default=120, help='watchdog of each CUDA phase in the probe (--hardware)')
    args = parser.parse_args()
    require(sys.platform == 'darwin' and os.uname().machine == 'arm64', 'native Apple Silicon only')
    os.umask(0o077)
    args.work = args.work.resolve()
    require(not args.work.is_relative_to('/Users'), 'the sandbox denies /Users: use a directory outside it')
    args.engine_build = args.engine_build.resolve(strict=True)
    args.nvidia_lib = (args.nvidia_lib or args.engine_build / 'nvidia/lib').resolve(strict=True)
    if args.offline:
        require(not args.work.exists(), 'WORK must be new')
        offline(args)
        return
    if not args.query or not args.dma_results:
        parser.error('--hardware needs --query and --dma-results')
    require(args.work.stat().st_uid == os.geteuid() and not args.work.stat().st_mode & 0o077, 'WORK must be the private --offline output')
    args.query = args.query.resolve(strict=True)
    args.dma_results = args.dma_results.resolve(strict=True)
    hardware(args)


if __name__ == '__main__':
    main()
