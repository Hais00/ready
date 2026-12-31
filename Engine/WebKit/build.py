#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Fetch, patch and build Ready's pinned macOS WebKit in an external work directory."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess

HERE = Path(__file__).resolve().parent
LOCK = json.loads((HERE / 'source.json').read_text())
PATCH = HERE / LOCK['patch']
TREES = ('Source', 'Tools', 'WebKitLibraries', 'Configurations', 'WebKit.xcworkspace')


def fingerprint():
    return dict(revision=LOCK['revision'], patchSHA256=hashlib.sha256(PATCH.read_bytes()).hexdigest())


def prepare(work):
    src = work / 'WebKit'
    if not src.exists():
        src.mkdir()
        subprocess.run(['git', 'init', '-q', src], check=True)
        subprocess.run(['git', '-C', src, 'remote', 'add', 'origin', LOCK['url']], check=True)

    def git(*args, **kw):
        return subprocess.run(['git', '-C', src, *args], **kw)

    if git('remote', 'get-url', 'origin', capture_output=True, check=True).stdout.decode().strip() != LOCK['url']:
        raise ValueError(f'Unexpected source checkout in {src}')
    head = git('rev-parse', '--verify', 'HEAD', capture_output=True)
    if head.returncode:
        git('sparse-checkout', 'set', *TREES, check=True)
        git('fetch', '--depth=1', '--filter=blob:none', 'origin', LOCK['revision'], check=True)
        git('checkout', '--detach', 'FETCH_HEAD', check=True)
    elif head.stdout.decode().strip() != LOCK['revision']:
        raise ValueError(f'Use a fresh work directory for WebKit {LOCK["revision"]}')

    if not (src / 'WebKit.xcworkspace/contents.xcworkspacedata').is_file():
        raise ValueError(f'Incomplete WebKit checkout at {src}')
    # Do not reset a developer checkout or silently stack patches. The
    # tracked diff must be empty or exactly the one pinned by Ready.
    def diff():
        return git('diff', '--no-ext-diff', '--binary', '--full-index', 'HEAD', '--', *TREES, capture_output=True, check=True).stdout

    if not diff():
        git('apply', '--check', PATCH, check=True)
        git('apply', '--intent-to-add', PATCH, check=True)
    if diff() != PATCH.read_bytes():
        raise ValueError(f'Unexpected local WebKit changes in {src}. Use a fresh work directory.')
    return src


def build(work, jobs, prepare_only=False):
    work.mkdir(parents=True, exist_ok=True)
    tmp = work / 'tmp'
    tmp.mkdir(exist_ok=True)
    os.environ['TMPDIR'] = str(tmp) + '/'
    src = prepare(work)
    if prepare_only:
        return
    root = src / 'WebKitBuild'
    products = root / 'Release'
    stamp = products / 'ready-webkit.json'
    stamp.unlink(missing_ok=True)
    subprocess.run(['xcrun', 'metal', '--version'], check=True)
    subprocess.run(['xcodebuild', '-workspace', 'WebKit.xcworkspace', '-scheme', 'Everything up to WebKit',
                    '-configuration', 'Release', '-destination', 'platform=macOS,arch=arm64',
                    '-derivedDataPath', root / 'DerivedData', '-jobs', str(jobs),
                    'SYMROOT=' + str(root), 'OBJROOT=' + str(root), 'ONLY_ACTIVE_ARCH=YES',
                    'CODE_SIGN_IDENTITY=-', 'COMPILER_INDEX_STORE_ENABLE=NO', 'DEBUG_INFORMATION_FORMAT=dwarf', 'build'],
                   cwd=src, check=True)
    stamp.write_text(json.dumps(fingerprint(), indent=2) + '\n')
    print(products)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--work', type=Path, required=True)
    parser.add_argument('--jobs', type=int, default=6)
    parser.add_argument('--prepare-only', action='store_true')
    args = parser.parse_args()
    build(args.work.resolve(), args.jobs, args.prepare_only)
