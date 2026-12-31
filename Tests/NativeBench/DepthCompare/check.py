#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""CPU translation tests plus an optional differential on the built-in Apple GPU."""
import argparse
import os
from pathlib import Path
import subprocess as sp
import tempfile

HERE = Path(__file__).resolve().parent
PROFILES = ("amd-780m-radv", "nvidia-pascal-linux", "nvidia-rtx50-linux")


def run(*args):
    sp.run(args, check=True)


def variants(source, calls, edge=False):
    # Derive all variants from the same unmodified MSL compilation. Change
    # only the word after the sampler. Refuse an unfamiliar AIR signature.
    text = (HERE / source).read_text()
    if edge:
        text = text.replace("float(id.z / 6)", "float(int(id.z / 6) - 2)").replace("0.4375f", "1.125f")
    Path(source).write_text(text)
    run("xcrun", "metal", "-std=metal3.1", "-O2", "-fno-fast-math", "-S", "-emit-llvm", source, "-o", "base.ll")
    original = Path("base.ll").read_text()
    lines = [line for line in original.splitlines() if "call " in line and any("@" + call + "(" in line for call in calls)]
    if len(lines) != len(calls):
        raise RuntimeError("Unexpected AIR call count")
    for word in (0, 1, 2):
        result = original
        for line in lines:
            marker = ", i32 1, <2 x float>"
            if line.count(marker) != 1 or "_sampler_t" not in line.split(marker)[0]:
                raise RuntimeError("Unexpected AIR operand layout")
            result = result.replace(line, line.replace(marker, f", i32 {word}, <2 x float>"))
        name = f"word{word}"
        Path(name + ".ll").write_text(result)
        run("xcrun", "metal-as", name + ".ll", "-o", name + ".air")
        run("xcrun", "metal-opt", "--air-verify", "--air-verification-level=full", "-disable-output", name + ".air")
        run("xcrun", "metallib", name + ".air", "-o", name + ".metallib")


def translate(cli, directory, entry, accepted):
    for profile in PROFILES:
        for word in (1, 0, 2):
            prefix = f"{profile}-{entry}-{word}"
            options = ["--function", "probe"] if entry == "probe" else [
                "--function", "full_triangle", "--fragment", entry, "--color-format", "0:R32Float"]
            p = sp.run([cli, f"word{word}.metallib", prefix + ".spv", "--profile", directory / (profile + ".json"),
                        *options, "--timeout-ms", "30000"], capture_output=True, text=True)
            result = p.stdout + p.stderr
            if word == 2 or (word == 0 and not accepted):
                if not p.returncode or f"OtherDepthWord({word})" not in result:
                    raise RuntimeError(f"Expected refusal of {prefix}: {result}")
                continue
            if p.returncode:
                raise RuntimeError(result)
            for ext in ([".spv"] if entry == "probe" else [".vert.spv", ".frag.spv"]):
                obj = Path(prefix + ext)
                run("spirv-val", "--target-env", "vulkan1.3", obj)
                if word == 0 and obj.read_bytes() != Path(f"{profile}-{entry}-1" + ext).read_bytes():
                    raise RuntimeError(f"SPIR-V changed for {obj}")
                if accepted and ext != ".vert.spv":
                    assembly = sp.check_output(["spirv-dis", obj], text=True)
                    opcode = "OpImageSampleDrefExplicitLod" if entry == "probe" else "OpImageSampleDrefImplicitLod"
                    if opcode not in assembly or "OpTypeImage %float 2D 1 1 0 1" not in assembly:
                        raise RuntimeError(f"Missing depth array comparison for {obj}")
        print(f"PASS {profile} {entry}", flush=True)


def apple(edge):
    run("xcrun", "clang++", "-std=c++17", "-fobjc-arc", "-O2", "-Wno-deprecated-declarations",
        "-framework", "Metal", "-framework", "Foundation", *(["-DEDGE=1"] if edge else []),
        HERE / "Check.mm", "-o", "Check")
    run("./Check")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("scratch", type=Path)
    parser.add_argument("translator", type=Path)
    parser.add_argument("profiles", type=Path)
    parser.add_argument("--apple", action="store_true", help="also run on the built-in Apple GPU")
    args = parser.parse_args()
    tool, profiles = args.translator.resolve(), args.profiles.resolve()
    args.scratch.mkdir(parents=True, exist_ok=True)
    root = Path(tempfile.mkdtemp(prefix="depth.", dir=args.scratch.resolve()))
    print("Work directory", root, flush=True)
    for folder in ("tmp", "home", "modules", "base", "edge", "other"):
        (root / folder).mkdir()
    os.environ.update(HOME=str(root / "home"), CFFIXED_USER_HOME=str(root / "home"),
                      TMPDIR=str(root / "tmp") + "/", CLANG_MODULE_CACHE_PATH=str(root / "modules"))
    os.chdir(root / "base")
    probes = ["air.sample_compare_depth_2d_array.f32"] * 2
    variants("DepthArray.metal", probes)
    for name in ("probe", "implicit_compare"):
        translate(tool, profiles, name, True)
    if args.apple:
        apple(False)
        os.chdir(root / "edge")
        variants("DepthArray.metal", probes, edge=True)
        apple(True)
    os.chdir(root / "other")
    variants("Controls.metal", ["air.sample_depth_2d_array.f32", "air.sample_compare_depth_2d.f32",
                                "air.gather_compare_depth_2d_array.f32", "air.sample_compare_depth_2d_array_grad.f32"])
    for name in ("plain", "single", "gathered", "gradient"):
        translate(tool, profiles, name, False)
