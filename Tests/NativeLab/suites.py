#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Run the regression suites of the native Metal route in parallel groups and print one table.

    suites.py --lab LAB --out DIR                       run what this checkout has
    suites.py --lab LAB --out DIR --group python        one group, repeatable
    suites.py --lab LAB --out DIR --compare OLD.json    and mark what changed since then
    suites.py --show NEW.json --compare OLD.json        compare two saved results

No suite opens an external card, starts a game or starts Ready. A suite whose tools or sources are
missing is reported as "not run", never as passed. The checkout is only read: some suites write next to
the sources they test, so they run in a copy of it, LAB/Checkout.
"""
import argparse
import json
import os
from pathlib import Path
import re
import shutil
import signal
import subprocess as sp
import sys
import tempfile
import threading
import time

HERE = Path(__file__).resolve().parent
SWIFT = 'NativeGamePreflightTests|NativeGPUChannelTests|NativeMetalExecutionABITests|NativeSDKLaunchTests|NativeInProcess|TitleDoor'
# The groups run at the same time, the suites of one group one after the other. The last group runs
# alone: `lab test` checks times of a few milliseconds, which a busy Mac does not keep.
QUIET = 'alone'


class Suite:
    def __init__(self, group, name, command, cwd=None, needs=(), env=None, limit=900, mentions=None):
        self.group, self.name, self.command = group, name, command
        self.cwd, self.needs, self.env, self.limit = cwd, needs, env or {}, limit
        self.mentions = mentions     # (file, text): the part it tests is there only if the file has the text.


def counts(text):
    """Tests passed, failed and skipped, from the runners' own last lines."""
    passed = failed = skipped = 0
    known = False
    for ok, bad, ignored in re.findall(r'^test result: \w+\. (\d+) passed; (\d+) failed; (\d+) ignored', text, re.M):
        passed, failed, skipped, known = passed+int(ok), failed+int(bad), skipped+int(ignored), True
    for match in re.finditer(r'^Ran (\d+) tests? in [^\n]*\n+(OK|FAILED)(?: \(([^)]*)\))?', text, re.M):
        notes = dict((k, int(v)) for k, v in re.findall(r'(failures|errors|skipped)=(\d+)', match[3] or ''))
        bad, away = notes.get('failures', 0)+notes.get('errors', 0), notes.get('skipped', 0)
        passed, failed, skipped, known = passed+int(match[1])-bad-away, failed+bad, skipped+away, True
    # XCTest repeats the totals of each bundle in "All tests" and "Selected tests".
    totals = re.findall(r"Test Suite '(?:All|Selected) tests' (?:passed|failed)[^\n]*\n\s*Executed (\d+) tests?, "
                        r"with (?:(\d+) tests? skipped and )?(\d+) failures?", text)
    if totals:
        ran, away, bad = (int(x or 0) for x in totals[-1])
        passed, failed, skipped, known = passed+ran-away-bad, failed+bad, skipped+away, True
    return dict(passed=passed, failed=failed, skipped=skipped) if known else None


