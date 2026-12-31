#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Build ReadyXbox.framework from the pinned commit of its fork.

The sources go to Build/ReadyXbox/source, where Package.swift finds the Swift binding, and the framework
to Build/ReadyXbox/darwin-arm64 or READY_XBOX_FRAMEWORK_DIR. A build of the pinned commit is not repeated.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile
import tempfile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
sys.path.insert(0, str(HERE.parent))
from download import download  # noqa: E402

PINS = json.loads((HERE / "source.json").read_text())
WORK = ROOT / "Build/ReadyXbox"
SOURCE = WORK / "source"
OUTPUT = Path(os.environ.get("READY_XBOX_FRAMEWORK_DIR") or WORK / "darwin-arm64").resolve()
RECEIPT = "ready-xbox.json"


def built_commit(output=OUTPUT):
    """The commit of a finished build, or None."""
    receipt = output / RECEIPT
    framework = output / "ReadyXbox.framework/ReadyXbox"
    return json.loads(receipt.read_text())["commit"] if receipt.is_file() and framework.is_file() else None


def is_current():
    commit = PINS["ready_xbox"]["commit"]
    stamp = SOURCE / ".ready-commit"
    return built_commit() == commit and stamp.is_file() and stamp.read_text().strip() == commit


def archive(name):
    pin = PINS[name]
    path = WORK / "downloads" / f"{name}-{pin.get('commit') or pin['ref']}.tar.gz"
    if not path.is_file():
        download(pin["source_url"], path)
    if hashlib.sha256(path.read_bytes()).hexdigest() != pin["sha256"]:
        raise SystemExit(f"{path} does not match the SHA-256 in {HERE / 'source.json'}")
    return path


def unpack(name, destination, stamp=None):
    """Replace DESTINATION with the one folder of the archive."""
    with tempfile.TemporaryDirectory(dir=WORK) as temporary:
        with tarfile.open(archive(name)) as tar:
            tar.extractall(temporary, filter="data")
        folder, = Path(temporary).iterdir()
        if stamp:
            (folder / ".ready-commit").write_text(stamp + "\n")
        if destination.exists():
            shutil.rmtree(destination)
        folder.rename(destination)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--test", action="store_true", help="also run the tests of the engine and of the binding")
    arguments = parser.parse_args()
    commit = PINS["ready_xbox"]["commit"]
    if not is_current():
        WORK.mkdir(parents=True, exist_ok=True)
        unpack("ready_xbox", SOURCE, commit)
        unpack("nlohmann_json", WORK / "json")
        shutil.rmtree(OUTPUT / "ReadyXbox.framework", ignore_errors=True)
        (OUTPUT / RECEIPT).unlink(missing_ok=True)
        subprocess.run(["cmake", "-S", SOURCE, "-B", OUTPUT, "-DCMAKE_BUILD_TYPE=Release",
                        f"-DREADY_XBOX_JSON_INCLUDE={WORK / 'json/include'}",
                        f"-DREADY_XBOX_JSON_LICENSE={WORK / 'json/LICENSE.MIT'}"], check=True)
        # The files of an archive have the time of their commit, so an older one would not look changed.
        subprocess.run(["cmake", "--build", OUTPUT, "--clean-first", "--parallel", "4"], check=True)
        (OUTPUT / RECEIPT).write_text(json.dumps({"commit": commit}) + "\n")
    if arguments.test:
        subprocess.run(["ctest", "--test-dir", OUTPUT, "--output-on-failure"], check=True)
        subprocess.run(["swift", "test", "--package-path", SOURCE / "Bindings/Swift", "--jobs", "2"],
                       env=dict(os.environ, READY_XBOX_FRAMEWORK_DIR=str(OUTPUT)), check=True)
    print(f"ReadyXbox {commit[:12]}: {OUTPUT / 'ReadyXbox.framework'}")


if __name__ == "__main__":
    main()
