#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Prepare the pinned upstream Wine 11.20 source with the standalone MSync port."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[1]
PATCH = ROOT / 'Scripts/patches/wine-11.20-msync-42001e6.patch'
PATCH_SHA256 = 'ab58c8b6183475dafd765b059687dd350734abe0149a10cc97cc49c26dff74e7'
SOURCE_SHA256 = 'eac8ca448f9c0087f963026b4dc276d1e2b7fbb64056edc093e59bbb7e56fe28'
PATCH_COMMIT = '42001e620b940da94bbdd8bdaa20b1432e6f976e'
GENERATED = ('include/wine/server_protocol.h', 'server/request_handlers.h', 'server/request_trace.h')
STAMP = '.ready-msync-source.json'
TRANSFORM = ('server/msync.c', 'dlls/ntdll/unix/msync.c', 'server/protocol.def', *GENERATED)


def sha256(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def protocol_version(source):
    header = (source / GENERATED[0]).read_text()
    return int(re.search(r'^#define SERVER_PROTOCOL_VERSION (\d+)$', header, re.M)[1])


def manifest(source):
    return {
        'wineVersion': '11.20',
        'upstreamSourceArchiveSHA256': SOURCE_SHA256,
        'patchCommit': PATCH_COMMIT,
        'patchSHA256': PATCH_SHA256,
        'wireProtocol': protocol_version(source),
        'sources': {name: sha256(source / name) for name in TRANSFORM},
    }


def verify(source):
    if protocol_version(source) != 965 or json.loads((source / STAMP).read_bytes()) != manifest(source):
        raise RuntimeError('The prepared Wine MSync source differs from its manifest')


def verify_compatible_requests(original, updated):
    reply = re.compile(r'(struct get_inproc_sync_fd_reply\n\{\n'
                       r'    struct reply_header __header;\n'
                       r'    int           type;\n'
                       r'    unsigned int access;\n)\};')
    expected, changed = reply.subn(r'\g<1>    unsigned int shm_idx;\n    char __pad_20[4];\n};', original)
    expected = expected.replace('#define SERVER_PROTOCOL_VERSION 964', '#define SERVER_PROTOCOL_VERSION 965')
    if changed != 1 or updated != expected:
        raise RuntimeError('The MSync patch changes another request used by the bundled Wine modules')


def prepare(source, destination):
    if (source / 'VERSION').read_text().strip() != 'Wine version 11.20' or protocol_version(source) != 964:
        raise RuntimeError('The MSync patch requires the Wine 11.20 source with protocol 964')
    if sha256(PATCH) != PATCH_SHA256:
        raise RuntimeError('The pinned Wine MSync patch was modified')
    if destination.exists():
        verify(destination)
        return

    destination.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='.wine-msync-', dir=destination.parent) as temp:
        staging = Path(temp) / 'source'
        subprocess.run(['/bin/cp', '-cRp', str(source), str(staging)], check=True)
        # The donor used a newer protocol base. Regenerate the derived files from
        # our protocol.def so no donor-only wire requests enter Wine 11.20.
        exclusions = [f'--exclude={name}' for name in GENERATED]
        # Vendor lives inside the Ready checkout. Apply against the Wine tree,
        # even when Git is launched with Ready's Git environment.
        environment = dict(os.environ, GIT_CEILING_DIRECTORIES=str(staging.parent.resolve()))
        for key in ('GIT_DIR', 'GIT_WORK_TREE', 'GIT_INDEX_FILE'):
            environment.pop(key, None)
        subprocess.run(['git', 'apply', *exclusions, str(PATCH)], cwd=staging, env=environment, check=True)
        subprocess.run(['perl', 'tools/make_requests'], cwd=staging, check=True)
        verify_compatible_requests((source / GENERATED[0]).read_text(), (staging / GENERATED[0]).read_text())
        provenance = manifest(staging)
        (staging / STAMP).write_text(json.dumps(provenance, indent=2) + '\n')
        verify(staging)
        staging.rename(destination)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--source', type=Path, default=ROOT / 'Vendor/wine')
    parser.add_argument('--destination', type=Path, default=ROOT / 'Vendor/wine-11.20-msync')
    args = parser.parse_args()
    prepare(args.source.resolve(strict=True), args.destination.absolute())
