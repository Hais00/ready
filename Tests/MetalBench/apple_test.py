#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Run the pinned MetalBench development build, using only the integrated Apple GPU."""
import argparse
import fcntl
import hashlib
import json
import os
from pathlib import Path
import plistlib
import runpy
import socket
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
TEST = ROOT / "Tests/MetalBench"
ENGINE = ROOT / "Engine/NativeGames"


def run(*args, **kwargs):
    subprocess.run(args, check=True, **kwargs)


def output(*args, **kwargs):
    return subprocess.check_output(args, **kwargs)


def build_renderer(work):
    builder = runpy.run_path(str(ENGINE / "build.py"))
    env = dict(os.environ, CARGO_HOME=str(work / "cargo"), CARGO_TARGET_DIR=str(work / "target"),
               CARGO_PROFILE_RELEASE_STRIP="none", MACOSX_DEPLOYMENT_TARGET="11.0")
    with (work / ".ready-native.lock").open("a") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        stage = builder["stage_source"](work)
        compiled = output("cargo", "test", "--lib", "--release", "--locked", "--no-run",
                          "--message-format=json", "-j", "4", cwd=stage, env=env)
    records = (json.loads(row) for row in compiled.splitlines())
    binaries = [item["executable"] for item in records if item.get("executable") and
                item.get("target", {}).get("name") == "ready_native_metal"]
    if len(binaries) != 1:
        raise RuntimeError("Missing or ambiguous Apple test client")
    return binaries[0]


def build_host(scratch, out):
    # The fixture has a fixed bundle ID and embedded executable digest. The
    # development host never receives a game path from an environment variable.
    src = scratch / "MetalBench"
    commit = output("git", "-C", src, "rev-parse", "HEAD").strip()
    if commit != b"c7143a06ca1d0772bc54498295797f4f4b0278b2":
        raise RuntimeError("Expected the pinned MetalBench source")
    run("git", "-C", src, "diff", "--exit-code", "HEAD")
    built = scratch / "derived/Build/Products/Release/MetalBench.app"
    app = out / "MetalBench.app"
    run("/usr/bin/ditto", built, app)
    run("codesign", "--verify", "--deep", "--strict", app)
    info = plistlib.loads((app / "Contents/Info.plist").read_bytes())
    flags = output("codesign", "--display", "--entitlements", "-", "--xml", app,
                   stderr=subprocess.DEVNULL)
    if (info["CFBundleIdentifier"] != "app.ready.test.MetalBench" or
            info["CFBundleExecutable"] != "MetalBench" or
            plistlib.loads(flags) != plistlib.loads((ROOT / "Tests/NativeHosted/Guest.entitlements").read_bytes())):
        raise RuntimeError("Use the development build produced by build.sh")
    digest = hashlib.sha256((app / "Contents/MacOS/MetalBench").read_bytes()).hexdigest()
    run(ROOT / "Tests/NativeHosted/build.sh", out)
    run("xcrun", "clang", "-arch", "arm64", "-fobjc-arc", "-fblocks", "-O2",
        "-mmacosx-version-min=14.0", "-Wno-deprecated-declarations", "-I", "Sources/ReadyHostedView/include",
        "-framework", "Cocoa", "-framework", "Metal", "-framework", "QuartzCore", "-framework", "IOSurface",
        "-framework", "CoreGraphics", "-DRHG_NATIVE_HOST_FIXTURE=1", f'-DRHG_METALBENCH_SHA="{digest}"',
        "Tests/NativeHosted/Host.m", "Tests/NativeHosted/BenchmarkHost.m",
        "Sources/ReadyHostedView/ReadyHostedView.m", "-lbsm", "-o", out / "GlassHost", cwd=ROOT)
    run(TEST / "probe.sh", out)
    return app


def test_client(renderer, command, env, out):
    # The renderer test reads and writes one socket on stdin, leaving cargo's
    # test progress on ordinary stdout. Do not start the GPU owner.
    guest, service = socket.socketpair()
    with guest, service:
        args = [renderer, "--ignored", "--exact", "apple_test::metalbench", "--nocapture"]
        server = subprocess.Popen(args, stdin=service, cwd=out, env=env)
        service.close()
        try:
            if guest.fileno() == 3:
                guest.set_inheritable(True)
            guest_env = dict(env, READY_NATIVE_GPU_FD="3")
            pid = os.posix_spawn(str(command[0]), list(map(str, command)), guest_env,
                                 file_actions=[(os.POSIX_SPAWN_DUP2, guest.fileno(), 3)])
            guest.close()
            _, status = os.waitpid(pid, 0)
            if server.wait(timeout=45) or os.waitstatus_to_exitcode(status):
                raise RuntimeError("The test renderer or guest failed")
        finally:
            if server.poll() is None:
                server.kill()
                server.wait()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("scratch", type=Path, help="directory printed by Tests/MetalBench/build.sh")
    parser.add_argument("ready_app", type=Path, help="locally built, signed Ready.app")
    args = parser.parse_args()
    scratch = args.scratch.resolve(strict=True)
    ready = args.ready_app.resolve(strict=True)
    if scratch.is_relative_to(ROOT) or not scratch.name.startswith("scratch-metalbench."):
        parser.error("Use a dedicated MetalBench build directory outside the Ready checkout")
    run("codesign", "--verify", "--strict", "--deep", ready)
    work = Path(os.environ.get("READY_NATIVE_GAMES_WORK", scratch / "renderer")).resolve()
    work.mkdir(parents=True, exist_ok=True)
    out = Path(tempfile.mkdtemp(prefix="apple-test.", dir=scratch))
    print("Test products:", out, flush=True)
    os.environ["READY_METAL2VULKAN_SOURCE"] = str(scratch / "metal2vulkan")
    os.environ["TMPDIR"] = str(scratch / "tmp") + "/"
    os.environ["CLANG_MODULE_CACHE_PATH"] = str(scratch / "cache")
    renderer = build_renderer(work)
    app = build_host(scratch, out)
    cache = out / "cache"
    cache.mkdir(mode=0o700)
    env = dict(os.environ, HOME=str(out / "home"), CFFIXED_USER_HOME=str(out / "home"),
               READY_TEST_APPLE_APP=str(ready), READY_WINE_GPU="0", VK_DRIVER_FILES="/dev/null",
               VK_ICD_FILENAMES="/dev/null", READY_NATIVE_GPU_CACHE=str(cache))
    for key in ["READY_NATIVE_BENCH", "READY_NATIVE_GPU_FD", "READY_LINUX_GPU_PCI_ID",
                "READY_NATIVE_GPU_DISPLAY", "READY_NATIVE_GPU_PYROWAVE"]:
        env.pop(key, None)
    run(out / "Probe", app, out / "apple", env=env)
    test_client(renderer, [out / "Probe", "--require-ready", app, out / "translated"], env, out)
    test_client(renderer, [out / "GlassHost", "--external"], env, out)
    run(sys.executable, "-B", TEST / "compare.py", out / "apple", out / "translated")


if __name__ == "__main__":
    main()
