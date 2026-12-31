#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Build the development display owner, Qt client and backend from an existing ReadyEngine build."""

import argparse
import importlib.util
import json
import os
import plistlib
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

import deploy_display_qt
from build_color_backdrop import build as build_color_backdrop

ROOT = Path(__file__).resolve().parents[1]
HOST = ROOT / "Engine/Host"
DISPLAY = HOST / "DisplayLibrary"


def host_recipe():
    spec = importlib.util.spec_from_file_location("ready_display_host_recipe", HOST / "build.py")
    recipe = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(recipe)
    return recipe


def qt_compile_flags(qt):
    qt_lib = qt / "lib"
    for module in ("QtCore", "QtGui", "QtQml", "QtQuick"):
        if not (qt_lib / f"{module}.framework").is_dir():
            raise FileNotFoundError(f"Missing {module} in {qt}")
    qt_metadata = qt_lib / "QtCore.framework/Resources/Info.plist"
    qt_version = plistlib.loads(qt_metadata.read_bytes())["CFBundleVersion"]
    pinned = json.loads((ROOT / "Scripts/qt.lock.json").read_text())["version"]
    if qt_version != pinned:  # the client uses Qt's private RHI and Vulkan headers, which change with every release
        raise ValueError(f"Ready is built with Qt {pinned} (Scripts/qt.lock.json), found {qt_version} in {qt}")
    qt_rhi = qt / "include/QtGui" / qt_version / "QtGui"
    if not (qt_rhi / "rhi/qrhi.h").is_file():
        raise FileNotFoundError(f"Missing the Qt {qt_version} RHI headers in {qt}")
    return ("-include", "arm_acle.h", "-F" + str(qt_lib), "-I" + str(qt / "include"), "-I" + str(qt_rhi),
            "-framework", "QtCore", "-framework", "QtGui", "-framework", "QtQml", "-framework", "QtQuick",
            "-Wl,-rpath," + str(qt_lib))


def build_library_client(output, qt, vulkan_headers, *, minimum_os="14.0"):
    """Build the Qt client without using a provisioning profile or signing identity.

    It can host the card's Linux Vulkan driver, which uses x18. macOS preserves
    that register only for executables linked as for macOS 11."""
    host = host_recipe()
    release, = [path.name for path in (qt / "include/QtGui").iterdir() if (path / "QtGui/private/qvulkaninstance_p.h").is_file()]
    host.clang("-O2", "-std=c++17", f"-mmacosx-version-min={minimum_os}", "-fvisibility=hidden",
               *["-I" + str(qt / "include" / module / part) for module in ("QtGui", "QtCore")
                 for part in ("", release, f"{release}/{module}")],
               "-Wl,-platform_version,macos,11.0,11.0", "-Wl,-no_fixup_chains",
               *qt_compile_flags(qt), "-Wl,-headerpad_max_install_names", "-I" + str(vulkan_headers),
               "-I" + str(ROOT / "Sources/ReadyHostedView/include"), "-I" + str(HOST / "DirectVulkan"),
               "-Wl,-rpath,@executable_path/../Frameworks",
               "-framework", "Security", "-framework", "CoreFoundation", "-framework", "Metal", "-framework", "Foundation",
               *[str(DISPLAY / name) for name in ("ReadyLibraryClient.cpp", "ReadyLibraryClientScene.cpp",
                                                 "ReadyLibraryMetal.mm", "ReadyLibraryVulkan.cpp",
                                                 "ReadyLibraryChannel.cpp")],
               "-o", str(output), cxx=True)
    host.require_arm64(output, host.MH_EXECUTE)


def build_hdr_shaders(qt, assets):
    for name in ('ready-display-hdr.comp', 'ready-web-hdr.vert', 'ready-web-hdr.frag'):
        flags = ['--batchable'] if name.endswith('.vert') else []
        destination = assets / (name + '.qsb')
        if destination.is_symlink():
            raise ValueError(f'Unexpected shader symlink: {destination}')
        subprocess.run([qt / 'bin/qsb', *flags, '--msl', '20', '-o', destination, DISPLAY / name], check=True)


