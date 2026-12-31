#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Run a Metal test client with the renderer in its own process, on this Mac's GPU.

Works in a private laboratory (lab init), after

    python3 Engine/NativeGames/build.py --output Renderer ... --development

which builds the library. The client is the same program `lab apple` runs against
a separate renderer: only its environment differs. No card, owner or game is used.
"""
import argparse
import json
import os
from pathlib import Path
import re
import resource
import shutil
import subprocess
import sys
import tempfile
import time


def run(lab, client, arguments, extra=(), library='ReadyNativeLocalDevelopment.dylib', limit=280, markers=(),
        trace=True):
    """The exit status, the output and the private directory of one run."""
    config = json.loads((lab/'local.json').read_text())
    app = Path(config['app']).resolve(strict=True)
    work = Path(tempfile.mkdtemp(prefix='local-', dir=lab/'tmp'))
    for name in ('cache', 'home', 'raw'):
        (work/name).mkdir(mode=0o700)
    for name in markers:
        (work/'raw'/name).touch(mode=0o600)
    # The linker replaces this file, it does not write over it: a build beside a run
    # is safe. A copy would be read and checked again page by page, during the run.
    loaded = (lab/'Renderer'/library).resolve(strict=True)
    env = dict(HOME=str(work/'home'), CFFIXED_USER_HOME=str(work/'home'), PATH='/usr/bin:/bin',
               READY_TEST_APPLE_APP=str(app), READY_NATIVE_GPU_CACHE=str(work/'cache'),
               READY_NATIVE_PROFILE_DIR=str(work/'raw'), VK_DRIVER_FILES='/dev/null', VK_ICD_FILENAMES='/dev/null',
               READY_NATIVE_LOCAL='1', READY_NATIVE_LOCAL_LIBRARY=str(loaded))
    env.update(extra)
    if not trace:
        del env['READY_NATIVE_PROFILE_DIR']
    began = time.monotonic()
    before = resource.getrusage(resource.RUSAGE_CHILDREN)
    try:
        done = subprocess.run([str(lab/'Build'/client), *arguments], cwd=work, env=env, timeout=limit,
                              stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                              errors='replace')
        status, output = done.returncode, done.stdout
    except subprocess.TimeoutExpired as error:
        status, output = 'timeout', (error.stdout or b'').decode(errors='replace')
    after = resource.getrusage(resource.RUSAGE_CHILDREN)
    seconds = time.monotonic()-began
    cpu = after.ru_utime+after.ru_stime-before.ru_utime-before.ru_stime
    print(output, end='')
    print(f'{client}: status {status}, {seconds:.2f} s, CPU {cpu:.2f} s, trace {work}/raw' if trace else
          f'{client}: status {status}, {seconds:.2f} s, CPU {cpu:.2f} s')
    return status, output, work


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('client')
    parser.add_argument('--lab', type=Path, default=Path.cwd())
    parser.add_argument('--env', action='append', default=[], metavar='NAME=VALUE')
    parser.add_argument('--marker', action='append', default=[], help='a diagnostic of the renderer, by its file name')
    parser.add_argument('--no-trace', action='store_true', help='run without a trace, as a game does')
    parser.add_argument('--keep', action='store_true', help='keep the trace')
    parser.add_argument('arguments', nargs='*')
    args = parser.parse_args()
    lab = args.lab.resolve(strict=True)
    status, output, work = run(lab, args.client, args.arguments or ['--require-ready'],
                               (x.split('=', 1) for x in args.env), markers=args.marker, trace=not args.no_trace)
    if not args.keep:
        shutil.rmtree(work)
    # The route has to be the one asked for, opened once and with nothing failed.
    opened = re.findall(r'^READY_NATIVE_ROUTE v=1 phase=open pid=(\d+) ', output, re.M)
    if status == 0 and len(opened) != 1:
        sys.exit('The client did not open the local renderer')
    sys.exit(0 if status == 0 else f'{args.client} failed: {status}')


if __name__ == '__main__':
    main()
