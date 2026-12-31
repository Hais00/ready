#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Build a native Apple Silicon CPU engine for AArch64 Linux programs on LKD."""

import argparse
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import tarfile
import tempfile

from build_host import HERE, git, pinned_checkout, stage_network


def apply_overlays(tree, recipe):
    for name, digest in recipe["patches"].items():
        patch = HERE / "patches" / name
        if sha256(patch) != digest:
            raise SystemExit(f"Unexpected digest for {name}")
        subprocess.run(["git", "apply", "--whitespace=error-all", patch], cwd=tree, check=True)


def stage_engine(work, recipe):
    sources = work / "dynarmic"
    pinned_checkout(sources, recipe)
    if git(sources, "status", "--porcelain"):
        raise SystemExit("Use an unmodified pinned checkout of Dynarmic")
    key = hashlib.sha256(json.dumps(recipe).encode()).hexdigest()[:16]
    target = work / ("dynarmic-" + key)
    if not target.is_dir():
        with tempfile.TemporaryDirectory(dir=work) as temp:
            tree = Path(temp) / "source"
            shutil.copytree(sources, tree, symlinks=True, ignore=shutil.ignore_patterns(".git"))
            apply_overlays(tree, recipe)
            tree.rename(target)
    return target


def stage(sources, output, lock):
    # This profile has a different Linux userspace ABI. Never share patched
    # source or objects with the Wine/FEX host.
    recipe = lock["arm64"]
    identity = {"host": lock["host"], "arm64": recipe, "builder": sha256(Path(__file__))}
    stamp = output / "source.json"
    if stamp.is_file() and json.loads(stamp.read_text()) == identity:
        return
    if output.exists():
        raise SystemExit("Unexpected ARM64 source stage. Use a new work directory.")
    with tempfile.TemporaryDirectory(dir=output.parent) as temp:
        target = Path(temp) / "stage"
        target.mkdir()
        shutil.copytree(sources / "lkd", target / "lkd", symlinks=True,
                        ignore=shutil.ignore_patterns("build", "build.configure.log"))
        for name in ("include/LkdLoader.h", "src/LkdLoader.cpp", "src/LkdShim.c"):
            dest = target / "fexdarwin" / name
            dest.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(sources / "fexdarwin" / name, dest)
        apply_overlays(target, recipe)
        stage_network(target / "lkd", lock["host"])
        (target / stamp.name).write_text(json.dumps(identity, indent=2) + "\n")
        target.rename(output)