def plan(repo, lab, out, short):
    """Every suite this checkout can have. `needs` decides at run time which exist."""
    config = json.loads((lab/'local.json').read_text()) if (lab/'local.json').is_file() else {}
    sdk = Path(config.get('sdk', '/nonexistent'))
    engine = Path(config.get('engine', sdk.parent))
    translator, cargo = config.get('translator', '/nonexistent'), config.get('cargo', '')
    python = [sys.executable, '-B']
    bench, hosted, native = repo/'Tests/NativeBench', repo/'Tests/NativeHosted', repo/'Engine/NativeGames'
    toolchain = Path.home()/'.rustup/toolchains/stable-aarch64-apple-darwin/bin'
    rust = dict(CARGO_NET_OFFLINE='true', CARGO_HOME=cargo, RUSTC=str(toolchain/'rustc'))
    suites = []

    def add(*args, **kw):
        suites.append(Suite(*args, **kw))

    # The client and its transport with simulated peers.
    programs = ('local-transport', 'transport', 'track', 'reply-wait')
    add('client', 'client build', ['/usr/bin/make', '-s', '-j2', *(f'Build/{name}' for name in programs)], cwd=lab, needs=[lab/'Makefile'])
    # Every way of running it that its source knows. Without one it takes all its scenarios in turn.
    local = lab/'Tests/NativeBench/LocalTransport.c'
    modes = ['', *sorted(set(re.findall(r'"(--[a-z0-9-]+)"', local.read_text())))] if local.is_file() else ['']
    add('client', 'transport local', ['/bin/sh', '-c', 'for mode; do "$0" $mode || exit; done', lab/'Build/local-transport', *modes], cwd=lab, needs=[local], limit=300)
    add('client', 'transport track', [lab/'Build/track'], cwd=lab, needs=[lab/'Makefile'], limit=120)
    add('client', 'command recording', ['/bin/sh', bench/'test_commands.sh', out/'work/commands'], needs=[bench/'test_commands.sh'])
    add('client', 'heap use', ['/bin/sh', bench/'test_heap_use.sh', out/'work/heap-use'], needs=[bench/'test_heap_use.sh'])
    add('client', 'buffer profile', [*python, bench/'test_buffer_profile.py', out/'work/buffer-profile'], needs=[bench/'test_buffer_profile.py'])

    # The renderer, and the same renderer over the wire on the Mac's own GPU.
    add('renderer', 'renderer --test', [lab/'lab', 'renderer', '--test'], cwd=lab, needs=[lab/'lab', sdk, Path(translator)], limit=2400)
    app = Path(config.get('app', '/nonexistent'))
    for client in ('heap', 'flow', 'descriptors'):
        add('renderer', 'apple gpu '+client, [lab/'lab', 'apple', '--client', client], cwd=lab, needs=[lab/'lab', app, Path(translator)], limit=600)
    # Ordinary titles: alone, with the injected library, and with the renderer in their process. A lab takes one command
    # at a time, so they follow the renderer's suites.
    titles = lab/'Tests/NativeBench/TitleProbe'
    for scene in ('window', 'flow', 'descriptors', 'heap'):
        add('renderer', 'title '+scene, [lab/'lab', 'title', '--client', scene], cwd=lab, needs=[titles], limit=300)
        add('renderer', f'title {scene}, hosted', [lab/'lab', 'title', '--hosted', '--client', scene], cwd=lab, needs=[titles], limit=300)
        add('renderer', f'title {scene}, in process', [lab/'lab', 'title', '--in-process', '--client', scene, *(['--', '--card'] if scene == 'heap' else [])],
            cwd=lab, needs=[titles, app, Path(translator)], limit=900, mentions=(native/'build.py', '--development'))
    add('renderer', 'title that leaves without closing', [lab/'lab', 'title', '--in-process', '--client', 'window', '--', '--abrupt'], cwd=lab,
        needs=[titles, app, Path(translator)], limit=900, mentions=(native/'build.py', '--development'))
    add('renderer', 'hosted in process', ['/bin/sh', bench/'test_local_hosted.sh', out/'work/local-hosted', lab/'RendererLocal/Renderer/ReadyNativeLocalDevelopment.dylib', app],
        needs=[bench/'test_local_hosted.sh', app], limit=900)
    add('renderer', 'renderer staging', [*python, native/'tests/test_source.py', '--checkout', translator, '--work', out/'work/staging'],
        needs=[native/'tests/test_source.py', Path(translator)])

    # Translation of ARM64 code. Nothing here reads a vendor's driver.
    crate = dict(rust, CARGO_TARGET_DIR=str(lab/'RendererLocal/Tests'), PATH=str(toolchain)+os.pathsep+os.environ['PATH'])
    add('arm64', 'ready-elf-aot', [toolchain/'cargo', 'test', '--release', '--locked', '-j', '2'], cwd=native/'aot', needs=[native/'aot/Cargo.toml'], env=crate, limit=1800)
    add('arm64', "ready-elf-aot on the app's drivers", [toolchain/'cargo', 'test', '--release', '--locked', '-j', '2', '--test', 'drivers', '--', '--ignored'], cwd=native/'aot',
        needs=[native/'aot/tests/drivers.rs', app], env=dict(crate, READY_LINUX_LIBRARIES=str(app/'Contents/Resources/Engine/linux')), limit=1800)
    add('arm64', 'signed admission policy', ['/bin/sh', '-c',
        'xcrun clang -arch arm64 -std=gnu11 -O2 -Wall -Wextra -Werror -Wno-unused-parameter -Wno-unused-function '
        '-I "$1/src" -I "$1/SharedLKL" -I "$1/tests" -I "$1/openpci" "$1/tests/signed_admission_test.c" -framework CoreFoundation -framework Security '
        '-lbsm -o "$2" && "$2"', 'sh', repo/'Engine/Backend', out/'work/admission'],
        needs=[repo/'Engine/Backend/tests/signed_admission_test.c'])

    # Reports, evidence, packaging rules and the GPU service with simulated cards.
    for name in ('test_native_abi', 'test_inprocess', 'test_analyze_run', 'test_benchmark_settings', 'test_run_costs'):
        add('python', name, [*python, lab/f'{name}.py'], cwd=lab, needs=[lab/f'{name}.py'])
    for name in ('test_native_profile', 'test_gpu_encoders'):
        add('python', name, [*python, bench/f'{name}.py'], needs=[bench/f'{name}.py'])
    add('python', 'live profile', [*python, repo/'Scripts/test_native_profile.py'], needs=[repo/'Scripts/test_native_profile.py'])
    add('python', 'frontend snapshot', [*python, repo/'Scripts/test_frontend_snapshot.py'], needs=[repo/'Scripts/test_frontend_snapshot.py'])
    archive = config.get('nv_archive')
    # A UNIX socket's address has room for 104 bytes: this one works in a short folder of its own.
    add('service', 'GPU service, simulated', [*python, repo/'Scripts/test_gpu_service.py', '--work', short/'s',
        '--engine-build', engine, *(['--nv-archive', archive] if archive else [])],
        needs=[repo/'Scripts/test_gpu_service.py', engine/'kernel/lkl', *([Path(archive)] if archive else [])], limit=1200)
    add('door', 'door for a title, simulated', [*python, repo/'Scripts/test_title_door.py', '--work', short/'d', '--engine-build', engine,
        *(['--nv-archive', archive] if archive else [])], needs=[repo/'Scripts/test_title_door.py', engine/'kernel/lkl'], limit=1200)

    # The injected library in a hardened program, and Ready's side of it in a hidden host.
    add('hosted', 'hosted build', ['/bin/sh', hosted/'build.sh', out/'work/hosted'], needs=[hosted/'build.sh'])
    for name, command in (('hosted surface', [out/'work/hosted/Host', '--surface']), ('hosted remote layer', [out/'work/hosted/Host', '--remote']),
                          ('hosted display, simulated', [*python, hosted/'mock_display.py', out/'work/hosted/Host']),
                          ('hosted monitor, simulated', [*python, hosted/'mock_screen.py', out/'work/hosted/Host']),
                          ('hosted constants', [*python, hosted/'test_constants.py', out/'work/hosted'])):
        add('hosted', name, command, needs=[hosted/'build.sh'], limit=300)

    # The store frameworks are built elsewhere and only read. The build stays in the lab for the next run.
    stores = Path(config.get('frameworks', '/nonexistent'))
    add('swift', 'launcher, native route', ['swift', 'test', '-j', '3', '--scratch-path', lab/'SwiftBuild', '--filter', SWIFT], cwd=repo,
        needs=[repo/'Package.swift', stores/'ReadySteam/darwin-arm64', stores/'ReadyEpic/darwin-arm64'], limit=3600,
        env=dict(READY_STEAM_FRAMEWORK_DIR=str(stores/'ReadySteam/darwin-arm64'), READY_EPIC_FRAMEWORK_DIR=str(stores/'ReadyEpic/darwin-arm64')))

    for name in ('transport', 'reply-wait'):
        add(QUIET, 'transport '+name, [lab/'Build'/name], cwd=lab, needs=[lab/'Makefile'], limit=120)
    add(QUIET, 'lab test', [lab/'lab', 'test'], cwd=lab, needs=[lab/'lab', lab/'NativeEmbedding'])
    return suites


