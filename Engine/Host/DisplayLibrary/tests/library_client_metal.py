#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Standalone offline test with the real offscreen Qt client and a synthetic owner."""

import argparse
from pathlib import Path
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[4] / "Scripts"))
from test_library_process import DISPLAY, TESTS, compile_client, invoke


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--qt", required=True, type=Path)
    parser.add_argument("--vulkan-headers", required=True, type=Path)
    args = parser.parse_args()
    headers = args.vulkan_headers.resolve(strict=True)
    if headers.name != "include":
        parser.error("Use the Ready Vulkan SDK include directory")
    with tempfile.TemporaryDirectory(prefix="ready-library-metal-", dir="/private/tmp") as tmp:
        work = Path(tmp)
        client = compile_client(work, args.qt.resolve(strict=True), headers.parent)
        owner = work / "ReadyEngine"
        invoke(work, ["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
                      "-framework", "CoreFoundation", "-framework", "Security",
                      TESTS / "library_client_metal.cpp", DISPLAY / "ReadyLibraryChannel.cpp", "-o", owner])
        invoke(work, ["codesign", "--verify", "--strict", owner])
        try:
            invoke(work, [client], run=True, timeout=5)
        except subprocess.CalledProcessError as error:
            if error.returncode != 1 or "Missing library client argument" not in error.stderr:
                raise
        else:
            raise RuntimeError("The helper accepted a standalone launch")
        result = invoke(work, [owner, client, DISPLAY / "ReadyLibrary.qml", work], run=True, timeout=35)
        print(result.stdout.strip())


if __name__ == "__main__":
    main()
