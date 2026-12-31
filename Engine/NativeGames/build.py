#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Build the native Apple Silicon game renderer against Ready's existing ABI."""
import argparse
import fcntl
import hashlib
import json
import os
from pathlib import Path
import stat
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
ENGINE = HERE.parent
PIN = json.loads((HERE / "source.json").read_text())
CRATES = ("metal2vulkan-air", "metal2vulkan", "metal2vulkan-runtime")


def run(command, **kwargs):
    subprocess.run(command, check=True, **kwargs)


def output(command, **kwargs):
    return subprocess.check_output(command, text=True, **kwargs).strip()


def digest_files(files):
    # The export is a subset of the pinned tree. Hash sorted UTF-8 paths, a
    # NUL separator and each file's binary SHA256, independent of mtimes.
    digest = hashlib.sha256()
    for name in sorted(files):
        digest.update(name.encode("utf-8") + b"\0" + files[name])
    return digest.hexdigest()


def staged_digest(folder):
    """Treat unexpected files, links and incomplete stages as a cache miss."""
    files = {}

    def visit(directory):
        with os.scandir(directory) as entries:
            for entry in entries:
                if entry.is_dir(follow_symlinks=False):
                    visit(entry.path)
                else:
                    info = entry.stat(follow_symlinks=False)
                    if not stat.S_ISREG(info.st_mode) or info.st_nlink != 1:
                        raise ValueError("Unexpected staged entry")
                    with open(entry.path, "rb") as file:
                        files[os.path.relpath(entry.path, folder)] = hashlib.file_digest(file, "sha256").digest()

    try:
        if not folder.is_symlink() and folder.is_dir():
            visit(folder)
            return digest_files(files)
    except (OSError, ValueError):
        pass
    return None


def publish_stage(stage, destination):
    # Both names are immediate children of our fingerprinted cache or its
    # private temporary directory. Rename the *entry* rather than following
    # links. Only the temporary directory is cleaned, never the checkout.
    if destination.exists() or destination.is_symlink():
        destination.rename(stage.parent / "previous")
    stage.rename(destination)


def stage_source(work):
    checkout = Path(os.environ.get("READY_METAL2VULKAN_SOURCE", work / "upstream")).resolve()
    if not checkout.exists() and not os.environ.get("READY_METAL2VULKAN_SOURCE"):
        run(["git", "init", "--quiet", checkout])
    if not (checkout / ".git").exists():
        raise ValueError("Expected a Metal2Vulkan Git repository")
    revision = PIN["revision"]
    git = ["git", "-C", checkout]
    if subprocess.run([*git, "cat-file", "-e", revision + "^{commit}"],
                      stderr=subprocess.DEVNULL).returncode:
        if os.environ.get("READY_METAL2VULKAN_SOURCE"):
            raise ValueError("The selected repository lacks the pinned Metal2Vulkan revision")
        run([*git, "fetch", "--no-tags", "--depth=1", PIN["url"], revision])
    if output([*git, "rev-parse", revision + "^{tree}"]) != PIN["tree"]:
        raise ValueError("The pinned Metal2Vulkan tree does not match")
    fingerprint = hashlib.sha256((HERE / "source.json").read_bytes())
    for name in PIN["patches"]:
        fingerprint.update((HERE / name).read_bytes())
    root = work.resolve() / fingerprint.hexdigest()
    if root.is_symlink() or checkout.is_relative_to(root) or HERE.is_relative_to(root):
        raise ValueError("Invalid native renderer staging directory")
    root.mkdir(exist_ok=True, parents=True)
    tree = root / "metal2vulkan"
    if staged_digest(tree) != PIN["patchedExportSHA256"]:
        # Export the published Rust libraries. The conformance corpus and unrelated
        # validation packages are not inputs to Ready.
        with tempfile.TemporaryDirectory(dir=root) as tmp:
            archive = Path(tmp) / "dependencies.tar"
            paths = ["Cargo.toml", "crates/metal2vulkan-runtime/README.md", *PIN["licenses"]]
            for crate in CRATES:
                paths.extend("crates/" + crate + "/" + suffix for suffix in
                             ("Cargo.toml", "src", *PIN["licenses"]))
            run([*git, "archive", "-o", archive, revision, "--", *paths])
            stage = Path(tmp) / "src"
            stage.mkdir()
            run(["/usr/bin/tar", "-xf", archive, "-C", stage])
            for patch in PIN["patches"]:
                run(["git", "apply", "--whitespace=error", HERE / patch], cwd=stage)
            actual = staged_digest(stage)
            if actual != PIN["patchedExportSHA256"]:
                raise ValueError(f"Unexpected patched Metal2Vulkan export SHA256: {actual}")
            # git archive preserves upstream mtimes. A repaired dependency
            # must be newer than any build produced from a modified cache.
            for crate in CRATES:
                (stage / "crates" / crate / "src/lib.rs").touch()
            publish_stage(stage, tree)

    # Replace the wrapper as a unit on changes. Copying individual files
    # would leave removed modules or an old build script in Cargo's source.
    source = root / "source"
    inputs = ["Cargo.toml", "Cargo.lock", "build.rs", "tests/Probe.metal", "DirtyPages.metal",
              *(p.relative_to(HERE).as_posix() for p in (HERE / "src").glob("*.rs"))]
    wrapper = {name: (HERE / name).read_bytes() for name in inputs}
    expected = digest_files({name: hashlib.sha256(data).digest() for name, data in wrapper.items()})
    if staged_digest(source) != expected:
        with tempfile.TemporaryDirectory(dir=root) as tmp:
            stage = Path(tmp) / "src"
            for name, data in wrapper.items():
                target = stage / name
                target.parent.mkdir(exist_ok=True, parents=True)
                target.write_bytes(data)
            publish_stage(stage, source)
    return source