def sha256(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def obtain(path, url, digest):
    if not path.exists():
        with tempfile.TemporaryDirectory(dir=path.parent) as tmp:
            partial = Path(tmp) / "download"
            subprocess.run(["curl", "--fail", "--silent", "--show-error", "--location", "--proto", "=https",
                            "--proto-redir", "=https", "--retry", "2", url, "-o", partial], check=True)
            if sha256(partial) != digest:
                raise SystemExit(f"Unexpected digest for {path.name}")
            partial.rename(path)
    if path.is_symlink() or not path.is_file() or sha256(path) != digest:
        raise SystemExit(f"Unexpected local input {path.name}")
    return path


def boost_headers(work, lock, archive):
    dest = work / ("boost-" + lock["sha256"][:16])
    if (dest / "boost/version.hpp").is_file():
        return dest
    with tempfile.TemporaryDirectory(dir=work) as temp:
        if not archive:
            archive = obtain(work / "boost_1_88_0.tar.bz2", lock["url"], lock["sha256"])
        if sha256(archive) != lock["sha256"]:
            raise SystemExit("Boost archive checksum mismatch")
        with tarfile.open(archive, "r:bz2") as src:
            for entry in src:
                if entry.name.startswith("boost_1_88_0/boost/") or entry.name == "boost_1_88_0/LICENSE_1_0.txt":
                    src.extract(entry, temp, filter="data")
        (Path(temp) / "boost_1_88_0").rename(dest)
    return dest


def write_notices(output, lkd, engine, boost, loader_license, lock):
    shutil.copyfile(lkd / "LICENSE", output / "ready-lkd-arm64.LICENSE")
    notices = output / "ready-lkd-arm64.NOTICE"
    with notices.open("w") as stream:
        stream.write("Ready Linux AArch64 diagnostic host. GPL-3.0-only.\n"
                     "Ready modifications, 2026. AArch64 ELF, Linux ABI, task isolation, "
                     "shared memory and ARM64 CPU support. See Engine/LinuxWine for build sources.\n")
        for path in [lkd / "NOTICE", lkd / "lkd/NOTICE", *sorted((lkd / "lkd/src").rglob("NOTICE"))]:
            stream.write(f"\n{path.relative_to(lkd)}\n{path.read_text()}\n")
        stream.write(f"\nfexdarwin loader (MIT)\n{loader_license.read_text()}\n")
        stream.write(f"\nDynarmic\n{(engine / 'LICENSE.txt').read_text()}\n")
        for name in lock["arm64"]["engine"]["bundled"]:
            path = engine / "externals" / name / ("LICENSE.rst" if name == "fmt" else "LICENSE")
            stream.write(f"\n{path.relative_to(engine)}\n{path.read_text()}\n")
        stream.write(f"\nBoost\n{(boost / 'LICENSE_1_0.txt').read_text()}\n")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--work", type=Path, required=True, help="source and object cache")
    parser.add_argument("--output", type=Path, required=True, help="directory for the signed host")
    parser.add_argument("--boost-archive", type=Path, help="optional local copy of the pinned Boost tarball")
    parser.add_argument("--jobs", type=int, default=4, choices=range(1, 17), metavar="N")
    args = parser.parse_args()
    lock = json.loads((HERE / "source.json").read_text())
    work = args.work.resolve()
    sources = work / "voile-lkd" / lock["host"]["commit"]
    pinned_checkout(sources, lock["host"])
    if git(sources, "status", "--porcelain", "--", "lkd", "fexdarwin"):
        parser.error("Use an unmodified pinned checkout of the Linux host")
    for recipe in (lock["arm64"], lock["arm64"]["engine"]):
        for name, expected in recipe["patches"].items():
            if sha256(HERE / "patches" / name) != expected:
                parser.error(f"Digest mismatch for {name}")
    engine = stage_engine(work, lock["arm64"]["engine"])
    boost = boost_headers(work, lock["arm64"]["boost"], args.boost_archive)
    loader_license = obtain(work / "loader-MIT.txt",
                            "https://raw.githubusercontent.com/metalsharp/MetalSharp-Wine/"
                            + lock["host"]["fexSubmodule"] + "/LICENSE", lock["arm64"]["loaderLicenseSHA256"])
    build_id = hashlib.sha256((json.dumps(lock["arm64"]) + json.dumps(lock["host"]) +
                               sha256(Path(__file__))).encode()).hexdigest()[:16]
    base = work / ("arm64-" + build_id)
    base.mkdir(parents=True, exist_ok=True)
    source = base / "source"
    stage(sources, source, lock)
    # Keep the JIT objects across changes to the (separately staged) LKD patch.
    build = work / "native-build"
    configuration = [
        "cmake", "-S", str(HERE / "arm64"), "-B", str(build), "-G", "Ninja",
        "-DCMAKE_BUILD_TYPE=Release", "-DCMAKE_C_COMPILER=/usr/bin/clang",
        "-DCMAKE_CXX_COMPILER=/usr/bin/clang++",
        "-DCMAKE_POLICY_DEFAULT_CMP0167=OLD", "-DCMAKE_POLICY_VERSION_MINIMUM=3.10",
        f"-DBOOST_ROOT={boost}", "-DBoost_NO_SYSTEM_PATHS=ON", f"-DDYNARMIC_SOURCE={engine}",
        f"-DLKD_SOURCE={source}",
    ]
    targets = ["ready-lkd-arm64"]
    # Explicit reconfiguration regenerates Dynarmic's Mach interface files.
    # Let Ninja track changes to the project's CMake files on ordinary builds.
    stamp = build / "ready-configuration.json"
    if not ((build / "build.ninja").exists() and (build / "CMakeCache.txt").exists()
            and stamp.exists() and stamp.read_text() == json.dumps(configuration)):
        subprocess.run(configuration, check=True)
        stamp.write_text(json.dumps(configuration))
    subprocess.run(["cmake", "--build", build, "-j", str(args.jobs), "--target", *targets], check=True)
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output) as temp:
        for name in targets:
            exe = Path(temp) / name
            shutil.copy2(build / name, exe)
            subprocess.run(["codesign", "--force", "--sign", "-", "--timestamp=none", exe], check=True)
            subprocess.run(["codesign", "--verify", "--strict", exe], check=True)
        write_notices(Path(temp), sources, engine, boost, loader_license, lock)
        receipt = {"host": lock["host"], "arm64": lock["arm64"], "sha256": sha256(Path(temp) / targets[0])}
        (Path(temp) / "ready-lkd-arm64.json").write_text(json.dumps(receipt, indent=2) + "\n")
        for name in ("ready-lkd-arm64.LICENSE", "ready-lkd-arm64.NOTICE", "ready-lkd-arm64.json", *targets):
            new, old = Path(temp) / name, output / name
            if old.is_symlink() or not old.is_file() or sha256(old) != sha256(new):
                new.replace(old)
    print(output / "ready-lkd-arm64")


if __name__ == "__main__":
    main()
