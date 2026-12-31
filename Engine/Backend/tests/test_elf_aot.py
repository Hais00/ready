#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""The Linux drivers translated ahead of time, in a program like a game: hardened runtime, the two entitlements a game
has, the present macOS ABI, no executable memory of its own. No card and no service. The same work is done by the
ordinary loader in a program with the macOS 11 ABI, and the results must be equal.

  1. the loader's own pieces on a small library (elf_aot_fixture.c)
  2. each driver given: translated, verified, checked by codesign; LLVM finds no x18, TPIDR_EL0 or CTR_EL0 in any of its
     code, and sites_llvm.cpp proves each changed instruction with LLVM alone; loaded, its constructors run; time and memory
  3. with --client: ReadyModernGPUClient.dylib loads there, names its interface and refuses without a service
  4. the work of elf_aot_work.inc on a made-up Vega with the real RADV: pipelines of every stage (elf_aot_stages.glsl, and
     the lists of --jobs) and command buffers, from several threads, which a signal interrupts every 50 us and other busy
     threads take from their cores. Machine code and command words must be the same byte for byte as in the ordinary
     program; one thread alone, on a card of the next generation, must also get the same listings from the compiler. The
     ordinary program works undisturbed: its read-write locks are Darwin's, where an interrupted waiter sleeps for ever
  5. with --client and --made-up-card: the client library admitted by an owner, with the real NVIDIA driver, on the card of
     nv_uvm_sim.h (elf_aot_client.c), and the same work. The driver must ask RM the same things as in the ordinary client.
     It writes times into its binaries: words that change from one time to the next in the ordinary client are not
     compared. It has a JIT for the routines that write command words, which gets no memory here: its command words are
     compared with those of an ordinary client that refuses it too
  6. with --stress SECONDS: 4 and 5 again and again for so long, 8 threads, with more busy threads than the Mac has cores
  7. with --speed ROUNDS: 4 and 5 without interruptions, in both ways in turn

No program here may ask for executable memory: elf_aot_trace.c, in every one of them, counts who does.