def checkout(repo, lab):
    """A copy of the sources at a place that does not change, so that what was built from them is not built
    again. A file that changed gets the time of now: cargo and SwiftPM go by times, not by contents."""
    place, skipped = lab/'Checkout', {'.git', '.build', 'Build', 'Evidence', '.DS_Store', '__pycache__', 'target'}
    known = set()

    def take(folder, target):
        target.mkdir(mode=0o700, exist_ok=True)
        for entry in os.scandir(folder):
            if entry.name in skipped:
                continue
            copy = target/entry.name
            known.add(copy)
            if entry.is_dir(follow_symlinks=False):
                take(entry.path, copy)
            elif entry.is_symlink():
                if not copy.is_symlink() or os.readlink(copy) != os.readlink(entry.path):
                    copy.unlink(missing_ok=True)
                    copy.symlink_to(os.readlink(entry.path))
            else:
                data = Path(entry.path).read_bytes()
                if not copy.is_file() or copy.is_symlink() or copy.read_bytes() != data:
                    copy.unlink(missing_ok=True)
                    copy.write_bytes(data)
                copy.chmod(entry.stat().st_mode & 0o700 | 0o600)
    take(repo, place)
    for path in sorted(place.rglob('*'), reverse=True):
        if path not in known and not any(part in skipped for part in path.relative_to(place).parts):
            path.rmdir() if path.is_dir() and not path.is_symlink() else path.unlink()
    for name in ('Build', 'Evidence'):
        (place/name).mkdir(exist_ok=True)
    return place


