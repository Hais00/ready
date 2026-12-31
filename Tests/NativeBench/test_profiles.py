#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Compile original Ready Metal workloads against recorded GPU capabilities.

Offline. Never opens a device. Validates the emitted SPIR-V, not driver
execution, timing or the behavior of another model in the same family.
"""
from pathlib import Path
import argparse
import hashlib
import json
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
PIN = json.loads((ROOT / "Engine/NativeGames/source.json").read_text())
PROFILES = ("nvidia-rtx50-linux", "nvidia-rtx5080-laptop", "nvidia-pascal-linux", "amd-780m-radv")


def metallib(source, temp):
    air = temp / (source.stem + ".air")
    library = temp / (source.stem + ".metallib")
    subprocess.run(["xcrun", "metal", "-std=metal3.0", "-O2", "-c", source, "-o", air], check=True)
    subprocess.run(["xcrun", "metallib", air, "-o", library], check=True)
    return library


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--checkout", type=Path, required=True, help="Local Git checkout of pinned metal2vulkan")
    parser.add_argument("--compiler", type=Path, required=True, help="metal2vulkan CLI built with the cli feature")
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--fp32", type=Path, help="Optional fp32.metallib produced by Tests/NativeBench/build.py")
    args = parser.parse_args()
    validator = shutil.which("spirv-val")
    if not validator:
        parser.error("spirv-val is required")
    root = args.output.resolve()
    root.mkdir(exist_ok=True, parents=True)
    checks = []
    with tempfile.TemporaryDirectory(dir=root) as tmp:
        temp = Path(tmp)
        basic = metallib(ROOT / "Engine/NativeGames/tests/Probe.metal", temp)
        grid = metallib(ROOT / "Tests/NativeBench/Grid.metal", temp)
        pattern = metallib(ROOT / "Tests/NativeHosted/Benchmark.metal", temp)
        sampling = metallib(ROOT / "Tests/NativeBench/Sampling.metal", temp)
        dirty = metallib(ROOT / "Engine/NativeGames/DirtyPages.metal", temp)
        heap = metallib(ROOT / "Tests/NativeBench/Heap.metal", temp)
        cases = [(basic, "ready_transform", None, False),
                 (basic, "ready_quad", "ready_gradient", False),
                 (grid, "ready_grid", "ready_sample", True),
                 (pattern, "ready_bench_triangle", "ready_bench_pattern", False),
                 (sampling, "ready_sample_compute", None, False),
                 (sampling, "ready_parallel_vertex", "ready_parallel_color", False),
                 (dirty, "ready_dirty_pages", None, False),
                 (heap, "ready_heap_pages", None, False)]
        if args.fp32:
            cases.append((args.fp32.resolve(), "fp32_flops", None, False))
        for name in PROFILES:
            rel = f"crates/metal2vulkan-validation/profiles/{name}.json"
            profile = temp / (name + ".json")
            profile.write_bytes(subprocess.check_output(
                ["git", "-C", args.checkout, "show", PIN["revision"] + ":" + rel]))
            details = json.loads(profile.read_text())
            print(name, list(details["profiles"]), flush=True)
            total = 0
            for library, first, fragment, depth in cases:
                stem = name + "-" + first
                target = temp / (stem + ".spv")
                command = [args.compiler.resolve(), library, target, "--profile", profile,
                           "--function", first, "--timeout-ms", "120000", "--emit-meta", temp / (stem+".json")]
                if fragment:
                    command.extend(["--fragment", fragment, "--color-format", "0:BGRA8Unorm"])
                if depth:
                    command.extend(["--depth-format", "Depth32Float"])
                subprocess.run(command, cwd=temp, check=True, stdout=subprocess.DEVNULL)
                for suffix in ((".vert.spv", ".frag.spv") if fragment else (".spv",)):
                    module = temp / (stem + suffix)
                    subprocess.run([validator, "--target-env", "vulkan1.3", module], check=True)
                    total += 1
                    checks.append({"profile": name, "module": module.name, "sha256":
                                   hashlib.sha256(module.read_bytes()).hexdigest()})
            print(f"{name} passed {total} modules", flush=True)
    (root / "verification.json").write_text(json.dumps({"revision": PIN["revision"], "checks": checks},
                                                      sort_keys=True, indent=2) + "\n")


if __name__ == "__main__":
    main()
