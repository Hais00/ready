#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Prepare a small AArch64 Debian root for the offline LKD probe on macOS."""

import argparse
from concurrent.futures import ThreadPoolExecutor
import io
import json
import os
from pathlib import Path, PurePosixPath
import posixpath
import shutil
import subprocess
import tarfile
import tempfile

from build_tls import HERE, obtain


LOCK = HERE / "arm64/debian.json"
LIBDIRS = {"lib/aarch64-linux-gnu", "usr/lib/aarch64-linux-gnu"}
TOOLS = {"bin/dash", "bin/echo", "bin/uname", "bin/true", "bin/sh"}
DATA = ("etc/fonts/", "usr/share/fontconfig/", "usr/share/fonts/", "usr/share/X11/",
        "usr/share/alsa/", "usr/share/libdrm/", "usr/share/zoneinfo/Etc/")


def select(path, package):
    name = str(path)
    if name in TOOLS or name == "lib/ld-linux-aarch64.so.1":
        return True
    if str(path.parent) in LIBDIRS and (".so." in path.name or path.name.endswith(".so")):
        return True
    return name == f"usr/share/doc/{package}/copyright" or name.startswith(DATA)


def unpack(package, archive, root, links):
    data = subprocess.check_output(["/usr/bin/ar", "-p", archive, "data.tar.xz"])
    with tarfile.open(fileobj=io.BytesIO(data), mode="r:xz") as tar:
        for entry in tar:
            path = PurePosixPath(entry.name)
            if path.is_absolute() or ".." in path.parts:
                raise ValueError(f"Bad package path in {package}")
            if entry.isdir() or not select(path, package):
                continue
            name = str(path)
            dest = root / path
            if dest.exists() or name in links:
                raise ValueError(f"Duplicate guest path {name}")
            dest.parent.mkdir(parents=True, exist_ok=True)
            if entry.issym():
                # No host links are followed during extraction. Only link to
                # selected regular files inside the completed root.
                target = posixpath.normpath(posixpath.join(str(path.parent), entry.linkname)).lstrip("/")
                if ".." in PurePosixPath(target).parts:
                    raise ValueError(f"Bad link in {package}")
                links[name] = target
            elif entry.isfile():
                with tar.extractfile(entry) as source, dest.open("xb") as out:
                    shutil.copyfileobj(source, out)
                dest.chmod(0o755 if entry.mode & 0o111 else 0o644)
            else:
                raise ValueError(f"Unexpected member {name}")


def prepare(root, archives):
    for d in ("tmp", "dev/shm", "proc", "sys", "run", "usr/bin"):
        (root / d).mkdir(parents=True, exist_ok=True)
    links = {}
    for package, archive in archives.items():
        unpack(package, archive, root, links)
    # The Debian GCC runtime packages share gcc-12-base's notice.
    for package in ("libgcc-s1", "libstdc++6"):
        dest = root / f"usr/share/doc/{package}/copyright"
        dest.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(root / "usr/share/doc/gcc-12-base/copyright", dest)
    for package in archives:
        if not (root / f"usr/share/doc/{package}/copyright").is_file():
            raise ValueError(f"Missing package notice for {package}")
    for tool in TOOLS:
        links["usr/" + tool] = tool
    for name, target in links.items():
        seen = set()
        while target in links:
            if target in seen:
                raise ValueError(f"Circular guest link {name}")
            seen.add(target)
            target = links[target]
        if not (root / target).is_file():
            raise ValueError(f"Missing guest link target {name} -> {target}")
        link = root / name
        link.symlink_to(os.path.relpath(root / target, link.parent))
    shutil.copyfile(LOCK, root / "usr/share/doc/ready-arm64.json")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cache", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True, help="new directory for the Linux root")
    parser.add_argument("--download", action="store_true", help="allow downloads of missing pinned Debian packages")
    args = parser.parse_args()
    output = args.output.absolute()
    if output.exists() or output.is_symlink():
        parser.error("Choose a new directory for the guest root")
    packages = json.loads(LOCK.read_text())["packages"]
    args.cache.mkdir(parents=True, exist_ok=True)
    output.parent.mkdir(parents=True, exist_ok=True)
    with ThreadPoolExecutor(max_workers=4) as pool:
        archives = dict(zip(packages, pool.map(lambda record: obtain(record, args.cache, args.download),
                                               packages.values()), strict=True))
    with tempfile.TemporaryDirectory(dir=output.parent) as tmp:
        stage = Path(tmp) / "root"
        prepare(stage, archives)
        stage.rename(output)
    print(output)


if __name__ == "__main__":
    main()