running, stopping = set(), threading.Event()


def stop(*_):
    """An interrupted run leaves none of its programs behind."""
    stopping.set()
    for process in list(running):
        try:
            os.killpg(process.pid, signal.SIGTERM)
        except ProcessLookupError:
            pass


def run(suite, out, environment):
    missing = [str(p) for p in suite.needs if not Path(p).exists()]
    log = out/'logs'/(re.sub(r'[^a-z0-9]+', '-', suite.name.lower()).strip('-')+'.log')
    result = dict(group=suite.group, name=suite.name, log=f'logs/{log.name}')
    if stopping.is_set():
        return dict(result, status='not run', seconds=0, reason='interrupted')
    if missing:
        return dict(result, status='not run', seconds=0, reason='missing '+Path(missing[0]).name)
    if suite.mentions and suite.mentions[1] not in suite.mentions[0].read_text():
        return dict(result, status='not run', seconds=0, reason=f'{suite.mentions[0].name} has no {suite.mentions[1]}')
    began = time.monotonic()
    env = dict(environment, **suite.env)
    with log.open('wb') as file:
        try:
            process = sp.Popen([str(x) for x in suite.command], cwd=suite.cwd, env=env, stdin=sp.DEVNULL,
                               stdout=file, stderr=sp.STDOUT, start_new_session=True)
        except OSError as error:
            return dict(result, status='not run', seconds=0, reason=f'could not start: {error.strerror}')
        running.add(process)
        try:
            code = process.wait(timeout=suite.limit)
        except sp.TimeoutExpired:
            os.killpg(process.pid, signal.SIGKILL)
            process.wait()
            code = None
        running.discard(process)
    text = log.read_text(errors='replace')
    result.update(status='passed' if code == 0 else 'failed', seconds=round(time.monotonic()-began, 2), tests=counts(text))
    if code is None:
        result['reason'] = f'no end after {suite.limit} s'
    elif code:
        last = [line for line in text.splitlines() if line.strip()]
        result['reason'] = f'status {code}: '+(last[-1].strip()[:120] if last else 'no output')
    if code == 0 and result['tests'] and result['tests']['failed']:
        result.update(status='failed', reason='the runner reported failures and still ended with 0')
    if code == 0 and result['tests'] and not result['tests']['passed']+result['tests']['failed']:
        # A filter that finds nothing, or a runner that skips all, ends with 0 too.
        result.update(status='not run', reason='the runner ran no test')
    return result


def tools(out):
    """`rg` for the scripts that ask for it, on a machine that has it only as a shell function."""
    if shutil.which('rg'):
        return None
    folder = out/'work/tools'
    folder.mkdir(parents=True)
    # A stand-in for the three uses in the ARM64 scripts: -q PATTERN FILE and -in PATTERN FILE.
    (folder/'rg').write_text('#!/bin/sh\nexec /usr/bin/grep -E "$@"\n')
    (folder/'rg').chmod(0o755)
    return folder


def table(results, before=None):
    old = {r['name']: r for r in before or []}
    width = max([len(r['name']) for r in results]+[5])
    print(f"{'group':9} {'suite':{width}} {'result':8} {'tests':>14} {'seconds':>8}" + ('   before' if before is not None else ''))
    for r in results:
        t = r.get('tests')
        shown = f"{t['passed']}+{t['skipped']}s" if t and not t['failed'] else f"{t['passed']}/{t['failed']} bad" if t else '-'
        line = f"{r['group']:9} {r['name']:{width}} {r['status']:8} {shown:>14} {r['seconds']:8.1f}"
        if before is not None:
            line += '   '+difference(old.get(r['name']), r)
        print(line+(f"   {r['reason']}" if r.get('reason') else ''))
    if before is not None:
        for name in old.keys()-{r['name'] for r in results}:
            print(f"{old[name]['group']:9} {name:{width}} gone     was {old[name]['status']}")


def difference(old, new):
    if old is None:
        return 'new'
    if old['status'] == 'passed' != new['status']:
        return 'WORSE, was passed'
    if new['status'] == 'passed' != old['status']:
        return f"better, was {old['status']}"
    if new['status'] != old['status']:
        return f"{'WORSE' if new['status'] == 'failed' else 'other'}, was {old['status']}"
    a, b = (old.get('tests') or {}).get('passed'), (new.get('tests') or {}).get('passed')
    if a is not None and b is not None and b < a:
        return f'FEWER TESTS, were {a}'
    return f"same, {old['seconds']:.1f} s"