def notices(source, env, target):
    metadata = json.loads(output(["cargo", "metadata", "--locked", "--format-version", "1",
                                  "--filter-platform", "aarch64-apple-darwin"], cwd=source, env=env))
    result = ["ReadyNativeGPU — Metal to Vulkan", "", PIN["url"], PIN["revision"],
              "The three Metal2Vulkan crates are used under GPL-2.0-or-later, choosing GPLv3.",
              "Ready changes in " + ", ".join(PIN["patches"]) + ".",
              "The corresponding source recipe is in ReadySupport/Engine/NativeGames.", ""]
    seen = {}
    for package in sorted(metadata["packages"], key=lambda p: p["name"]):
        if package["name"] == "ready-native-metal":
            continue
        if not package["source"] and package["name"] not in CRATES:
            raise ValueError("Unexpected local crate")
        folder = Path(package["manifest_path"]).parent
        files = sorted(p for p in folder.iterdir() if p.is_file() and
                       p.name.lower().startswith(("license", "licence", "notice", "copyright", "copying")))
        if not files:
            raise ValueError("Missing license for " + package["name"])
        refs = []
        for f in files:
            body = "\n".join(line.rstrip() for line in f.read_text().strip().splitlines())
            index = seen.setdefault(body, len(seen) + 1)
            refs.append(f"[{index}]")
        result.append(f"{package['name']} {package['version']}  {package['license']}  " + " ".join(refs))
    for body, index in seen.items():
        result.extend(["", f"[{index}]", body])
    target.write_text("\n".join(result) + "\n")


LOCAL_LIBRARY = "ReadyNativeLocal.dylib"
FRAMEWORKS = [word for name in ("CoreFoundation", "Security", "SystemConfiguration") for word in ("-framework", name)]


def build_local(work, headers, pyro, archive, env, *, development=False):
    """The renderer as a library for the game's own process. See ReadyNativeLocal.h.

    The development variant runs on this Mac's integrated GPU for tests. It has
    another name so that no bundle can take it for the real one."""
    target = work / ("ReadyNativeLocalDevelopment.dylib" if development else LOCAL_LIBRARY)
    exports = ["-Wl,-exported_symbol,_ready_native_local_" + name for name in ("start", "stop")]
    run(["xcrun", "clang++", "-arch", "arm64", "-std=c++20", "-O2", "-fobjc-arc", "-dynamiclib",
         "-mmacosx-version-min=14.0", "-Wall", "-Wextra", "-Werror", "-Wno-missing-field-initializers",
         "-fvisibility=hidden", "-Wl,-install_name,@rpath/" + LOCAL_LIBRARY, *exports,
         *(["-DREADY_NATIVE_LOCAL_DEVELOPMENT=1"] if development else []),
         "-I", headers, "-I", ENGINE / "Host/DirectVulkan", "-I", pyro, "-I", ENGINE.parent / "NativeEmbedding",
         "-I", ENGINE.parent / "Sources/ReadyTelemetry/include",
         HERE / "ReadyNativeLocalBackend.mm", HERE / "ReadyNativeOutput.cpp", HERE / "ReadyNativeDisplay.cpp",
         work / "telemetry.o", archive, "-framework", "Foundation", *FRAMEWORKS, "-liconv",
         "-Wl,-dead_strip", "-o", target], env=env)
    return target


