#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Compare the native Metal and offscreen Vulkan backgrounds at fixed phases."""
import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

from build_color_backdrop import build, DISPLAY, ROOT
from build_display_library import host_recipe, qt_compile_flags


def compare(metal, vulkan):
    # Average small tiles so a different implementation of sin() in the
    # supplied export's dither can differ without hiding a spatial error.
    pitch, tile = 960 * 4, 8
    errors, colors = [], set()
    for y in range(0, 540 - tile, tile):
        for x in range(0, 960 - tile, tile):
            colors.add(metal[y * pitch + x * 4 : y * pitch + x * 4 + 3])
            for c in range(3):
                delta = 0
                for yy in range(y, y + tile):
                    idx = yy * pitch + x * 4 + c
                    end = idx + tile * 4
                    delta += sum(metal[idx:end:4]) - sum(vulkan[idx:end:4])
                errors.append(abs(delta) / (tile * tile))
    if len(colors) < 200:
        raise AssertionError("The shader drew too few colors")
    return sum(errors) / len(errors), max(errors)


def run(qt, sdk, icd, work, export):
    os.environ["TMPDIR"] = str(work)
    build(work, qt, export, download=False)
    source = DISPLAY / "ReadyColorBackdrop.qml"
    shutil.copyfile(source, work / source.name)
    tests = DISPLAY / "tests"
    fixture = work / "metal"
    subprocess.run(["swiftc", "-swift-version", "5", "-target", "arm64-apple-macos14.0",
                    "-module-cache-path", str(work / "swiftcache"),
                    str(ROOT / "Sources/ReadyLauncher/Interface/CanvasColorBackdrop.swift"),
                    str(tests / "color_backdrop.swift"), "-o", str(fixture)], check=True)
    qt_probe = work / "qt"
    host_recipe().clang("-std=c++17", "-O2", "-mmacosx-version-min=14.0", *qt_compile_flags(qt),
                        "-isystem", str(sdk / "include"), str(tests / "color_backdrop.cpp"),
                        "-o", str(qt_probe), cxx=True)
    manifest = work / "icd.json"
    manifest.write_text(json.dumps({"file_format_version": "1.0.0", "ICD": {
        "api_version": "1.2.0", "library_path": str(icd)}}))
    env = dict(os.environ, VK_DRIVER_FILES=str(manifest), VK_ICD_FILENAMES=str(manifest),
               VK_LOADER_LAYERS_DISABLE="~implicit~", QT_QPA_PLATFORM="cocoa",
               QT_VULKAN_LIB=str(sdk / "lib/libvulkan.1.dylib"), QML_DISABLE_DISK_CACHE="1")
    sandbox = ["/usr/bin/sandbox-exec", "-p", '(version 1) (allow default) (deny network*)']
    for custom in ([False, True] if (work / "ColorBends.metal").exists() else [False]):
        label = "bends" if custom else "backdrop"
        shader = work / f"ready-color-{label}.frag.qsb"
        metal, vulkan = work / "metal.rgba", work / "vulkan.rgba"
        # Supplying a directory without ColorBends.metal selects the fallback
        # even when this test run also staged the external export.
        native = work if custom else work / "fallback"
        previous = None
        # The fallback has its own unbounded gradient; only the bends can empty.
        if custom:
            subprocess.run([*sandbox, str(fixture), str(native), "sweep"], check=True, env=env)
        for phase, mood in (("0", "0,0,0,0"), ("13", "0,0,0,0"), ("29", "0.7,-0.6,0.8,-0.9")):
            subprocess.run([*sandbox, str(fixture), str(native), phase, str(metal), mood], check=True, env=env)
            subprocess.run([*sandbox, str(qt_probe), str(work / source.name), str(shader), phase, str(vulkan), mood],
                           check=True, env=env)
            apple, external = metal.read_bytes(), vulkan.read_bytes()
            if len(apple) != len(external) or len(apple) != 960 * 540 * 4:
                raise AssertionError("Incomplete offscreen image")
            avg, peak = compare(apple, external)
            if avg > (2 if custom else 0.1) or peak > (18 if custom else 2):
                raise AssertionError(f"{label} at {phase}: tile error mean={avg:.3f}, peak={peak:.3f}")
            if apple == previous:
                raise AssertionError("The shader did not advance to the second phase")
            previous = apple
            print(f"{label} at {phase}: tile RGB error mean={avg:.3f}, peak={peak:.3f}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--qt", required=True, type=Path)
    parser.add_argument("--sdk", required=True, type=Path, help="directory with the Vulkan include and lib folders")
    parser.add_argument("--software-driver", required=True, type=Path, help="libvk_swiftshader.dylib")
    parser.add_argument("--work", required=True, type=Path, help="parent directory for temporary builds")
    parser.add_argument("--export", type=Path, help="optional directory containing the supplied Color Bends export")
    args = parser.parse_args()
    args.work.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="backdrop-", dir=args.work.resolve()) as name:
        run(args.qt.resolve(), args.sdk.resolve(), args.software_driver.resolve(strict=True), Path(name), args.export)


if __name__ == "__main__":
    main()
