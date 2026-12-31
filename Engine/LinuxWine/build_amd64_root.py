#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Prepare the Debian amd64 base root of the Linux Wine: the pinned Debian image and its Vulkan loader.

Nothing in it is executed. build_tls.py then adds the TLS and client libraries in a new directory.
"""
import argparse
import io
import json
from pathlib import Path
import subprocess
import tarfile
import tempfile

from build_tls import HERE, obtain, sha

REGISTRY = "https://registry-1.docker.io/v2/library/debian/blobs/"
TOKEN = "https://auth.docker.io/token?service=registry.docker.io&scope=repository:library/debian:pull"


def layer(record, cache, download):
    kind, digest = record["layer"].split(":")
    if kind != "sha256" or not record["image"].startswith("docker.io/library/debian:"):
        raise ValueError("Unexpected Debian image")
    target = cache / f"debian-amd64-{digest[:12]}.tar.gz"
    if not target.exists() and download:
        curl = ["curl", "--fail", "--silent", "--show-error", "--location", "--proto", "=https",
                "--proto-redir", "=https", "--retry", "2", "--max-time", "900"]
        token = json.loads(subprocess.check_output([*curl, TOKEN]))["token"]  # anonymous, for this public image only
        with tempfile.TemporaryDirectory(dir=cache) as tmp:
            partial = Path(tmp) / "download"
            # curl drops the header when the registry sends it on to its storage host.
            subprocess.run([*curl, "--header", "@-", REGISTRY + record["layer"], "-o", partial],
                           input=f"Authorization: Bearer {token}\n".encode(), check=True)
            if sha(partial) != digest:
                raise ValueError("Incorrect Debian layer digest")
            partial.replace(target)
    if target.is_symlink() or not target.is_file() or sha(target) != digest:
        raise ValueError(f"Missing or incorrect Debian layer {target.name}")
    return target


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cache", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True, help="new directory for the Linux root")
    parser.add_argument("--download", action="store_true", help="allow downloads of the missing pinned files")
    args = parser.parse_args()
    output = args.output.absolute()
    if output.exists() or output.is_symlink():
        parser.error("Choose a new directory for the guest root")
    spec = json.loads((HERE / "source.json").read_text())
    args.cache.mkdir(parents=True, exist_ok=True)
    output.parent.mkdir(parents=True, exist_ok=True)
    base = layer(spec["testRoot"], args.cache, args.download)
    packages = [obtain(record, args.cache, args.download) for record in spec["testVulkanLoader"].values()]
    with tempfile.TemporaryDirectory(prefix=".ready-root-", dir=output.parent) as tmp:
        root = Path(tmp) / "root"
        root.mkdir()
        with tarfile.open(base, "r:gz") as tar:
            tar.extractall(root, filter="tar")
        for package in packages:
            data = subprocess.check_output(["/usr/bin/ar", "-p", package, "data.tar.xz"])
            with tarfile.open(fileobj=io.BytesIO(data), mode="r:xz") as tar:
                tar.extractall(root, filter="tar")
        root.rename(output)
    print(output)


if __name__ == "__main__":
    main()