def build_local_fixtures(work, env, modern=False):
    """Test clients to sign inside a private bundle. Each is a program like a game:
    it links the frontend, not the renderer, and takes its route from the environment."""
    root = ENGINE.parent
    embedding, tests, fixtures = root / "NativeEmbedding", root / "Tests/NativeBench", work / "LocalFixtures"
    fixtures.mkdir(exist_ok=True)
    # The ordinary ABI of a current game, or the one of an old SDK that keeps x18.
    version = ["-mmacosx-version-min=15.5"] if modern else [
        "-mmacosx-version-min=11.0", "-Wl,-platform_version,macos,11.0,11.0", "-Wl,-no_fixup_chains"]
    frameworks = [word for name in ("Cocoa", "Metal", "MetalPerformanceShaders", "QuartzCore", "IOSurface",
                                    "CoreGraphics") for word in ("-framework", name)]
    metal_env = {key: value for key, value in env.items() if key != "MACOSX_DEPLOYMENT_TARGET"}
    for name in ("Descriptors", "Flow", "Heap", "Pins"):
        run(["xcrun", "clang", "-arch", "arm64", "-O2", "-fblocks", "-std=gnu11", *version,
             "-Wno-deprecated-declarations", "-I", embedding, "-I", root / "Sources/ReadyHostedView/include",
             *frameworks, "-fobjc-arc", tests / (name + ".m"), embedding / "ReadyNativeMetal.m",
             *(embedding / f"ReadyNative{part}.c" for part in ("Transport", "Share", "Track")),
             "-o", fixtures / ("ReadyNativeLocal" + name)], env=env)
        air = fixtures / (name + ".air")
        run(["xcrun", "metal", "-std=metal3.0", "-O2", "-c", tests / (name + ".metal"), "-o", air], env=metal_env)
        run(["xcrun", "metallib", air, "-o", fixtures / (name + ".metallib")], env=metal_env)
        air.unlink()


def build(output_dir, headers, pyro, test=False, local_fixtures=False, *, modern=False, development=False):
    work = Path(output_dir).resolve()
    work.mkdir(parents=True, exist_ok=True)
    env = dict(os.environ)
    env.setdefault("CARGO_HOME", str(work / "cargo"))
    env.setdefault("CARGO_TARGET_DIR", str(work / "target"))
    env.setdefault("CARGO_BUILD_JOBS", "4")
    env.setdefault("CARGO_PROFILE_RELEASE_STRIP", "none")
    env.setdefault("MACOSX_DEPLOYMENT_TARGET", "11.0")
    native = Path.home() / ".rustup/toolchains/stable-aarch64-apple-darwin/bin"
    if (native / "rustc").is_file() and not env.get("RUSTC"):
        env["PATH"] = str(native) + os.pathsep + env["PATH"]
    if not (headers / "vulkan/vulkan.h").is_file() or not (pyro / "pyrowave.h").is_file():
        raise ValueError("Set READY_VULKAN_DIR and READY_PYROWAVE_DIR to the engine build outputs")
    with (work / ".ready-native.lock").open("a") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        source = stage_source(work)
        run(["cargo", "build", "--release", "--locked"], cwd=source, env=env)
        if test:
            run(["cargo", "test", "--lib", "--release", "--locked"], cwd=source, env=env)
        archive = Path(env["CARGO_TARGET_DIR"]) / "release/libready_native_metal.a"
        target = work / "ReadyNativeGPU"
        telemetry = ENGINE.parent / "Sources/ReadyTelemetry"
        run(["xcrun", "clang", "-arch", "arm64", "-O2", "-fvisibility=hidden",
             "-I", telemetry / "include", "-c", telemetry / "ReadyTelemetry.c",
             "-o", work / "telemetry.o"], env=env)
        # Like ReadyWebGPU, use the same arm64 x18 ABI as the owner. A
        # minimum deployment target alone still links with the current ABI.
        run(["xcrun", "clang++", "-arch", "arm64", "-std=c++20", "-O2",
             "-mmacosx-version-min=11.0", "-Wl,-platform_version,macos,11.0,11.0", "-Wl,-no_fixup_chains",
             "-Wall", "-Wextra", "-Werror", "-Wno-missing-field-initializers", "-fvisibility=hidden",
             "-I", headers, "-I", ENGINE / "Host/DirectVulkan", "-I", pyro,
             "-I", ENGINE.parent / "Sources/ReadyTelemetry/include",
             HERE / "ReadyNativeGPU.cpp", HERE / "ReadyNativeOutput.cpp", HERE / "ReadyNativeDisplay.cpp",
             work / "telemetry.o", archive, *FRAMEWORKS, "-liconv", "-Wl,-dead_strip", "-o", target], env=env)
        build_local(work, headers, pyro, archive, env)
        if development:
            build_local(work, headers, pyro, archive, env, development=True)
        if local_fixtures:
            build_local_fixtures(work, env, modern)
        notices(source, env, work / "ReadyNativeGPU-Licenses.txt")
        return target


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--output", type=Path, required=True)
    cli.add_argument("--vulkan", type=Path, required=True)
    cli.add_argument("--pyrowave", type=Path, required=True)
    cli.add_argument("--test", action="store_true")
    cli.add_argument("--local-fixtures", action="store_true", help="test clients for a private bundle")
    cli.add_argument("--modern", action="store_true", help="with the ABI of a current game")
    cli.add_argument("--development", action="store_true", help="also the local renderer for this Mac's own GPU")
    args = cli.parse_args()
    if args.modern and not args.local_fixtures:
        cli.error("--modern requires --local-fixtures")
    print(build(args.output, args.vulkan.resolve() / "include", args.pyrowave.resolve(), args.test,
                args.local_fixtures, modern=args.modern, development=args.development))