def regressions(before, results):
    """Suites that a change has to explain: worse, gone, or with fewer tests than before."""
    now = {r['name']: r for r in results}
    lost = [name for r in before if (name := r['name']) not in now and r['status'] == 'passed' or name in now and
            difference(r, now[name]).startswith(('WORSE', 'FEWER'))]
    return lost


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--repo', type=Path, default=HERE.parents[1], help='checkout whose tests run')
    parser.add_argument('--lab', type=Path, help='a lab made by `lab init` from the same sources')
    parser.add_argument('--out', type=Path, help='new directory for logs, scratch files and results.json')
    parser.add_argument('--group', action='append')
    parser.add_argument('--only', action='append', metavar='NAME')
    parser.add_argument('--compare', type=Path, metavar='RESULTS')
    parser.add_argument('--show', type=Path, metavar='RESULTS', help='print saved results. Runs nothing')
    args = parser.parse_args()
    before = json.loads(args.compare.read_text())['suites'] if args.compare else None
    if args.show:
        results = json.loads(args.show.read_text())['suites']
        table(results, before)
        return 1 if before and regressions(before, results) else 0
    if not args.lab or not args.out:
        parser.error('give --lab and --out')
    lab, out = args.lab.resolve(strict=True), args.out.absolute()
    config = lab/'local.json'
    if not config.is_file():
        parser.error('--lab is not a lab made by `lab init`')
    signal.signal(signal.SIGTERM, stop)
    signal.signal(signal.SIGINT, stop)
    repo = checkout(args.repo.resolve(strict=True), lab)
    out.mkdir(mode=0o700, parents=True)
    for folder in ('logs', 'work', 'tmp'):
        (out/folder).mkdir()
    short = Path(tempfile.mkdtemp(prefix='ready-suites.', dir='/private/tmp'))
    suites = plan(repo, lab, out, short)
    known = {s.group for s in suites} | {s.name for s in suites}
    unknown = set((args.group or [])+(args.only or []))-known
    if unknown:
        short.rmdir()
        parser.error('unknown: '+', '.join(sorted(unknown)))
    chosen = [s for s in suites if (not args.group or s.group in args.group) and (not args.only or s.name in args.only)]
    environment = {k: v for k, v in os.environ.items() if not k.startswith(('READY_', 'DYLD_'))}
    environment.update(TMPDIR=str(out/'tmp')+'/', PYTHONDONTWRITEBYTECODE='1')
    if folder := tools(out):
        environment['PATH'] = str(folder)+os.pathsep+environment['PATH']
        print('rg is not a program here: the ARM64 scripts use a stand-in made of grep')
    results, turn = {}, threading.Lock()

    def group(name):
        for suite in chosen:
            if suite.group != name:
                continue
            found = run(suite, out, environment)
            if name == QUIET and found['status'] == 'failed' and not stopping.is_set():
                # Another program can take the processor even now. Say so if the second try goes well.
                first, found = found, run(suite, out, environment)
                if found['status'] == 'passed':
                    found['reason'] = 'second try, the first: '+first['reason']
            with turn:
                results[suite.name] = found
                print(f"{found['status']:8} {suite.group}: {suite.name} · {found['seconds']:.1f} s"
                      + (f" · {found['reason']}" if found.get('reason') else ''), flush=True)

    began = time.monotonic()
    threads = [threading.Thread(target=group, args=(name,)) for name in dict.fromkeys(s.group for s in chosen) if name != QUIET]
    for thread in threads:
        thread.start()
    for thread in threads:
        thread.join()
    group(QUIET)
    ordered = [results[s.name] for s in chosen]
    (out/'results.json').write_text(json.dumps(dict(schema=1, seconds=round(time.monotonic()-began, 1), suites=ordered), indent=1)+'\n')
    shutil.rmtree(out/'tmp')
    shutil.rmtree(short)
    print()
    table(ordered, before)
    print(f'\nTotal {time.monotonic()-began:.1f} s · {out}/results.json')
    lost = regressions(before, ordered) if before and not (args.group or args.only) else []
    if lost:
        print('To explain, worse than before, gone or with fewer tests: '+', '.join(lost))
    return 1 if lost or any(r['status'] == 'failed' for r in ordered) else 0


if __name__ == '__main__':
    sys.stdout.reconfigure(line_buffering=True)
    sys.exit(main())