usage: test_elf_aot.py --engine-build DIR --tool ready-elf-aot --output DIR [--nv-archive FILE] [--identity NAME]
         --mesa-source TREE [--amd libvulkan_radeon.so] [--nvidia DIR with the driver's libraries]
         [--client ReadyModernGPUClient.dylib [--made-up-card]] [--jobs FILE --shaders DIR] [--part N] [--threads N]
         [--stress SECONDS] [--speed ROUNDS] [--llvm DIR] [--lld FILE] [--glslang FILE] [--zstd libzstd.dylib]
"""
import argparse, array, ctypes, json, os, plistlib, re, runpy, shutil, statistics, struct, subprocess, sys, tempfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

TESTS = Path(__file__).resolve().parent
SHARED = TESTS.parent / 'SharedLKL'
PROOF = TESTS.parents[1] / 'NativeGames/aot/tests/tools/sites_llvm.sh'
RIGHTS = {'com.apple.security.cs.allow-dyld-environment-variables': True, 'com.apple.security.cs.disable-library-validation': True}
# What Ready installs for this route. Ray tracing, CUDA, the codecs and NVML are left out: a library that is not in the
# manifest counts as not installed.
NVIDIA = ('libEGL_nvidia', 'libnvidia-eglcore', 'libnvidia-gpucomp', 'libnvidia-glsi', 'libnvidia-glvkspirv', 'libnvidia-rmapi-tegra')
STAGES = {'vert': 'VERTEX', 'tesc': 'CONTROL', 'tese': 'EVALUATION', 'geom': 'GEOMETRY', 'frag': 'FRAGMENT', 'comp': 'COMPUTE', 'task': 'TASK', 'mesh': 'MESH',
          'rgen': 'RAYGEN', 'rmiss': 'MISS', 'rchit': 'CLOSEST', 'rahit': 'ANYHIT', 'rint': 'INTERSECTION', 'rcall': 'CALLABLE'}
# In the probe radv_offline.c and the probe itself take the place of the client's connection.
REPLACED = {'lab_icd.c', 'ClientBackend.c', 'Peer.c', 'DriverClient.c', 'RangeGrant.c', 'ScanoutPort.c', 'nvml_elf_probe.c'}


def run(*command, env=None, limit=600, check=True):
    done = subprocess.run([str(c) for c in command], capture_output=True, text=True, errors='replace', timeout=limit,
                          env={**os.environ, **(env or {})})
    if check and done.returncode:
        raise SystemExit(f'{Path(str(command[0])).name}: {done.returncode}\n{(done.stdout + done.stderr)[-4000:]}')
    return done


def probe(args, build, uapi, aot):
    """elf-aot-probe with the client's own flags and loader sources."""
    flags = [str(a) for a in build['client_arguments'](args.engine_build, uapi, aot)
             if not (isinstance(a, Path) and a.name in REPLACED) and a != '-dynamiclib' and '-install_name' not in str(a)]
    if aot:
        flags = ['-mmacosx-version-min=15.5' if f.startswith('-mmacosx-version-min') else f for f in flags]
    mesa = [f'-I{args.mesa_source / d}' for d in ('src/amd', 'src/amd/common', 'src', 'include')]
    product = args.output / ('probe-aot' if aot else 'probe-legacy')
    run('clang', '-arch', 'arm64', *flags, '-w', f'-I{TESTS}', *mesa, TESTS / 'elf_aot_probe.c', TESTS / 'elf_aot_radv.c', args.output / 'cards.o',
        args.output / 'trace.dylib', '-o', product)
    if aot:
        sign_like_a_game(args, product)
    return product


def sign_like_a_game(args, product):
    rights = args.output / 'rights.plist'
    rights.write_bytes(plistlib.dumps(RIGHTS))
    run('/usr/bin/codesign', '--force', '--sign', args.identity, '--timestamp=none', '--options', 'runtime', '--entitlements', rights, product, limit=60)


def tracer(args):
    """elf_aot_trace.c, linked into every program: libraries named at launch may replace functions."""
    product = args.output / 'trace.dylib'
    run('clang', '-arch', 'arm64', '-O1', '-Wall', '-Wextra', '-dynamiclib', '-mmacosx-version-min=11.0', f'-Wl,-install_name,{product}', TESTS / 'elf_aot_trace.c', '-o', product)


def stage_jobs(args):
    """Pipelines of every stage there is, in the form of elf_aot_work.inc."""
    folder = args.output / 'stages'
    folder.mkdir(exist_ok=True)
    for stage, name in STAGES.items():
        run(args.glslang, '-V', '--target-env', 'vulkan1.3', '-S', stage, f'-D{name}', '-o', folder / f'{stage}.spv', TESTS / 'elf_aot_stages.glsl')
    sets, vertices = '0:0:6:1,0:1:7:1,0:2:1:1', '0:f3,1:f3,2:f2'
    listed = lambda *stages: ','.join(f'{stage}={folder}/{stage}.spv' for stage in stages)
    jobs = [f'S draw-{name} {listed(*stages)} - {sets} f4 {vertices}' for name, stages in (
        ('vertex', ('vert',)), ('fragment', ('vert', 'frag')), ('tessellation', ('vert', 'tesc', 'tese', 'frag')), ('geometry', ('vert', 'geom', 'frag')),
        ('all', ('vert', 'tesc', 'tese', 'geom', 'frag')))]
    jobs += [f'S mesh {listed("task", "mesh", "frag")} - {sets} f4 -', f'C compute-0 {folder}/comp.spv - {sets} - -']
    rays = [f'R rays-{name} {listed("rgen", "rmiss", "rchit", hit, "rcall")} - {sets},0:3:1000150000:1 - -' for name, hit in (('triangles', 'rahit'), ('procedural', 'rint'))]
    return jobs, rays


def given_jobs(args):
    if not args.jobs:
        return []
    return [re.sub(r'(?<= )(?=\S+\.spv)', f'{args.shaders}/', line) for line in args.jobs.read_text().splitlines()]


def executable_segments(elf):
    """(file offset, address, size) of the executable PT_LOADs, and the first page of the first PT_LOAD."""
    table, = struct.unpack_from('<Q', elf, 32)
    count, = struct.unpack_from('<H', elf, 56)
    loads = [struct.unpack_from('<IIQQQQQQ', elf, table + i * 56) for i in range(count)]
    loads = [p for p in loads if p[0] == 1 and p[6]]
    return [(p[2], p[3], p[5]) for p in loads if p[1] & 1], loads[0][3] & ~0x3fff


def left_over(args, line):
    """What LLVM's disassembler finds in the code of a dylib: the ELF's executable sections, with the dylib's bytes in
    their place, and the sequences. A driver's read-only data can be in the same segment: they are no code."""
    _, elf, dylib = line.split('\t')
    about = json.loads(run(args.tool, 'inspect', dylib).stdout)
    old, new = bytearray(Path(elf).read_bytes()), Path(dylib).read_bytes()
    code, first = executable_segments(old)
    base = next(s['address'] for s in about['segments'] if s['name'] == '__ELF0') - first
    for offset, address, size in code:
        s = next(s for s in about['segments'] if s['address'] <= base + address < s['address'] + s['size'])
        at = base + address - s['address'] + s['offset']
        old[offset:offset + size] = new[at:at + size]
    start = base - about['image_base'] + about['sequences'] # __TEXT is at offset 0 and address 0
    with tempfile.TemporaryDirectory(dir=args.output) as work:
        whole, moved, wrapped = (Path(work) / name for name in ('whole.so', 'moved.bin', 'moved.o'))
        whole.write_bytes(old)
        moved.write_bytes(new[start:start + about['sequences_size']])
        files = [whole]
        if about['sequences_size']:
            run(args.llvm / 'llvm-objcopy', '-I', 'binary', '-O', 'elf64-littleaarch64', '--rename-section', '.data=.text,alloc,load,code,readonly', moved, wrapped)
            files.append(wrapped)
        found, words = [], 0
        for file in files:
            sizes = run(args.llvm / 'llvm-readelf', '-SW', file).stdout
            words += sum(int(m[1], 16) for m in re.finditer(r'PROGBITS\s+\S+\s+\S+\s+(\S+)\s+\S+\s+AX', sizes)) // 4
            with subprocess.Popen([args.llvm / 'llvm-objdump', '-d', '--no-show-raw-insn', file], stdout=subprocess.PIPE) as listing:
                hits = subprocess.run(['/usr/bin/grep', '-iE', r'[[:space:],\[{][wx]18([^0-9a-z]|$)|TPIDR_EL0|CTR_EL0'], stdin=listing.stdout, capture_output=True,
                                      text=True, env={'LC_ALL': 'C'}).stdout
            if listing.returncode:
                raise SystemExit(f'llvm-objdump: {listing.returncode}')
            found += hits.splitlines()
    return Path(elf).name, words, [hit.split(':')[0].strip() for hit in found]


class MadeUpCard:
    """nv_uvm_test.c as the owner of a made-up card, and its clients: `aot`, `legacy` and `nocode`, which is the ordinary
    one without executable memory for the driver."""
    def __init__(self, args, build, uapi, manifest, modern_icd, legacy_icd):
        sys.path.insert(0, str(TESTS.parents[2] / 'Scripts'))
        import test_multiprocess
        out, self.args, self.place = args.engine_build, args, args.output / 'made-up-card'
        self.place.mkdir(exist_ok=True)
        suite = test_multiprocess.Suite(self.place, argparse.Namespace(sdk=out / 'vulkan', qt=None, engine_build=out))
        suite.compile('shared-owner', [*suite.kernel_link(), *build['control_flags'](out, uapi, self.place), '-Wno-unused-function', TESTS / 'nv_uvm_test.c',
                                       *(SHARED / f'{n}.c' for n in ('RangeGrant', 'Window', 'Scanout', 'Pages'))])
        include = ['-std=gnu11', '-O1', '-w', '-I', out / 'vulkan/include', '-I', TESTS.parents[1] / 'Host/DirectVulkan', TESTS / 'elf_aot_client.c', args.output / 'trace.dylib']
        run('clang', '-arch', 'arm64', *include, '-mmacosx-version-min=15.5', '-o', self.place / 'client-aot')
        run('clang', '-arch', 'arm64', *include, *build['SDK11'], '-DLEGACY_X18', '-o', self.place / 'client-legacy')
        sign_like_a_game(args, self.place / 'client-aot')
        for name, more in (('legacy', []), ('nocode', ['-DREADY_ELF_NO_CODE'])):
            run('clang', '-arch', 'arm64', *build['client_arguments'](out, uapi), *more, '-w', '-o', self.place / f'ReadyGPUClient-{name}.dylib')
        (self.place / 'elf-aot-manifest.txt').write_bytes(Path(manifest).read_bytes())
        self.clients = {'aot': ('./client-aot', args.client, modern_icd), 'legacy': ('./client-legacy', self.place / 'ReadyGPUClient-legacy.dylib', legacy_icd),
                        'nocode': ('./client-legacy', self.place / 'ReadyGPUClient-nocode.dylib', legacy_icd)}

    def work(self, name, kind, jobs, threads, seconds=0, streams=False, quiet=False):
        """Returns the log, the list of results and the directory with the binaries. Only `aot` can stand signals."""
        binaries, result = self.args.output / f'{name}-{kind}', self.args.output / f'{name}-{kind}.txt'
        shutil.rmtree(binaries, ignore_errors=True)
        binaries.mkdir()
        lines = (jobs, '/', threads, result, seconds, binaries, STORM if kind == 'aot' and not quiet else 0)
        (self.place / 'elf-aot-client.txt').write_text(''.join(f'{line}\n' for line in lines))
        env = dict(PATH='/usr/bin:/bin', HOME=str(self.place), TMPDIR=f'{self.place}/', SIM_CHIP='tu102', NVCODEC_PROBE_OUTPUT=str(self.place))
        if streams:
            env['SIM_STREAMS'] = '1'
        done = subprocess.run([self.place / 'shared-owner', *self.clients[kind]], cwd=self.place, capture_output=True, text=True, errors='replace', timeout=300 + seconds, env=env)
        text = done.stdout + '\n' + done.stderr
        (self.args.output / f'{name}-{kind}.log').write_text(text)
        for stream in self.place.glob('stream-*.bin'):
            stream.replace(binaries / stream.name)
        return text, result.read_text().splitlines() if result.exists() else [], binaries


STORM = 50 # us between two signals to a thread
TIMES = 0x3a1c # the argument of the driver's macro that notes a time on each command buffer


def same_streams(a, b):
    """Every method the card did, channel by channel. Returns how many, and what differs beside the times."""
    count, wrong = 0, []
    names = sorted({p.name for folder in (a, b) for p in folder.glob('stream-*.bin')})
    for name in names:
        x, y = (array.array('I', (folder / name).read_bytes() if (folder / name).exists() else b'') for folder in (a, b))
        count += len(x) // 2
        if len(x) != len(y):
            wrong.append(f'{name}: {len(x) // 2} and {len(y) // 2} methods')
        elif x != y:
            wrong += [f'{name}: word {i}' for i, (p, q) in enumerate(zip(x, y)) if p != q and not (i % 2 and x[i - 1] == y[i - 1] == TIMES)][:3]
    return count, wrong


class Binaries:
    """The driver's pipeline cache: Vulkan's header, the number of entries, then each with a name, a size and a frame of
    zstd. After some hundred pipelines it makes a dictionary for them, which is then an entry too."""
    HEADER, ENTRY, DICTIONARY = 32, 60, bytes.fromhex('37a430ec')

    def __init__(self, library):
        self.zstd = ctypes.CDLL(str(library))
        self.zstd.ZSTD_createDCtx.restype = ctypes.c_void_p
        self.zstd.ZSTD_decompress_usingDict.restype = ctypes.c_ulonglong
        self.context = ctypes.c_void_p(self.zstd.ZSTD_createDCtx())

    def parts(self, path):
        data, at, entries, whole = path.read_bytes(), self.HEADER + 4, [], ctypes.c_size_t
        for _ in range(int.from_bytes(data[self.HEADER:at], 'little')):
            size = int.from_bytes(data[at + 16:at + 20], 'little')
            entries.append(data[at + self.ENTRY:at + self.ENTRY + size])
            at += self.ENTRY + size
        if at != len(data):
            raise SystemExit(f'{path}: {at} bytes of entries in {len(data)}')
        dictionary = next((entry for entry in entries if entry.startswith(self.DICTIONARY)), b'')
        out = []
        for entry in entries:
            if entry.startswith(self.DICTIONARY):
                continue
            room, frame = int.from_bytes(entry[:4], 'little'), entry[4:]
            target = ctypes.create_string_buffer(room)
            if self.zstd.ZSTD_decompress_usingDict(self.context, target, whole(room), frame, whole(len(frame)), dictionary, whole(len(dictionary))) != room:
                raise SystemExit(f'{path}: an entry that cannot be read')
            out.append(array.array('I', target.raw[:room & ~3]))
        return out

    def compare(self, legacy, aot, jobs):
        """Every time of every job against the first of the ordinary client. Its other times, and other processes of it
        for the shaders that one compiles only once, say which words are no code."""
        compared, volatile_words, words, wrong = 0, 0, 0, []
        for job in jobs:
            first, *more = [self.parts(p) for folder in legacy for p in sorted(folder.glob(f'{job}.*'), key=lambda p: int(p.suffix[1:]))]
            shape = [len(part) for part in first]
            volatile = {(n, i) for other in more for n, (p, q) in enumerate(zip(first, other)) if p != q for i, (x, y) in enumerate(zip(p, q)) if x != y}
            volatile |= {(n, i ^ 1) for n, i in volatile} # they are 64 bits long
            words += sum(shape)
            volatile_words += len(volatile)
            for path in aot.glob(f'{job}.*'):
                new = self.parts(path)
                compared += 1
                if not shape or [len(part) for part in new] != shape:
                    wrong.append(f'{path.name}: other sizes')
                    continue
                bad = [(n, i) for n, (p, q) in enumerate(zip(first, new)) if p != q for i, (x, y) in enumerate(zip(p, q)) if x != y and (n, i) not in volatile]
                if bad:
                    wrong.append(f'{path.name}: {len(bad)} words, first {bad[0]}')
        return {'pipelines': len(jobs), 'binaries_compared': compared, 'words_each_time': words, 'words_that_change_by_themselves': volatile_words}, wrong


def fields(line):
    return {k: int(v) if re.fullmatch(r'-?\d+', v) else float(v) if re.fullmatch(r'\d+\.\d+', v) else v for k, v in re.findall(r'(\w+)=(\S+)', line)}


def icd_of(folder):
    return next(folder.glob('libEGL_nvidia.so.*.*'))


def summary(text):
    """What a run of `open` says: each library's time and memory, and the whole."""
    out, names = {}, re.findall(r'^ELF_IMAGE .*/([^/\s]+)$', text, re.M)
    times = [fields(line)['us'] for line in re.findall(r'^NVML_ELF_MAPPED .*$', text, re.M)]
    for name, us in zip(names, times):
        image = re.search(rf'^IMAGE {re.escape(name)} (.*)$', text, re.M)
        out[name] = {'load_us': us, **(fields(image[1]) if image else {})}
    whole = re.search(r'^OPEN (.*)$', text, re.M)
    interface = re.search(r'^INTERFACE (.*)$', text, re.M)
    return {'libraries': out, 'all': fields(whole[1]) if whole else {}, 'interface': interface[1] if interface else None,
            'stubs': sorted(set(re.findall(r'^STUB (\S+)', text, re.M)))}


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    for name in ('engine-build', 'tool', 'output'):
        parser.add_argument('--' + name, type=Path, required=True)
    parser.add_argument('--mesa-source', type=Path, required=True, help="Mesa's tree, for its table of cards")
    for name in ('nv-archive', 'amd', 'nvidia', 'client', 'jobs', 'shaders'):
        parser.add_argument('--' + name, type=Path)
    parser.add_argument('--made-up-card', action='store_true')
    parser.add_argument('--part', type=int, default=1, help='one of this many of the given jobs, where all would take too long')
    parser.add_argument('--stress', type=int, default=0)
    parser.add_argument('--speed', type=int, default=0)
    parser.add_argument('--identity', default='-')
    parser.add_argument('--threads', type=int, default=4)
    parser.add_argument('--llvm', type=Path, default='/opt/homebrew/opt/llvm/bin')
    parser.add_argument('--lld', default='/opt/homebrew/bin/ld.lld')
    parser.add_argument('--glslang', default='/opt/homebrew/bin/glslangValidator')
    parser.add_argument('--zstd', default='/opt/homebrew/lib/libzstd.dylib')
    args = parser.parse_args()
    for name in ('engine_build', 'tool', 'output', 'mesa_source', 'amd', 'nvidia', 'client', 'jobs', 'shaders'):
        if getattr(args, name):
            setattr(args, name, getattr(args, name).resolve())
    args.output.mkdir(parents=True, exist_ok=True)
    build = runpy.run_path(str(SHARED / 'build.py'))
    uapi = args.output / 'uapi'
    if not uapi.is_dir():
        build['ioctl_headers'](args.engine_build / 'nvidia/source', args.nv_archive, uapi)
    amd = args.mesa_source / 'src/amd'
    run('clang', '-std=gnu11', '-O1', '-w', '-arch', 'arm64', f'-I{amd}', f'-I{amd / "common"}', f'-I{args.mesa_source / "src"}',
        f'-I{args.mesa_source / "include"}', '-c', amd / 'common/amdgpu_devices.c', '-o', args.output / 'cards.o')
    tracer(args)
    with ThreadPoolExecutor(2) as pool:
        modern, legacy = pool.map(lambda aot: probe(args, build, uapi, aot), (True, False))

    home = args.output / 'home'
    home.mkdir(exist_ok=True)
    env = {'READY_ELF_CACHE_HOME': str(home), 'MESA_SHADER_CACHE_DISABLE': '1', 'READY_ELF_AOT_MANIFEST': ''}
    failures, result = [], {}

    def prepare(*libraries):
        manifest = run(args.tool, 'prepare', '--cache', args.output / 'cache', *libraries).stdout.strip()
        lines = Path(manifest).read_text().splitlines()[1:]
        for library, line in zip(libraries, lines):
            dylib = line.split('\t')[2]
            run('/usr/bin/codesign', '--verify', '--strict', dylib)
            result.setdefault('verified', {})[Path(library).name] = run(args.tool, 'verify', library, dylib).stdout.strip()
        with ThreadPoolExecutor(3) as pool:
            for name, words, found in pool.map(lambda line: left_over(args, line), lines):
                result.setdefault('left_over', {})[name] = {'words': words, 'x18_or_thread_pointer': len(found)}
                if found or not words:
                    failures.append(f'{name}: {len(found)} instructions of {words} name x18 or a register that is not there: {found[:4]}')
        proof = run('sh', PROOF, manifest, env={'LLVM': str(args.llvm.parent), 'OUT': str(args.output / 'sites')}, check=False)
        result.setdefault('proof', []).extend(line for line in proof.stdout.splitlines() if ' functions=' in line)
        if proof.returncode:
            failures.append(f'sites_llvm: {(proof.stdout + proof.stderr)[-1000:]}')
        return {**env, 'READY_ELF_AOT_MANIFEST': manifest}

    def judge(name, kind, text):
        failed = re.findall(r'^(?:FAIL|FAULT|READY_ELF_AOT library|EXECUTABLE ).*$', text, re.M) if kind == 'aot' else re.findall(r'^(?:FAIL|FAULT).*$', text, re.M)
        asked = re.findall(r'^EXECUTABLE_MEMORY requests=(\d+) executable=(\d+)', text, re.M)
        result.setdefault('executable_memory_requests', {})[f'{name}-{kind}'] = [int(n) for _, n in asked]
        if failed or not asked:
            failures.append(f'{name} {kind}: {failed[:5] or "it did not end"}')

    def start(name, kind, modern_env, *command, more=None):
        program, environment = (modern, modern_env) if kind == 'aot' else (legacy, env)
        done = run(program, *command, env={**environment, **(more or {})}, check=False, limit=600 + args.stress)
        text = done.stdout + '\n' + done.stderr
        (args.output / f'{name}-{kind}.log').write_text(text)
        judge(name, kind, text)
        if done.returncode:
            failures.append(f'{name} {kind}: exit {done.returncode}')
        return text

    def both(name, modern_env, *command):
        """The same command in the two programs. Returns their outputs."""
        return [start(name, kind, modern_env, *(c.format(kind=kind) if isinstance(c, str) else c for c in command)) for kind in ('aot', 'legacy')]

    fixture = args.output / 'fixture.so'
    run(args.llvm / 'clang', '--target=aarch64-linux-gnu', '-O2', '-fPIC', '-ffreestanding', '-fno-stack-protector', '-fasynchronous-unwind-tables', '-mno-outline-atomics',
        '-Wall', '-Wextra', '-Werror', '-c', TESTS / 'elf_aot_fixture.c', '-o', args.output / 'fixture.o')
    run(args.lld, '-m', 'aarch64elf', '-shared', '--hash-style=gnu', '--eh-frame-hdr', '-z', 'max-page-size=65536', '-z', 'separate-loadable-segments',
        '--unresolved-symbols=ignore-all', args.output / 'fixture.o', '-o', fixture)
    fixture_env = prepare(fixture)
    both('fixture', fixture_env, 'fixture', fixture)
    for program, environment in ((modern, fixture_env), (legacy, env)):
        done = run(program, 'abort', fixture, env=environment, check=False)
        caller = re.search(r'ELF_GUEST_FP depth=0 .* offset=0x[0-9a-f]+ image=.*fixture\.so|ELF_ABORT_GUEST_LR address=0x[0-9a-f]+', done.stderr)
        if done.returncode != 88 or not caller:
            failures.append(f'abort: exit {done.returncode}, caller {bool(caller)}')

    drivers = {}
    if args.amd:
        drivers['amd'] = (args.amd, prepare(args.amd))
    if args.nvidia:
        icd = icd_of(args.nvidia)
        version = icd.name.partition('.so.')[2]
        libraries = [args.nvidia / f'{name}.so.{version}' for name in NVIDIA] + [args.nvidia / 'libdrm.so.2']
        # The ordinary loader takes what it finds beside the driver: the same libraries, and no others.
        folder = args.output / 'nvidia'
        folder.mkdir(exist_ok=True)
        for library in libraries:
            link = folder / library.name
            link.unlink(missing_ok=True)
            link.symlink_to(library)
        drivers['nvidia'] = (folder / icd.name, prepare(*libraries))
    for name, (icd, modern_env) in drivers.items():
        a, b = map(summary, both(name, modern_env, 'open', icd))
        result[name] = {'aot': a, 'legacy': b}
        if a['interface'] != b['interface'] or not a['interface']:
            failures.append(f'{name}: the interface differs: {a["interface"]} / {b["interface"]}')
    if args.client:
        start('client', 'aot', env, 'client', args.client)

    jobs, rays = stage_jobs(args)
    given = given_jobs(args)
    every, part, no_rays = (args.output / f'jobs-{name}.txt' for name in ('every', 'part', 'no-rays'))
    every.write_text('\n'.join(jobs + rays + given) + '\n')
    part.write_text('\n'.join(jobs + rays + given[::args.part]) + '\n')
    no_rays.write_text('\n'.join(jobs + given[::args.part]) + '\n') # NVIDIA's need more libraries than this route has
    pipelines = lambda text: fields(re.search(r'^PIPELINES (.*)$', text, re.M)[1]) if re.search(r'^PIPELINES ', text, re.M) else {}
    median = lambda runs, name: statistics.median(run[name] for run in runs)

    def speed(runs):
        """`runs`: per kind, what PIPELINES said. The ratio is translated to ordinary: below 1 is faster."""
        table = {kind: {name: median(each, name) for name in ('ms', 'cpu_ms', 'draw_ns')} for kind, each in runs.items()}
        return {**table, 'ratio': {name: round(table['aot'][name] / table['legacy'][name], 3) for name in table['aot'] if table['legacy'][name]}}

    if args.amd:
        icd, modern_env = drivers['amd']
        about = result['radv'] = {}
        for name, card, listed, threads in (('pipelines', 'vega10', every, args.threads), ('listings', 'navi21', part, 1)):
            with ThreadPoolExecutor(2) as pool:
                texts = [done.result() for done in [pool.submit(start, name, kind, modern_env, 'pipelines', icd, card, listed, '/', threads,
                                                                args.output / f'{name}-{kind}.txt', 0, storm) for kind, storm in (('aot', STORM), ('legacy', 0))]]
            lines = [(args.output / f'{name}-{kind}.txt').read_text().splitlines() for kind in ('aot', 'legacy')]
            different = [a.split()[0] for a, b in zip(*lines) if a != b]
            good = all(re.fullmatch(r'\S+ (?:[0-9a-f]{64}|unsupported)', line) for line in lines[0])
            if different or not good or len(lines[0]) != len(lines[1]) or not lines[0]:
                failures.append(f'{name}: {len(different)} of {len(lines[0])} differ {different[:5]}')
            about[name] = {'aot': pipelines(texts[0]), 'legacy': pipelines(texts[1]), 'same_pipelines_and_command_buffers': len(lines[0]) - len(different)}
        if args.stress:
            odd = args.output / 'odd' # binary and listing of what does not come out as in the ordinary program
            shutil.rmtree(odd, ignore_errors=True)
            odd.mkdir()
            with ThreadPoolExecutor(2) as pool: # many threads, and one alone on another card
                runs = [pool.submit(start, f'stress-{card}', 'aot', modern_env, 'pipelines', icd, card, listed, '/', threads, args.output / f'stress-{card}.txt', args.stress, STORM,
                                    more={'ELF_AOT_EXPECTED': str(args.output / f'{name}-legacy.txt'), 'ELF_AOT_ODD': str(odd)})
                        for card, threads, listed, name in (('vega10', 8, every, 'pipelines'), ('navi21', 1, part, 'listings'))]
                about['stress'] = [pipelines(done.result()) for done in runs]
            for card, name in (('vega10', 'pipelines'), ('navi21', 'listings')):
                if (args.output / f'stress-{card}.txt').read_text() != (args.output / f'{name}-legacy.txt').read_text() or any(odd.iterdir()):
                    failures.append(f'stress on {card}: other results than the ordinary loader, see {odd}')
        for threads in (1, 8) if args.speed else ():
            runs = {'aot': [], 'legacy': []}
            for _ in range(args.speed):
                for kind in runs:
                    runs[kind].append(pipelines(start(f'speed-{threads}', kind, modern_env, 'pipelines', icd, 'vega10', part, '/', threads, args.output / 'speed.txt', 0, 0)))
            about[f'speed_{threads}_threads'] = speed(runs)

    if args.client and args.made_up_card and args.nvidia:
        card = MadeUpCard(args, build, uapi, drivers['nvidia'][1]['READY_ELF_AOT_MANIFEST'], icd_of(args.nvidia), drivers['nvidia'][0])
        about = result['made_up_card'] = {}
        few = args.output / 'jobs-stages.txt'
        few.write_text('\n'.join(jobs) + '\n')
        runs = {kind: card.work('card', kind, few, 1, streams=True, quiet=True) for kind in ('aot', 'nocode', 'legacy')}
        # Names and answers of the requests, without the handles, which are random. Undisturbed: the driver decides by the
        # clock when a clear colour is worth an entry in the card's table. NV_ESC_RM_GET_EVENT_DATA (82) comes from its
        # event thread, whenever that wakes.
        asked = {kind: [re.sub(r' requests=\d+ refused=\d+', '', line) for line in re.findall(r'^(?:ELF_AOT_CLIENT|RK_RM_|RK_NV_|UVM_CLIENT|RK_REFUSED).*$', log, re.M)
                        if ' nr=82 ' not in line] for kind, (log, *_) in runs.items()}
        for kind, (log, *_) in runs.items():
            judge('card', kind, log)
            if asked[kind] != asked['aot'] or 'ELF_AOT_CLIENT work=0' not in asked[kind]:
                failures.append(f'made-up card: {len(asked["aot"])} and {len(asked[kind])} requests, first difference {next(((x, y) for x, y in zip(asked["aot"], asked[kind]) if x != y), None)}')
        about['client'] = [line for line in asked['aot'] if line.startswith(('ELF_AOT', 'UVM_CLIENT'))]
        faults = re.findall(r'^SIM_FAULT.*$', runs['aot'][0], re.M)
        if faults:
            failures.append(f'made-up card: {len(faults)} addresses it cannot reach, {faults[0]}')
        about['requests'] = len(asked['aot'])
        about['refused_executable_memory'] = {kind: log.count('executable memory refused') for kind, (log, *_) in runs.items()}
        about['methods'], wrong = same_streams(runs['aot'][2], runs['nocode'][2])
        failures += [f'command words: {line}' for line in wrong] or ([] if about['methods'] else ['the made-up card did nothing'])
        about['methods_unlike_with_a_jit'] = same_streams(runs['aot'][2], runs['legacy'][2])[1][:1]
        times = max(20, args.stress // 3) if args.stress else 8 # long enough for each job to be done a few times
        legacy_log, legacy_list, legacy_binaries = card.work('card-pipelines', 'legacy', no_rays, 8, seconds=times)
        _, _, again = card.work('card-again', 'legacy', no_rays, 8)
        aot_log, aot_list, aot_binaries = card.work('card-pipelines', 'aot', no_rays, 8, seconds=args.stress or times)
        judge('card-pipelines', 'aot', aot_log)
        judge('card-pipelines', 'legacy', legacy_log)
        about['pipelines'] = {'aot': pipelines(aot_log), 'legacy': pipelines(legacy_log)}
        names = [line.split()[0] for line in aot_list if not line.startswith('command-buffer')]
        if aot_list != legacy_list or not names or any(not re.fullmatch(r'\S+ [0-9a-f]{64}', line) for line in aot_list):
            failures.append('made-up card: a pipeline was not made')
        about['machine_code'], wrong = Binaries(args.zstd).compare([legacy_binaries, again, runs['legacy'][2], runs['nocode'][2]], aot_binaries, names)
        failures += [f'machine code: {line}' for line in wrong[:5]]
        if args.speed:
            runs = {kind: [] for kind in ('aot', 'legacy', 'nocode')}
            for _ in range(args.speed):
                for kind in runs:
                    runs[kind].append(pipelines(card.work('card-speed', kind, no_rays, 1, quiet=True)[0]))
            about['speed_1_thread'] = speed(runs)
        for folder in args.output.glob('card*'): # what is only for the comparison
            if folder.is_dir():
                shutil.rmtree(folder)
    print(json.dumps(result, indent=1))
    print('\n'.join(f'FAILED {failure}' for failure in failures) or 'ELF_AOT passed')
    return bool(failures)


if __name__ == '__main__':
    sys.exit(main())