def build(engine_build, engine, qt, output, deploy_qt=False, qt_libpaths=(), kernel=None, resident_module=False):
    if output.exists():
        raise FileExistsError(f"Display build output already exists: {output}")
    engine_contents = engine / "Contents"
    profile = engine_contents / "embedded.provisionprofile"
    metadata = engine_contents / "Info.plist"
    if not profile.is_file() or not metadata.is_file():
        raise FileNotFoundError(f"Expected a provisioned ReadyEngine.app at {engine}")
    qt_flags = qt_compile_flags(qt)

    host = host_recipe()
    identity, entitlements = host.development_signing(profile)
    kernel = kernel or engine_build / "kernel"
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix=".ready-display-build-", dir=output.parent) as temp:
        work = Path(temp)
        result = work / "display"
        assets = result / "ReadyExternalDisplay"
        contents = result / "ReadyDisplayRenderer.app/Contents"
        if resident_module:
            if deploy_qt:
                raise ValueError("Install Qt alongside the resident host instead of deploying a renderer app")
        else:
            (contents / "MacOS").mkdir(parents=True)
        assets.mkdir(parents=True)
        client = (result if resident_module else contents / "MacOS") / "ReadyLibraryClient"
        plugin = deploy_display_qt.install_offscreen_plugin(result if resident_module else contents, qt)
        # Passed with -I: xcrun puts /usr/local/include ahead of every -isystem path,
        # and the Vulkan headers of the Mac may be older than the ones Ready pins.
        vulkan_headers = engine_build / "vulkan/include"
        build_library_client(client, qt, vulkan_headers)
        backend = work / "backend"
        subprocess.run([
            sys.executable, "-B", str(ROOT / "Engine/Backend/build.py"), "--display-library",
            "--kernel", str(kernel), "--nvidia-glue", str(engine_build / "nvidia/glue"),
            "--nvidia-source", str(engine_build / "nvidia/source"), "--vulkan", str(engine_build / "vulkan"),
            "--app-sources", str(HOST), "--output", str(backend),
        ], check=True)

        direct = HOST / "DirectVulkan"
        direct_object = work / "direct.o"
        windows_object = work / "windows-host.o"
        host.clang("-O2", "-mmacosx-version-min=11.0", "-I" + str(vulkan_headers),
                   "-c", str(direct / "ReadyDirectVulkan.c"), "-o", str(direct_object))
        if resident_module:
            binary = result / "libReadyResidentDisplay.dylib"
            mode = ("-dynamiclib", "-DREADY_RESIDENT_DISPLAY_MODULE", "-fvisibility=hidden",
                    "-Wl,-install_name,@rpath/libReadyResidentDisplay.dylib")
            host_objects = ()
        else:
            host.clang("-O2", "-mmacosx-version-min=11.0", "-DREADY_APPLE_WINDOWS_LAYOUT=1",
                       "-c", str(HOST / "ReadyWindowsHost.c"), "-o", str(windows_object))
            binary = contents / "MacOS/ReadyEngine"
            mode = tuple(host.LAYOUT)
            host_objects = (str(windows_object),)
        host.clang(
            "-O2", "-std=c++17", "-mmacosx-version-min=11.0", *mode, *qt_flags,
            "-I" + str(vulkan_headers),
            "-I" + str(HOST), "-I" + str(direct), "-I" + str(ROOT / "Engine/Backend/src"),
            "-I" + str(ROOT / "Sources/ReadyHostedView/include"),
            "-framework", "Security", "-framework", "CoreFoundation",
            str(DISPLAY / "DisplayLibrary.cpp"), str(DISPLAY / "ReadyLibraryChannel.cpp"),
            str(direct / "ReadyVulkanUploads.cpp"),
            str(ROOT / "Engine/LinuxWine/vulkan/ReadyLinuxVulkan.cpp"),
            str(direct_object), *host_objects, "-o", str(binary), cxx=True,
        )
        if not resident_module:
            shutil.copy2(profile, contents / profile.name)
            shutil.copy2(metadata, contents / metadata.name)
        shutil.copy2(backend / "ReadyGPU.dylib", assets / "ReadyGPU.dylib")
        for scene in [*DISPLAY.glob("*.qml"), DISPLAY / "ReadyStrings.js"]:  # the scenes and their texts
            shutil.copy2(scene, assets / scene.name)
        for name, options in (("game-blur.vert", ["--batchable"]), ("game-blur.frag", []), ("game-blur.comp", [])):
            subprocess.run([str(qt / "bin/qsb"), *options, "-o", str(assets / (name + ".qsb")),
                            str(DISPLAY / name)], check=True)
        build_hdr_shaders(qt, assets)
        color_export = os.environ.get("READY_COLOR_BENDS_DIR")
        build_color_backdrop(assets, qt, Path(color_export) if color_export else None)
        images = [(assets / "ReadyGPU.dylib", [])]
        if resident_module:
            images.extend(((binary, []), (client, []), (plugin, [])))
            renderer = None
        else:
            entitlements_file = work / "renderer.entitlements"
            entitlements_file.write_bytes(plistlib.dumps(entitlements))
            renderer = contents.parent
            if deploy_qt:
                deploy_display_qt.deploy(renderer, qt, qt_libpaths, DISPLAY, identity)
            else:
                images.extend(((client, []), (plugin, [])))
            images.append((renderer, ["--entitlements", str(entitlements_file)]))
        # The client is signed as ordinary code. Only the owning application
        # receives the provisioning entitlements.
        for path, extra in images:
            subprocess.run(["/usr/bin/codesign", "--force", "--sign", identity, "--timestamp=none",
                            *extra, str(path)], check=True)
            verify = ["--deep"] if path == renderer and deploy_qt else []
            subprocess.run(["/usr/bin/codesign", "--verify", "--strict", *verify, str(path)], check=True)
        result.rename(output)
    print(f"Built development display assets in {output}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--engine-build", type=Path, required=True, help="directory with prepared kernel, Vulkan and NVIDIA outputs")
    parser.add_argument("--engine", type=Path, help="signed ReadyEngine.app, default: inside --engine-build")
    parser.add_argument("--qt", type=Path, required=True, help="Qt prefix, of the version in Scripts/qt.lock.json")
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--deploy-qt", action="store_true", help="bundle Qt libraries and QML plugins")
    parser.add_argument("--qt-libpath", action="append", type=Path, default=[],
                        help="additional search directory for Qt's dependencies")
    parser.add_argument("--kernel", type=Path, help="prepared kernel directory, default: inside --engine-build")
    parser.add_argument("--resident-module", action="store_true", help="build a Qt module for the native Ready process")
    args = parser.parse_args()
    engine_out = args.engine_build.resolve()
    engine = args.engine.resolve() if args.engine else engine_out / "ReadyEngine.app"
    try:
        build(engine_out, engine, args.qt.resolve(), args.output.resolve(), args.deploy_qt, args.qt_libpath,
              args.kernel.resolve() if args.kernel else None, args.resident_module)
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        sys.exit(f"Display build failed: {error}")


if __name__ == "__main__":
    main()
