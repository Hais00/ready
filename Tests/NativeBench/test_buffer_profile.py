#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Check frontend per-buffer traces with the recording-only Metal transport."""
import argparse
from collections import defaultdict
import os
from pathlib import Path
import struct
import subprocess
import tempfile


def verify(trace, handles):
    shared, managed, external, external_length, heap, member = handles
    external_pointer = 1 << 2
    reported_pages = 1 << 5
    no_shadow = 1 << 6
    unknown = (1 << 64) - 1
    # Metadata: heap, logical length, flags including storage mode.
    # Counters: changed bytes, uploaded bytes including gaps, span count.
    expected = {
        shared: [(0, 8193, 0, 0, 0, 0), (0, 8193, 0, 4, 4101, 1), (0, 8193, 0, 2, 2, 2), (0, 8193, 0, 0, 0, 0)],
        managed: [(0, 8193, 1 | reported_pages, 2, 36, 1), (0, 8193, 1 | reported_pages, 0, 0, 0)],
        external: [
            (0, external_length, external_pointer | no_shadow, unknown, external_length, 1),
            (0, external_length, external_pointer, 1, 1, 1),
        ],
        member: [(heap, 257, 0, 1, 1, 1)],
    }
    metadata, counters = {}, {}
    for kind, start, end, handle, b, c, d, thread in struct.iter_unpack("<8Q", trace):
        if kind not in (40, 41):
            continue
        if not (0 < start <= end and thread):
            raise AssertionError(f"Invalid timestamps or thread on buffer trace kind {kind}")
        table = metadata if kind == 40 else counters
        key = (handle, start, end, thread)
        if key in table:
            raise AssertionError(f"Duplicate buffer trace for kind {kind}, key {key}")
        table[key] = (b, c, d)
    if metadata.keys() != counters.keys():
        raise AssertionError("Buffer trace metadata and counter rows do not pair")
    actual = defaultdict(list)
    for key in sorted(metadata):
        handle, _, _, _ = key
        actual[handle].append(metadata[key] + counters[key])
    if actual != expected:
        raise AssertionError(f"Unexpected buffer statistics.\nExpected: {expected}\nActual: {dict(actual)}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("scratch", type=Path)
    args = parser.parse_args()
    scratch = args.scratch.resolve()
    scratch.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="buffer-profile.", dir=scratch) as work:
        env = dict(os.environ, READY_NATIVE_PROFILE_DIR=work, READY_NATIVE_PROFILE_DETAIL="1",
                   READY_TEST_BUFFER_PROFILE="1")
        command_test = Path(__file__).with_name("test_commands.sh")
        output = subprocess.check_output([command_test, scratch], env=env, text=True)
        marker, *handles = output.strip().split()
        if marker != "buffer-profile" or len(handles) != 6:
            raise AssertionError(f"Unexpected recording fixture output: {output!r}")
        traces = list(Path(work).glob("metal-*.rnp"))
        if len(traces) != 1:
            raise AssertionError(f"Expected one Metal profile, got {len(traces)}")
        verify(traces[0].read_bytes(), tuple(map(int, handles)))
    print("Buffer profile passed: clean, sparse, managed, no-copy and heap-backed snapshots.")


if __name__ == "__main__":
    main()
