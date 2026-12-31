#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Build a standalone local comparison. Do not execute or import upstream Python."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile
from urllib.request import urlopen

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
FLOPS_REV = "3dbd0a232f5ad12c97daccf5d08f83a7a16b1828"
FLOPS = f"https://raw.githubusercontent.com/fangde/metal-gpu-bench/{FLOPS_REV}/"
FLOPS_README = "7c8e85564f747e7d0ad06577c39a6e8ca4f651c1a65620d9986ce77ab0c30c1c"
FLOPS_FILE = "8b089fa6f8b7e757cc9e5fc6d5c54778109dba085d16940e4bd4406d44488e4e"
FLOPS_SOURCE = "f4e22db68a0023fcd897da501be4e1ded590d8f1cb5e1a37d3f6c1612ea5c41d"
GRID_REV = "37a702cf264bbd6764dfc5f717a5bd5bfeff4921"
GRID_FILE = "ce270b9771c97d7281c1303adc302e91df1bfd7e49fce2cc4be366e3cc78c52d"


def sha(data):
    return hashlib.sha256(data).hexdigest()


def verified(name, digest, checkout):
    if checkout:
        data = (checkout / name).read_bytes()
    else:
        with urlopen(FLOPS + name, timeout=30) as reply:
            data = reply.read(1024 * 1024)
    if sha(data) != digest:
        raise SystemExit(f"Unexpected SHA-256 for {name}")
    return data


def kernel(checkout):
    readme = verified("README.md", FLOPS_README, checkout)
    if not re.search(rb"^## License\s+MIT\s*\Z", readme, re.M):
        raise SystemExit("Expected the MIT declaration in the pinned metal-gpu-bench README")
    source = verified("gpu_bench/bench_flops.py", FLOPS_FILE, checkout)
    match = re.search(rb'_FP32_FLOPS_TMPL\s*=\s*Template\("""(.*?)"""\)', source, re.S)
    code = match.group(1).replace(b"$iters", b"4096") if match else b""
    if sha(code) != FLOPS_SOURCE:
        raise SystemExit("Unexpected FP32 shader template")
    return code


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("out", type=Path, help="dedicated scratch directory outside the Ready checkout")
    parser.add_argument("--metal-gpu-bench", type=Path, help="offline fangde/metal-gpu-bench checkout")
    parser.add_argument("--triangle-checkout", type=Path,
                        help="optional authorized local ctsilva/triangle-rendering-benchmarks checkout")
    args = parser.parse_args()
    out = args.out.resolve()
    if out == Path("/") or out == ROOT or ROOT in out.parents:
        parser.error("Choose a scratch directory outside the Ready checkout")
    out.mkdir(parents=True, exist_ok=True)
    env = dict(os.environ, TMPDIR=str(out), CLANG_MODULE_CACHE_PATH=str(out / "modules"))
    env.pop("READY_NATIVE_GPU_FD", None)
    if args.triangle_checkout:
        checkout = args.triangle_checkout.resolve()
        if ROOT == checkout or ROOT in checkout.parents:
            parser.error("The optional triangle checkout must be outside Ready")
        # No upstream license declaration at GRID_REV. Never fetch this input.
        grid = verified("Shaders.metal", GRID_FILE, checkout)
        origin = "ctsilva/triangle-rendering-benchmarks@" + GRID_REV
    else:
        grid = (HERE / "Grid.metal").read_bytes()
        origin = "Ready Grid.metal"

    def run(*cmd):
        subprocess.run(["xcrun", *cmd], check=True, cwd=work, env=env)

    with tempfile.TemporaryDirectory(dir=out, prefix="native-bench-") as stage:
        work = Path(stage)
        for name, shader in [("fp32", kernel(args.metal_gpu_bench)), ("triangle", grid)]:
            (work / f"{name}.metal").write_bytes(shader)
            run("metal", "-std=metal3.0", "-O2", "-c", f"{name}.metal", "-o", f"{name}.air")
            run("metallib", f"{name}.air", "-o", f"{name}.metallib")
        native = ROOT / "NativeEmbedding"
        run("clang", "-fobjc-arc", "-fblocks", "-std=gnu11", "-O2", "-arch", "arm64",
            "-mmacosx-version-min=14.0", "-Wno-deprecated-declarations", "-I", native,
            "-I", ROOT / "Sources/ReadyHostedView/include", "-framework", "Foundation",
            "-framework", "Metal", "-framework", "QuartzCore", HERE / "Bench.m",
            native / "ReadyNativeMetal.m", native / "ReadyNativeTransport.c",
            native / "ReadyNativeShare.c", native / "ReadyNativeTrack.c", "-o", "bench")
        products = ["bench", "fp32.metallib", "triangle.metallib"]
        provenance = {
            "fp32": {"project": "fangde/metal-gpu-bench@" + FLOPS_REV, "license": "MIT",
                     "kernel_sha256": FLOPS_SOURCE, "iterations": 4096},
            "grid": {"origin": origin, "source_sha256": sha(grid)},
            "sha256": {name: sha((work / name).read_bytes()) for name in products}
        }
        (work / "sources.json").write_text(json.dumps(provenance, indent=2) + "\n")
        for name in products + ["sources.json"]:
            os.replace(work / name, out / name)
    print(f"Built {out / 'bench'} ({origin})")


if __name__ == "__main__":
    main()
