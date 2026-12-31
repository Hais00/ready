#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Compile Ready and assemble the app bundle.

The launcher (Swift) is compiled here and the in-process engine is built from source by
Scripts/build_engine.py (ReadyEngine.app: Wine, FEX, the in-process Linux kernel and GPU drivers,
Direct3D on Vulkan). Build ReadySteam, its x64 Windows worker and ReadyEpic first. ReadyXbox is
built from its pin when needed.
See Docs/STORES.md for the required store inputs.
"""

import argparse
import fcntl
import hashlib
from importlib.util import module_from_spec, spec_from_file_location
import json
import os
from pathlib import Path
import plistlib
import shutil
import subprocess
import sys
import tempfile

import package_frontend
import build_store_runtime
import build_interface_sounds
import build_color_backdrop
import build_setup_paint
import sign_ready
import strip_debug
import wine_addons
from stage_ready_epic import install_ready_epic
from stage_ready_xbox import client_settings, install_ready_xbox, prepare_ready_xbox
from stage_ready_steam import install_ready_steam, prepare_ready_steam, windows_worker
from build_steam_wine_host import build_guardian
import tarfile
import urllib.request

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "Engine/NVIDIA"))
import distribution as nvidia_distribution  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
INFO_SOURCE = ROOT / "Resources/Info.plist"
OUTPUT = ROOT / "Build/Ready.app"
EXECUTABLE = Path("Contents/MacOS/ready")
SUPPORT = Path("Contents/Resources/ReadySupport")
INVENTORY = SUPPORT / "frontend-package.json"
INFO = Path("Contents/Info.plist")
# Ready's sensors helper: a launchd daemon Ready registers with SMAppService.
SENSORS_HELPER = "ReadySensorsHelper"
SENSORS_PLIST = ROOT / "Resources/LaunchDaemons/app.ready.sensors.plist"
ICON_SOURCE = ROOT / "Resources/Ready.icon"
ICON_RESOURCES = ("Assets.car", "Ready.icns")
RELEASE = Path(__file__).with_name("ready_release.json")
WINE_RUNTIME = SUPPORT / "WineRuntime"


def file_digest(path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def configure_branding(app, workspace):
    info_path = app / INFO
    with info_path.open("rb") as stream:
        info = plistlib.load(stream)
    info.update({key: value for key, value in plistlib.loads(INFO_SOURCE.read_bytes()).items()
                 if key.endswith("UsageDescription") or key.startswith("ReadyXbox")})
    info.update(client_settings())
    version = json.loads(RELEASE.read_text())
    compiled = workspace / "icon"
    compiled.mkdir()
    partial_info = workspace / "icon-info.plist"
    subprocess.run(["/usr/bin/xcrun", "actool", "--compile", str(compiled), "--app-icon", ICON_SOURCE.stem,
                    "--platform", "macosx", "--minimum-deployment-target", info["LSMinimumSystemVersion"],
                    "--output-partial-info-plist", str(partial_info), str(ICON_SOURCE)], check=True)
    with partial_info.open("rb") as stream:
        icon_info = plistlib.load(stream)
    expected = {"CFBundleIconFile": ICON_SOURCE.stem, "CFBundleIconName": ICON_SOURCE.stem}
    if icon_info != expected:
        raise ValueError("The compiled Ready icon metadata is incomplete.")
    for name in ICON_RESOURCES:
        shutil.copyfile(compiled / name, app / "Contents/Resources" / name)
    info.update(icon_info, CFBundleShortVersionString=version["version"], CFBundleVersion=version["build"])
    with info_path.open("wb") as stream:
        plistlib.dump(info, stream)


def compile_helpers():
    for name in ("build_session_host.sh", "build_overlay.sh",
                 "build_hosted_game_shim.sh", "build_native_windows.sh"):
        subprocess.run(["/bin/sh", str(ROOT / "Scripts" / name)], cwd=ROOT, check=True)
    subprocess.run([sys.executable, str(ROOT / "Scripts/build_wine_job.py")], cwd=ROOT, check=True)


def compile_frontend(resident=False):
    # Clang's cached modules embed absolute paths. A moved checkout needs a fresh cache.
    workspace = hashlib.sha256(os.fsencode(ROOT)).hexdigest()[:16]
    scratch = Path(os.environ.get("READY_SWIFT_SCRATCH", ROOT / ".build" / workspace)).resolve()
    temporary = scratch / "tmp"
    modules = scratch / "mc"
    for folder in (temporary, modules):
        folder.mkdir(parents=True, exist_ok=True)
    environment = dict(os.environ, TMPDIR=str(temporary) + "/", CLANG_MODULE_CACHE_PATH=str(modules),
                       SWIFT_MODULE_CACHE_PATH=str(modules))
    command = ["swift", "build", "--scratch-path", str(scratch), "-c", "release"]
    for product in (("ReadyLauncherUI" if resident else "ReadyLauncher"), SENSORS_HELPER):
        subprocess.run([*command, "--product", product, "--jobs", "2"], cwd=ROOT, env=environment, check=True)
    products = Path(subprocess.check_output([*command, "--show-bin-path"], cwd=ROOT, env=environment, text=True).strip())
    return products / ("libReadyLauncherUI.dylib" if resident else "ReadyLauncher"), products / SENSORS_HELPER


def publish(app, output, backup):
    # Both renames stay on the output volume. Restore the previous app if the swap fails.
    if output.is_symlink() or (output.exists() and not output.is_dir()):
        raise ValueError(f"Unexpected build output at {output}.")
    if output.exists():
        output.rename(backup)
    try:
        app.rename(output)
    except BaseException:
        if backup.exists():
            backup.rename(output)
        raise


def build_engine():
    work = Path(os.environ.get("READY_ENGINE_WORK", ROOT / "Build/EngineWork"))
    output = Path(os.environ.get("READY_ENGINE_OUTPUT", ROOT / "Build/Engine"))
    command = [sys.executable, str(ROOT / "Scripts/build_engine.py"), "--work", str(work), "--output", str(output)]
    if os.environ.get("READY_ENGINE_PROFILE"):
        command += ["--profile", os.environ["READY_ENGINE_PROFILE"]]
    subprocess.run(command, check=True)
    return output / "ReadyEngine.app"


def engine_runtime_identity():
    """Changes when Wine changes: Ready then re-initializes each prefix once (wineboot -u)."""
    wine = ROOT / "Engine/Wine"
    digest = hashlib.sha256((wine / "source.json").read_bytes())
    for patch in sorted((wine / "patches").glob("*.patch")):
        digest.update(patch.read_bytes())
    return "ready-engine/" + json.loads((wine / "source.json").read_text())["wine"]["tag"] + "/" + digest.hexdigest()[:16]


def validate_native_graphics_payload(root):
    """Reject older reusable bundles that still contain a retired Vulkan transport."""
    for path in root.rglob("*"):
        names = [path.name.lower()]
        if path.is_symlink():
            names.extend(part.lower() for part in Path(os.readlink(path)).parts)
        if any("gfxstream" in name or "kumquat" in name or name in
               ("gametransport", "libready-ipc-icd.dylib", "ready-guest-icd.json", "ready-host-icd.json")
               for name in names):
            raise ValueError(f"Retired Vulkan transport in {path}. Rebuild the input bundle.")
        if path.name == "ReadyEngine" and path.parent.name == "MacOS" and path.is_file():
            if b"ready_gfxstream_set_display_receiver_v1" in path.read_bytes():
                raise ValueError(f"Retired display renderer at {path}. Rebuild the display assets.")


CONTROLLER_BUS_VERSION = 1


def controller_bus(engine):
    """The controller bus protocol the Wine under ENGINE reads, None without it.

    The engine can come from another checkout, so the installed files answer, not this
    repository's patches: the bus backend takes its address from READY_INPUT_BUS, and the
    name is in every copy of winebus that has it.
    """
    libraries = list(Path(engine).rglob("*-unix/winebus.so"))
    if libraries and all(b"READY_INPUT_BUS\0" in library.read_bytes() for library in libraries):
        return CONTROLLER_BUS_VERSION
    return None


def install_engine(app, engine):
    """Stage the signed engine and write the launcher runtime configuration."""
    validate_native_graphics_payload(engine)
    nvidia_distribution.check(engine / "Contents/Resources/Engine")
    runtime = app / WINE_RUNTIME
    runtime.mkdir()
    subprocess.run(["/bin/cp", "-cRp", str(engine), str(runtime / "ReadyEngine.app")], check=True)
    write_engine_runtime(runtime, "ReadyEngine.app/Contents/", "ready-in-process-engine", "ReadyEngine.app",
                         controllers=controller_bus(runtime / "ReadyEngine.app/Contents/Resources/Engine"))
    record_engine_inventory(app, runtime)


def write_engine_runtime(runtime, paths, kind, engine, path_format="runtime-relative-v1", controllers=None):
    wine = json.loads((ROOT / "Engine/Wine/source.json").read_text())["wine"]
    # Absent, not zero, so that the document of an engine without the bus stays as it was.
    capabilities = {} if controllers is None else {"controllerBus": controllers}
    (runtime / "runtime.json").write_text(json.dumps({
        "pathFormat": path_format,
        "runtimeID": engine_runtime_identity(),
        "wineVersion": wine["tag"].removeprefix("wine-"),
        "graphicsPolicy": "ready-engine-v1",
        "wine": paths + "MacOS/ready-wine",
        "wineServer": paths + "Resources/Engine/wine/bin/wineserver",
        "engineDLLs": {},
        "verifiedEngines": ["wineD3D"],
        **capabilities,
    }, indent=2) + "\n")
    (runtime / "derivation-manifest.json").write_text(json.dumps({
        "kind": kind,
        "engine": engine,
        "sources": sorted(str(path.relative_to(ROOT)) for path in (ROOT / "Engine").glob("*/source.json")),
    }, indent=2) + "\n")


def record_engine_inventory(app, runtime, resident=False):
    inventory_path = app / INVENTORY
    inventory = json.loads(inventory_path.read_text())
    inventory["externalRuntimeIncluded"] = True
    inventory["bundledWineRuntime"] = True
    inventory["bundledEngine"] = "Contents/MacOS/ReadyEngine" if resident else "WineRuntime/ReadyEngine.app"
    if resident:
        inventory["residentEngine"] = True
    else:
        for name in ("runtime.json", "derivation-manifest.json"):
            path = runtime / name
            inventory["files"].append({"path": path.relative_to(app / SUPPORT).as_posix(),
                                       "sha256": file_digest(path), "size": path.stat().st_size})
    inventory_path.write_text(json.dumps(inventory, indent=2, sort_keys=True) + "\n")


def require_display_client(contents):
    client = contents / "MacOS/ReadyLibraryClient"
    offscreen = contents / "PlugIns/platforms/libqoffscreen.dylib"
    for path in (client, offscreen):
        if not path.is_file() or path.is_symlink():
            raise FileNotFoundError(f"Missing regular display client input {path}")
    if not os.access(client, os.X_OK):
        raise ValueError(f"Display client is not executable: {client}")
    return client, offscreen


def install_display_library(app, assets):
    renderer = assets / "ReadyDisplayRenderer.app"
    contents = renderer / "Contents"
    client, offscreen = require_display_client(contents)
    resources = assets / "ReadyExternalDisplay"
    required = (contents / "MacOS/ReadyEngine", resources / "ReadyGPU.dylib", resources / "ReadyLibrary.qml")
    if not all(path.is_file() for path in required):
        raise FileNotFoundError(f"Expected display renderer and assets in {assets}")
    validate_native_graphics_payload(assets)
    for entry in resources.iterdir():
        if entry.is_symlink() or not entry.is_file() or (
            entry.name not in ("ReadyGPU.dylib", "ReadyStrings.js", "ColorBends.metal", "LICENSE-color-bends.md") and entry.suffix not in (".qml", ".qsb")
        ):
            raise ValueError(f"Unexpected Direct Display asset: {entry.name}. Rebuild the display assets.")
    for path in (renderer, client, offscreen, resources / "ReadyGPU.dylib"):
        subprocess.run(["/usr/bin/codesign", "--verify", "--strict", str(path)], check=True)
    shutil.copytree(renderer, app / "Contents/Helpers/ReadyDisplayRenderer.app", symlinks=True)
    shutil.copytree(resources, app / "Contents/Resources/ReadyExternalDisplay", symlinks=True)


def resident_signing_identity(engine):
    metadata = subprocess.check_output(["/usr/bin/codesign", "-dvv", str(engine)], stderr=subprocess.STDOUT, text=True)
    authority = next((line.split("=", 1)[1] for line in metadata.splitlines() if line.startswith("Authority=")), None)
    if not authority or not (engine / "Contents/embedded.provisionprofile").is_file():
        raise ValueError("The resident engine needs a provisioned application signature.")
    return authority


def check_linux_defaults(app):
    """Make reuse of an older engine visible even when only rebuilding the UI."""
    runtime = app / SUPPORT / "LinuxWine/runtime.json"
    if not runtime.is_file():
        return
    receipt = json.loads(runtime.read_text())
    if not receipt.get("residentVulkan"):
        return
    frameworks = app / "Contents/Frameworks"
    display = frameworks / "libReadyResidentDisplay.dylib"
    presenter = frameworks / "ReadyVulkanPresent.dylib"
    if (b"READY_LINUX_ROUTE child=" not in display.read_bytes() or not presenter.is_file() or
            b"READY_DISPLAY_LIBRARY_LINUX_KMS_ASYNC" not in presenter.read_bytes()):
        print("Warning: this resident engine predates automatic Linux Vulkan routing. "
              "Rebuild the Qt resident module and Engine/Host before packaging.", file=sys.stderr)
    pins = json.loads((ROOT / "Engine/LinuxWine/source.json").read_text())
    if receipt.get("wineSource") not in (pins["winePreview"]["wine"], pins["wine"]):
        print("Warning: this Linux Wine was not built from the pinned sources and patches. Rebuild it with "
              "Engine/LinuxWine/build_wine.py and package with --linux-wine-runtime.", file=sys.stderr)
    if "residentCuda" not in receipt:
        print("Warning: this Linux Wine runtime has no guest CUDA library. Run Engine/LinuxWine/build_resident.py "
              "and package with --linux-wine-runtime.", file=sys.stderr)
    if not receipt.get("tlsSHA256"):
        print("Warning: this Linux Wine runtime predates Schannel support. "
              "Rebuild Wine and its guest root for Epic HTTPS.", file=sys.stderr)
    if "prefixGraphics" not in receipt:
        print("Warning: this Linux Wine runtime predates persistent graphics selection for fresh loaders. "
              "Rebuild Wine with Engine/LinuxWine/build_wine.py.", file=sys.stderr)
    if "clientLibrariesSHA256" not in receipt:
        print("Warning: this Linux Wine runtime predates the guest client libraries. "
              "Build a fresh guest root and Linux Wine.", file=sys.stderr)
    if receipt.get("residentChild", {}).get("version") != 2:
        print("Warning: missing current Linux renderer handoff. Run Engine/LinuxWine/build_child.py "
              "and package with --linux-wine-runtime.", file=sys.stderr)


def stage_resident_engine(engine, app, frontend):
    require_display_client(engine / "Contents")
    for relative in ("Contents/MacOS/ReadyEngine", "Contents/MacOS/ready-wine",
                     "Contents/Frameworks/libReadyResidentDisplay.dylib", "Contents/Resources/ReadyExternalDisplay/ReadyLibrary.qml",
                     "Contents/PlugIns/platforms/libqcocoa.dylib", "Contents/Resources/Engine/wine/bin/wineserver"):
        if not (engine / relative).is_file():
            raise FileNotFoundError(f"Missing resident engine input {relative} in {engine}")
    validate_native_graphics_payload(engine)
    subprocess.run(["/usr/bin/codesign", "--verify", "--deep", "--strict", str(engine)], check=True)
    flags = "-cRp" if engine.stat().st_dev == app.parent.stat().st_dev else "-Rp"
    subprocess.run(["/bin/cp", flags, str(engine), str(app)], check=True)
    # A previous signed release can supply an unchanged resident engine.
    # Always rebuild the frontend and store payload from this checkout.
    support = app / SUPPORT
    if support.exists():
        if support.is_symlink() or not (app / INVENTORY).is_file():
            raise ValueError("Unexpected resident support directory")
        support.rename(app.parent / "previous-support")
    # Older resident inputs also installed two browser helpers outside ReadySupport.
    # Retire them from the staged copy only.
    for helper in ("MacOS/ReadyARMVulkan", "Helpers/ready-lkd-arm64"):
        (app / "Contents" / helper).unlink(missing_ok=True)
    shutil.copy2(frontend, app / "Contents/Frameworks/libReadyLauncherUI.dylib")
    launcher = app / EXECUTABLE
    native = app / "Contents/MacOS/ReadyEngine"
    if not launcher.exists() and not launcher.is_symlink():
        launcher.symlink_to(native.name)
    if launcher.resolve() != native.resolve():
        raise ValueError("The resident app must use ReadyEngine for its launcher entry.")
    # An engine built before Docs/NVIDIA_DRIVER.md still has the proprietary modules.
    nvidia_distribution.prepare(app / "Contents/Resources/Engine")
    nvidia_distribution.check(app / "Contents/Resources/Engine")
    write_engine_runtime(app / "Contents/Resources/Engine", "", "ready-resident-engine", "MacOS/ReadyEngine",
                         path_format="ready-app-relative-v1",
                         controllers=controller_bus(app / "Contents/Resources/Engine"))


def check_held_code(app):
    """The code of the interface can stay in memory (Docs/BUSY_DISK.md). macOS refuses what already runs, so this
    also finds a library that ReadyEngine would load before it holds them."""
    done = subprocess.run([str(app / "Contents/MacOS/ReadyEngine"), "--held-code-probe"], capture_output=True, text=True,
                          timeout=300, env={**os.environ, "READY_HOLD_INTERFACE": "1"})
    if done.returncode == os.EX_USAGE:
        print("Warning: this engine was built before it held the interface in memory. Run Scripts/build_engine.py.", file=sys.stderr)
    elif done.returncode:
        raise ValueError("The interface does not stay in memory: " + done.stderr.strip()[-400:])
    else:
        print(done.stderr.strip())


def check_apple_driver(app):
    """What draws Windows games without an external card. An engine built before it existed has none."""
    if not all((app / "Contents" / name).is_file() for name in
               ("Frameworks/libvulkan_kosmickrisp.dylib", "Resources/Engine/apple/kosmickrisp_icd.json")):
        print("Warning: this engine has no Vulkan driver for the Apple GPU. Without an external card Windows games do not start. "
              "Run Scripts/build_engine.py.", file=sys.stderr)


def record_deployed_libraries(app):
    """Qt and the libraries it brings: versions, licenses and sources, from the packages they were copied from."""
    if (app / SUPPORT / "THIRD_PARTY_BINARIES.md").is_file() or not (app / "Contents/Frameworks/QtCore.framework").is_dir():
        return
    done = subprocess.run([sys.executable, str(ROOT / "Scripts/bundle_third_party_notices.py"), str(app)])
    if done.returncode:
        print("Warning: the notices of the libraries deployed with Qt are missing. Run Scripts/bundle_third_party_notices.py "
              "where these packages are installed.", file=sys.stderr)


def install_recorder(app, package, identity):
    """The recorder of the external card's monitor, for an engine built before it existed."""
    spec = spec_from_file_location("ready_recorder", ROOT / "Engine/Host/Recording/build.py")
    recorder = module_from_spec(spec)
    spec.loader.exec_module(recorder)
    contents = app / "Contents"
    program = contents / "MacOS/ReadyRecorder"
    if package is None:
        if (contents / "Helpers/ReadyGPUOwner").is_file() and not program.is_file():
            print("Warning: this engine has no ReadyRecorder. The monitor of an external card cannot be recorded. "
                  "Run Engine/Host/Recording/build.py and package with --recorder.", file=sys.stderr)
        return
    source, receipt = recorder.verify(package)
    for item in ("Helpers/ReadyGPUOwner", "Frameworks/ReadyGPUClient.dylib", "Frameworks/libvulkan.1.dylib"):
        if not (contents / item).is_file():
            raise ValueError(f"The recorder needs {item} in the engine")
    if program.is_symlink():
        raise ValueError(f"Unexpected link {program}")
    program.unlink(missing_ok=True)
    shutil.copy2(source, program)
    subprocess.run(["/usr/bin/codesign", "--force", "--sign", identity, "--timestamp=none", program], check=True)
    installed = app / SUPPORT / receipt.name
    shutil.copy2(receipt, installed)
    inventory = json.loads((app / INVENTORY).read_text())
    inventory["files"].append({"path": receipt.name, "sha256": file_digest(installed), "size": installed.stat().st_size})
    (app / INVENTORY).write_text(json.dumps(inventory, indent=2, sort_keys=True) + "\n")


def copy_guest_tree(source, destination):
    # Keep the clean guest tree immutable. APFS clones let a new staging
    # directory share its data blocks until a file is replaced or written.
    if sys.platform == "darwin" and source.stat().st_dev == destination.parent.stat().st_dev:
        if destination.exists() or destination.is_symlink():
            raise FileExistsError(destination)
        subprocess.run(["/bin/cp", "-cRp", source.resolve(strict=True), destination], check=True)
    else:
        shutil.copytree(source, destination, symlinks=True)
    links = []
    for folder, directories, files in os.walk(destination):
        for name in directories + files:
            path = Path(folder) / name
            if not path.is_symlink():
                continue
            target = Path(os.readlink(path))
            resolved = Path(os.path.normpath(destination / target.relative_to("/")
                                             if target.is_absolute() else path.parent / target))
            if not resolved.is_relative_to(destination):
                raise ValueError(f"Guest tree link escapes its root: {path.relative_to(destination)}")
            if target.is_absolute():
                relative = os.path.relpath(resolved, path.parent)
                path.unlink()
                path.symlink_to(relative)
            links.append((path, resolved))
    for path, target in links:
        if path.exists():
            continue
        if target.is_relative_to(destination / "usr/share/man"):
            # Debian slim leaves alternatives for man pages it omits.
            path.unlink()
        else:
            raise ValueError(f"Guest tree has an unresolved link: {path.relative_to(destination)}")


def install_linux_graphics(archive, support, lock, identity):
    """Extract only the ARM64 Neptune/DXMT renderer, its guest DLLs and notices."""
    if file_digest(archive) != lock["sha256"]:
        raise ValueError("The Linux graphics archive does not match the pinned revision")
    remaining = dict(lock["files"])
    with tarfile.open(archive, "r|xz") as package:
        for item in package:
            relative = item.name.partition("/")[2]
            if relative not in remaining or not item.isfile():
                continue
            destination = support / relative.removeprefix("linux/")
            destination.parent.mkdir(exist_ok=True, parents=True)
            with destination.open("xb") as out:
                shutil.copyfileobj(package.extractfile(item), out)
            if file_digest(destination) != remaining.pop(relative):
                raise ValueError(f"Incorrect graphics component {relative}")
            if relative.startswith("linux/graphics/"):
                destination.chmod(0o755)
                subprocess.run(["/usr/bin/codesign", "--force", "--sign", identity, "--timestamp=none",
                                str(destination)], check=True)
    if remaining:
        raise ValueError("Incomplete Linux graphics archive")
    shutil.copy2(ROOT / "LICENSE", support / "licenses/linux/GPL-3.0.txt")


def install_linux_resident(app, host, revisions, identity):
    module = host / "libReadyLinuxResident.dylib"
    receipt = host / "resident.json"
    if not (app / "Contents/MacOS/ReadyEngine").is_file():
        return {}
    if not any(path.exists() or path.is_symlink() for path in (module, receipt)):
        return {}
    if any(path.is_symlink() or not path.is_file() for path in (module, receipt)):
        raise ValueError("Incomplete Linux resident module or receipt")
    bridge = ROOT / "Engine/LinuxWine/bridge"
    sources = ("bridge/ReadyLinuxResident.h", "bridge/ReadyLinuxResident.inc", "bridge/ReadyLinuxRun.inc", "bridge/ReadyLinuxChild.inc",
               "bridge/ReadyStallLog.h", "bridge/ReadyStallLog.cpp", "vulkan/ReadyVkCommands.h")
    expected = {"host": revisions["host"], "resident": revisions["resident"], "sha256": file_digest(module),
                "sources": {name: file_digest(ROOT / "Engine/LinuxWine" / name) for name in sources}}
    if json.loads(receipt.read_text()) != expected:
        raise ValueError("The Linux resident module does not match the pinned build or bridge sources")
    installed = app / "Contents/Frameworks" / module.name
    if installed.exists() or installed.is_symlink():
        raise FileExistsError(installed)
    shutil.copy2(module, installed)
    subprocess.run(["/usr/bin/codesign", "--force", "--sign", identity, "--timestamp=none", installed], check=True)
    result = {"residentModule": {**expected, "signedSHA256": file_digest(installed)}}
    loader = host / "libvulkan.so.1"
    manifest = host / "vulkan.json"
    if any(path.exists() or path.is_symlink() for path in (loader, manifest)):
        if any(path.is_symlink() or not path.is_file() for path in (loader, manifest)):
            raise ValueError("Incomplete Linux Vulkan guest library")
        sources = ("bridge/ReadyLinuxResident.h", "vulkan/ReadyVkCommands.h", "vulkan/generate.py", "vulkan/guest.c")
        expected = {"abi": 2, "target": "x86_64-linux", "sha256": file_digest(loader),
                    "sources": {name: file_digest(ROOT / "Engine/LinuxWine" / name) for name in sources}}
        if json.loads(manifest.read_text()) != expected:
            raise ValueError("The Linux Vulkan guest library does not match the bridge sources")
        directory = app / SUPPORT / "LinuxWine/vulkan"
        directory.mkdir()
        shutil.copy2(loader, directory / loader.name)
        shutil.copy2(ROOT / "LICENSES/third-party/vulkan/Vulkan-Headers-MIT.txt", directory)
        result["residentVulkan"] = expected
        # The CUDA driver API for the same processes, in the same directory (LD_LIBRARY_PATH).
        cuda, cuda_manifest = host / "libcuda.so.1", host / "cuda.json"
        if cuda.exists() or cuda_manifest.exists():
            if any(path.is_symlink() or not path.is_file() for path in (cuda, cuda_manifest)):
                raise ValueError("Incomplete Linux CUDA guest library")
            sources = ("bridge/ReadyLinuxResident.h", "bridge/ReadyLinuxCuda.h", "cuda/guest.c")
            expected_cuda = {"abi": 1, "target": "x86_64-linux", "sha256": file_digest(cuda),
                             "sources": {name: file_digest(ROOT / "Engine/LinuxWine" / name) for name in sources}}
            if json.loads(cuda_manifest.read_text()) != expected_cuda:
                raise ValueError("The Linux CUDA guest library does not match the bridge sources")
            shutil.copy2(cuda, directory / cuda.name)
            result["residentCuda"] = expected_cuda
        if (host / "resident-child.json").exists():
            tools = ("ready-child", "ready-filter.exe")
            sources = ("resident_child.c", "resident_filter.c")
            expected = {"version": 2, "files": {name: file_digest(host / name) for name in tools},
                        "sources": {name: file_digest(bridge / name) for name in sources}}
            if (any((host / name).is_symlink() for name in (*tools, "resident-child.json")) or
                    json.loads((host / "resident-child.json").read_text()) != expected):
                raise ValueError("Invalid Linux rendering child receipt")
            for name in tools:
                shutil.copy2(host / name, directory / name)
            result["residentChild"] = expected
    apple = host / "libReadyLinuxApple.dylib"
    notice = host / "apple-NOTICE"
    receipt = host / "apple.json"
    if any(path.exists() or path.is_symlink() for path in (apple, notice, receipt)):
        if any(path.is_symlink() or not path.is_file() for path in (apple, notice, receipt)):
            raise ValueError("Incomplete resident Apple transport")
        expected = {"apple": revisions["apple"], "sha256": file_digest(apple), "noticeSHA256": file_digest(notice),
                    "adapterSHA256": file_digest(ROOT / "Engine/LinuxWine/apple/ReadyNeptune.inc")}
        if json.loads(receipt.read_text()) != expected:
            raise ValueError("The Apple transport does not match the pinned build or adapter")
        installed = app / "Contents/Frameworks" / apple.name
        if installed.exists() or installed.is_symlink():
            raise FileExistsError(installed)
        shutil.copy2(apple, installed)
        subprocess.run(["/usr/bin/codesign", "--force", "--sign", identity, "--timestamp=none", installed], check=True)
        shutil.copy2(notice, app / SUPPORT / "LinuxWine/apple-NOTICE")
        result["residentApple"] = {**expected, "signedSHA256": file_digest(installed)}
    return result


def install_linux_mono(archive, support, lock):
    """Wine's shared read-only CLR. No MSI or network access at game startup."""
    wine_addons.install_mono(archive, support / "wine", support / "licenses/wine-mono", lock, ("x86_64",))


def install_linux_gecko(support):
    receipt = support / "runtime.json"
    if receipt.resolve() != receipt:
        raise ValueError(f"Unexpected linked Linux Wine receipt: {receipt}")
    payload = json.loads(receipt.read_text())
    windows = payload.get("windowsArchitectures", ["x86_64"])
    architectures = ("x86", "x86_64") if "i386" in windows or "x86" in windows else ("x86_64",)
    payload["wineGecko"] = wine_addons.install_gecko(support / "wine", architectures)
    receipt.write_text(json.dumps(payload, indent=2) + "\n")


def install_linux_wine(app, package, identity):
    revisions = json.loads((ROOT / "Engine/LinuxWine/source.json").read_text())
    host = package / "host/fexdarwin-run"
    host_receipt = json.loads((package / "host/build.json").read_text())
    wine = package / "wine"
    root = package / "rootfs"
    if host_receipt != {**revisions["host"], "sha256": file_digest(host)} or host.is_symlink():
        raise ValueError("The Linux host does not match the pinned Ready build receipt")
    wine_receipt = json.loads(subprocess.check_output([
        sys.executable, "-B", ROOT / "Engine/LinuxWine/wine_layout.py",
        "--wine", wine, "--root", root, "--vulkan",
    ]))
    preview = revisions.get("winePreview")
    if preview and wine_receipt["commit"] == preview["wine"]["commit"]:
        wine_source, mono = preview["wine"], preview["mono"]
    else:
        wine_source, mono = revisions["wine"], revisions["wineMono"]
    if not (root / "usr/lib/x86_64-linux-gnu/ld-linux-x86-64.so.2").is_file():
        raise ValueError("The secondary runtime requires a Debian AMD64 guest root")
    support = app / SUPPORT / "LinuxWine"
    support.mkdir()
    resident = install_linux_resident(app, host.parent, revisions, identity)
    install_linux_graphics(package / "graphics.tar.xz", support, revisions["graphics"], identity)
    copy_guest_tree(root, support / "rootfs")
    copy_guest_tree(wine, support / "wine")
    # Ready's XInput (Engine/LinuxWine/xinput) in place of Wine's: the pads straight from memory.
    xinput = app / "Contents/Resources/Engine/windows/ready-xinput/x64"
    if xinput.is_dir():
        for library in sorted(xinput.glob("*.dll")):
            target = support / "wine/lib/wine/x86_64-windows" / library.name
            if not target.is_file():
                raise ValueError(f"Wine has no {library.name} to replace")
            target.unlink()
            shutil.copy2(library, target)
    install_linux_mono(package / "wine-mono.tar.xz", support, mono)
    notices = support / "HostNotices"
    notices.mkdir()
    for name in ("LICENSE", "NOTICE", "FEX-LICENSE"):
        shutil.copy2(host.parent / name, notices / name)
    helper = app / "Contents/Helpers/ReadyLinuxGuestHost"
    helper.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(host, helper)
    subprocess.run(["/usr/bin/codesign", "--force", "--sign", identity, "--identifier", "app.ready.linuxguest",
                    str(helper)], check=True)
    (support / "runtime.json").write_text(json.dumps({
        "profile": "ready-linux-x64-eac-v1", "hostSHA256": file_digest(helper),
        "hostSource": revisions["host"], "wineSource": wine_source, "graphics": revisions["graphics"],
        "wineMono": mono, "tlsSHA256": revisions["tlsReceiptSHA256"],
        "windowsArchitectures": wine_receipt.get("windowsArchitectures", ["x86_64"]),
        **({"prefixGraphics": wine_receipt["prefixGraphics"]} if "prefixGraphics" in wine_receipt else {}),
        **({"clientLibrariesSHA256": wine_receipt["clientLibrariesSHA256"]}
           if "clientLibrariesSHA256" in wine_receipt else {}),
        **({"loaderSHA256": wine_receipt["loaderSHA256"]} if "loaderSHA256" in wine_receipt else {}),
        **resident,
    }, indent=2) + "\n")
    install_linux_gecko(support)
    inventory_path = app / INVENTORY
    if inventory_path.is_file():
        inventory = json.loads(inventory_path.read_text())
        inventory["linuxWineRuntimeIncluded"] = True
        receipt = support / "runtime.json"
        inventory["files"].append({"path": receipt.relative_to(app / SUPPORT).as_posix(),
                                   "sha256": file_digest(receipt), "size": receipt.stat().st_size})
        inventory_path.write_text(json.dumps(inventory, indent=2, sort_keys=True) + "\n")


def verified_store_worker(previous):
    """Only reuse a sealed native-only build with matching support inputs."""
    inputs = ["Scripts/store_runtime.lock.json", "Scripts/build_store_runtime.py",
              "Scripts/build_steam_wine_host.py", "Scripts/steam_wine_guardian.c",
              "StoreBridge/dependencies.lock.json"]
    if any((previous / "StoreTools" / folder).exists() for folder in ("SteamBridge", "DepotDownloader", "dotnet")):
        raise ValueError("Rebuild the store runtime once without --reuse-bundled-stores")
    if not (previous / "StoreTools").is_dir():
        raise ValueError("--reuse-bundled-stores needs a complete app as --resident-engine: this one has no store tools")
    for name in inputs:
        if file_digest(previous / name) != file_digest(ROOT / name):
            raise ValueError(f"Store input changed, rebuild without --reuse-bundled-stores: {name}")
    for name in ("runtime.json", "files.json"):
        if not (previous / "StoreTools" / name).is_file():
            raise ValueError("The signed resident input lacks the store runtime")
    return previous / "Build/ReadySteamWineHost"


def update_browser_host(contents, sdk, identity, work):
    """Refresh an old resident stub without rebuilding or modifying its GPU drivers."""
    native = contents / "MacOS/ReadyEngine"
    if not native.is_file():
        return
    if native.is_symlink():
        raise ValueError("Unexpected ReadyEngine symlink")
    image = native.read_bytes()
    if (b"/Frameworks/WebKit.framework/Versions/A/WebKit" in image and
            b"DYLD_FRAMEWORK_PATH=@executable_path/../Frameworks" in image):
        return
    spec = spec_from_file_location("ready_host", ROOT / "Engine/Host/build.py")
    host = module_from_spec(spec)
    spec.loader.exec_module(host)
    executable = work / "ReadyEngine"
    host.compile_executable(executable, sdk / "include")
    # Keep exactly the provisioned input's identifier and entitlements.
    # sign_ready will preserve these when sealing the outer bundle.
    entitlements = work / "resident.plist"
    entitlements.write_bytes(subprocess.check_output(
        ["/usr/bin/codesign", "-d", "--entitlements", "-", "--xml", native], stderr=subprocess.DEVNULL))
    original = plistlib.loads(entitlements.read_bytes())
    identifier = plistlib.loads((contents / "Info.plist").read_bytes())["CFBundleIdentifier"]
    subprocess.run(["/usr/bin/codesign", "--force", "--sign", identity, "--timestamp=none",
                    "--identifier", identifier, "--entitlements", entitlements, executable], check=True)
    actual = subprocess.check_output(["/usr/bin/codesign", "-d", "--entitlements", "-", "--xml", executable],
                                     stderr=subprocess.DEVNULL)
    if plistlib.loads(actual) != original:
        raise ValueError("The rebuilt host changed its entitlements")
    executable.replace(native)


def install_hdr_display(app, engine_build, identity, work):
    """Update an older resident package using its matching kernel and Qt SDK."""
    import build_display_library
    contents = app / 'Contents'
    assets = contents / 'Resources/ReadyExternalDisplay'
    if not (contents / 'Helpers/ReadyGPUOwner').is_file() or assets.is_symlink() or not assets.is_dir():
        raise ValueError('HDR output requires a shared resident display engine')
    modules = contents / 'Resources/Engine/linux/nvidia/modules'
    for deployed in modules.glob('*.ko'):
        built = engine_build / 'nvidia/modules' / deployed.name
        if not built.is_file() or file_digest(deployed) != file_digest(built):
            raise ValueError(f'HDR kernel build does not match {deployed.name}')
    qt = Path(os.environ.get('READY_QT_DIR', '/opt/homebrew/opt/qt'))
    fresh = work / 'hdr'
    subprocess.run([sys.executable, '-B', ROOT / 'Engine/Backend/SharedLKL/build.py',
                    '--engine-build', engine_build, '--output', fresh], check=True)
    client = fresh / 'ReadyLibraryClient'
    build_display_library.build_library_client(client, qt, engine_build / 'vulkan/include')
    build_display_library.build_hdr_shaders(qt, assets)
    # A provisioned engine already carries these Qt frameworks. Do not
    # depend on Homebrew search paths on the destination Mac.
    edits = ['-delete_rpath', str(qt / 'lib')]
    for line in subprocess.check_output(['otool', '-L', client], text=True).splitlines()[1:]:
        dep = line.split(' (compatibility')[0].strip()
        if dep.startswith(('/System/', '/usr/lib/', '@')):
            continue
        if '.framework/' not in dep:
            raise ValueError('Unexpected display dependency: ' + dep)
        match = dep.split('.framework/')[0].split('/')[-1] + '.framework/' + dep.split('.framework/')[1]
        if not match.startswith('Qt') or not (contents / 'Frameworks' / match).is_file():
            raise ValueError('Missing bundled dependency: ' + match)
        edits.extend(['-change', dep, '@loader_path/../Frameworks/' + match])
    subprocess.run(['xcrun', 'install_name_tool', *edits, client], check=True)
    for name in ('MacOS/ReadyLibraryClient', 'Frameworks/ReadyGPUClient.dylib',
                 'Frameworks/ReadyGPUOwner.dylib', 'Helpers/ReadyGPUOwner'):
        destination = contents / name
        if destination.is_symlink() or not destination.is_file():
            raise ValueError('Missing regular resident component: ' + name)
        shutil.copy2(fresh / destination.name, destination)
        # SharedLKL signs its helper with the specific owner entitlements.
        if not name.startswith('Helpers/'):
            subprocess.run(['codesign', '--force', '--sign', identity, '--timestamp=none',
                            '--identifier', destination.stem, destination], check=True)
        subprocess.run(['codesign', '--verify', '--strict', destination], check=True)


def nvidia_archive(engine):
    lock = json.loads((ROOT / "Engine/NVIDIA/source.json").read_text())["open-gpu-kernel-modules"]
    archive = Path(os.environ.get("READY_NV_ARCHIVE", engine.parent / "work/sources" / lock["file"]))
    return archive if archive.is_file() else None


def shared_recipe():
    spec = spec_from_file_location('ready_gpu_admission', ROOT / 'Engine/Backend/SharedLKL/build.py')
    module = module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def update_native_owner(contents, engine):
    """Refresh admission only: the door for titles is in the helper. Existing owner and client libraries stay byte-identical."""
    owner = contents / "Helpers/ReadyGPUOwner"
    if owner.is_symlink() or not owner.is_file():
        raise ValueError("Missing canonical GPU owner")
    if b'RK_TITLE door=' in owner.read_bytes():
        return
    module = shared_recipe()
    def rights(path):
        result = subprocess.check_output(['/usr/bin/codesign','-d','--entitlements','-','--xml',path],
                                         stderr=subprocess.DEVNULL)
        return plistlib.loads(result)
    if rights(owner) != module.OWNER_RIGHTS:
        raise ValueError("Unexpected GPU owner entitlements")
    with tempfile.TemporaryDirectory(dir=owner.parent) as directory:
        tmp = Path(directory)
        headers = tmp / 'uapi'
        module.ioctl_headers(engine / "nvidia/source", nvidia_archive(engine), headers)
        helper = tmp / module.OWNER
        module.clang('-arch', 'arm64', *module.owner_arguments(engine, headers), '-o', helper)
        module.sign(helper, module.OWNER_RIGHTS)
        if rights(helper) != rights(owner):
            raise ValueError("Admission update changed GPU owner entitlements")
        helper.replace(owner)


def build_driver_translator(work):
    """ready-elf-aot, a crate without dependencies. Ready runs it before a title that has the renderer in its own process."""
    crate = ROOT / "Engine/NativeGames/aot"
    env = dict(os.environ, CARGO_TARGET_DIR=str(work / "aot"), MACOSX_DEPLOYMENT_TARGET="14.0")
    env.setdefault("CARGO_BUILD_JOBS", "4")
    native = Path.home() / ".rustup/toolchains/stable-aarch64-apple-darwin/bin"
    if (native / "rustc").is_file() and not env.get("RUSTC"):
        env["PATH"] = str(native) + os.pathsep + env["PATH"]
    subprocess.run(["cargo", "build", "--release", "--locked", "--offline"], cwd=crate, env=env, check=True)
    return work / "aot/release/ready-elf-aot"


def install_native_games(app, work_root):
    """The renderer ships beside Ready's other owner-admitted clients: as a program, and as a
    library for the title's own process with the client library and the translator it needs."""
    contents = app / "Contents"
    if not (contents / "Helpers/ReadyGPUOwner").is_file():
        return
    for lib in ("ReadyGPUClient.dylib", "ReadyVulkanPresent.dylib", "libvulkan.1.dylib",
                "ReadyPyrowave.dylib", "libpyrowave-shared.1.dylib"):
        binary = contents / "Frameworks" / lib
        if binary.is_symlink() or not binary.is_file():
            raise ValueError(f"Native game renderer needs bundled {lib}")
    engine = Path(os.environ.get("READY_ENGINE_OUTPUT", ROOT / "Build/Engine"))
    headers = Path(os.environ.get("READY_VULKAN_DIR", engine / "vulkan")) / "include"
    pyro = Path(os.environ.get("READY_PYROWAVE_DIR", engine / "pyrowave"))
    spec = spec_from_file_location("ready_native_builder", ROOT / "Engine/NativeGames/build.py")
    builder = module_from_spec(spec)
    spec.loader.exec_module(builder)
    cache = Path(os.environ.get("READY_NATIVE_GAMES_WORK", work_root / "native-games/build"))
    update_native_owner(contents, engine)
    helper = builder.build(cache, headers, pyro)
    client = cache / "client"
    client.mkdir(mode=0o700, exist_ok=True)
    for src, dst in ((helper, contents / "MacOS" / helper.name),
                     (helper.parent / "ReadyNativeLocal.dylib", contents / "Frameworks/ReadyNativeLocal.dylib"),
                     (shared_recipe().build_modern_client(engine, client, nvidia_archive(engine)),
                      contents / "Frameworks/ReadyModernGPUClient.dylib"),
                     (build_driver_translator(cache), contents / "Helpers/ready-elf-aot"),
                     (helper.parent / "ReadyNativeGPU-Licenses.txt", contents / "Resources/ReadyNativeGPU-Licenses.txt")):
        if dst.is_symlink() or not dst.resolve().is_relative_to(contents.resolve()):
            raise ValueError("Unexpected native renderer destination")
        shutil.copy2(src, dst)


def install_webkit(app, products, identity, work):
    def module(name, filename):
        spec = spec_from_file_location(name, ROOT / "Engine/WebKit" / filename)
        result = module_from_spec(spec)
        spec.loader.exec_module(result)
        return result

    receipt = products / "ready-webkit.json"
    if not receipt.is_file() or json.loads(receipt.read_text()) != module("webkit_build", "build.py").fingerprint():
        raise ValueError("Build the pinned browser with Engine/WebKit/build.py before packaging Ready")
    contents = app / "Contents"
    sdk = Path(os.environ.get("READY_VULKAN_DIR") or
               Path(os.environ.get("READY_ENGINE_OUTPUT", ROOT / "Build/Engine")) / "vulkan")
    if (contents / "MacOS/ReadyEngine").is_file():
        update_browser_host(contents, sdk, identity, work)
    if (contents / "Helpers/ReadyGPUOwner").is_file():
        if not (sdk / "include/vulkan/vulkan.h").is_file():
            raise ValueError("Set READY_VULKAN_DIR to the Vulkan output of the engine build")
        cache = products.parents[2]
        for target in ("Video", "Raster", "WebGL", "WebGPU"):
            # CMake and Cargo keep their pinned dependency trees outside
            # the transient application bundle and the source checkout.
            output = {"WebGL": cache / "web-gl", "WebGPU": cache / "web-gpu"}.get(target, work / ("web-" + target.lower()))
            helper = module("web_" + target.lower(), target + "/build.py").build(output, sdk / "include")
            destination = contents / "MacOS" / helper.name
            if destination.is_symlink():
                raise ValueError(f"Unexpected {destination.name} symlink")
            shutil.copy2(helper, destination)
    browser = module("webkit_package", "package.py")
    # A reusable signed Ready build can already have a complete WebKit.
    # Move only its browser products out of the temporary application copy.
    # Leave unrelated framework collisions to the package validator.
    notices = contents / "Resources/WebKit-Licenses"
    if (contents / "MacOS/ReadyEngine").is_file() and notices.is_dir() and not notices.is_symlink():
        previous = work / "previous-browser"
        previous.mkdir()
        names = [name + ".framework" for name in (*browser.FRAMEWORKS, "_WebKit_SwiftUI")]
        for item in [notices, *(contents / "Frameworks" / name for name in [*names, *browser.LIBRARIES])]:
            if item.is_symlink() or not item.resolve().is_relative_to(contents.resolve()):
                raise ValueError(f"Unexpected resident browser path: {item.name}")
            if item.exists():
                item.rename(previous / item.name)
    browser.install(app, products, identity)
    if (contents / "MacOS/ReadyWebVideo").is_file():
        script = module("ready_remote", "Remote/build.py").build(products.parents[2] / "remote")
        resources = contents / "Resources"
        destination = resources / script.name
        if destination.is_symlink():
            raise ValueError("Unexpected ReadyRemote.js symlink")
        shutil.copy2(script, destination)
        shutil.copy2(ROOT / "Engine/WebKit/Remote/notices.txt", resources / "WebKit-Licenses/Remote.txt")


def build(engine=None, display_library=None, resident_engine=None, linux_wine_runtime=None, stage_only=False,
          reuse_stores=False, recorder=None, development=False):
    work_root = Path(os.environ.get("READY_WEBKIT_WORK", ROOT.parent)).resolve()
    products = work_root / "WebKit/WebKitBuild/Release"
    OUTPUT.parent.mkdir(parents=True, exist_ok=True)
    with (OUTPUT.parent / ".ready-build.lock").open("a") as lock:
        try:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError as error:
            raise RuntimeError("Ready is already being built in this checkout.") from error
        if reuse_stores and not resident_engine:
            raise ValueError("--reuse-bundled-stores requires --resident-engine")
        if recorder and not resident_engine:
            raise ValueError("--recorder requires --resident-engine")
        prepare_ready_steam()
        native_worker = windows_worker()
        if native_worker is None:
            raise ValueError("Build ReadySteamHost.exe and select it with READY_STEAM_WINDOWS_HOST")
        from stage_ready_epic import READY_EPIC_FRAMEWORK
        if not (READY_EPIC_FRAMEWORK / "ReadyEpic").is_file():
            raise ValueError("Build ReadyEpic before packaging")
        client_settings()
        prepare_ready_xbox()
        if not (products / "ready-webkit.json").is_file():
            subprocess.run([sys.executable, ROOT / "Engine/WebKit/build.py", "--work", work_root], check=True)
        frontend, sensors_helper = compile_frontend(resident_engine is not None)
        compile_helpers()
        engine = Path(resident_engine or engine) if (resident_engine or engine) else build_engine()
        if not (engine / "Contents/MacOS/ReadyEngine").is_file():
            raise FileNotFoundError(f"No ReadyEngine.app at {engine}")
        with tempfile.TemporaryDirectory(prefix=".ready-build-", dir=OUTPUT.parent) as temp:
            work = Path(temp)
            app = work / OUTPUT.name
            identity = os.environ.get("READY_SIGN_IDENTITY")
            if resident_engine:
                identity = identity or resident_signing_identity(engine)
                stage_resident_engine(engine, app, frontend)
                if hdr_build := os.environ.get("READY_HDR_ENGINE_BUILD"):
                    install_hdr_display(app, Path(hdr_build).resolve(), identity, work)
            else:
                (app / EXECUTABLE).parent.mkdir(parents=True)
                shutil.copy2(frontend, app / EXECUTABLE)
                shutil.copy2(INFO_SOURCE, app / INFO)
            shutil.copy2(sensors_helper, app / "Contents/MacOS" / SENSORS_HELPER)
            (app / "Contents/Library/LaunchDaemons").mkdir(parents=True, exist_ok=True)
            shutil.copy2(SENSORS_PLIST, app / "Contents/Library/LaunchDaemons" / SENSORS_PLIST.name)
            if reuse_stores:
                worker_root = verified_store_worker(work / "previous-support")
                guardian = None
            else:
                worker_root = work / "steam-worker"
                guardian = build_guardian(worker_root / "ready-steam-wine-guardian")
            package_frontend.stage(app / SUPPORT, steam_worker=worker_root, steam_guardian=guardian,
                                   steam_native_worker=native_worker, steam_native_worker_x86=windows_worker("x86"))
            if resident_engine:
                engine_resources = app / "Contents/Resources/Engine"
                wine_addons.install_darwin_addons(engine_resources / "wine")
                record_engine_inventory(app, engine_resources, resident=True)
                previous = work / "previous-support"
                install_recorder(app, recorder, identity)
                for name in ("THIRD_PARTY_BINARIES.md", "debian-sources.json"):
                    if (previous / name).is_file():
                        shutil.copy2(previous / name, app / SUPPORT / name)
                record_deployed_libraries(app)
                if not linux_wine_runtime and (previous / "LinuxWine/runtime.json").is_file():
                    (previous / "LinuxWine").rename(app / SUPPORT / "LinuxWine")
                    install_linux_gecko(app / SUPPORT / "LinuxWine")
                    manifest = json.loads((app / INVENTORY).read_text())
                    manifest["linuxWineRuntimeIncluded"] = True
                    receipt = app / SUPPORT / "LinuxWine/runtime.json"
                    manifest["files"].append({"path": "LinuxWine/runtime.json",
                                              "sha256": file_digest(receipt), "size": receipt.stat().st_size})
                    (app / INVENTORY).write_text(json.dumps(manifest, indent=2, sort_keys=True) + "\n")
            else:
                install_engine(app, engine)
            if display_library is not None:
                install_display_library(app, display_library)
            install_ready_steam(app)
            install_ready_epic(app)
            install_ready_xbox(app)
            # A reused engine may predate the current launcher permissions and header.
            external = app / "Contents/Resources/ReadyExternalDisplay"
            export = os.environ.get("READY_COLOR_BENDS_DIR")
            if external.is_dir():
                scenes = ROOT / "Engine/Host/DisplayLibrary"
                for scene in external.glob("Ready*.qml"):  # of an older app, no longer part of Ready
                    if not (scenes / scene.name).is_file():
                        scene.unlink()
                for source in [*scenes.glob("Ready*.qml"), scenes / "ReadyStrings.js"]:
                    shutil.copy2(source, external / source.name)
                qsb = shutil.which("qsb")
                qt_root = Path(os.environ.get("READY_QT_DIR") or
                               (str(Path(qsb).resolve().parents[1]) if qsb else "/opt/homebrew/opt/qt"))
                if (qt_root / "bin/qsb").is_file():
                    build_color_backdrop.build(external, qt_root, Path(export) if export else None)
                elif export:
                    raise FileNotFoundError("Set READY_QT_DIR to Qt with qsb to package the Color Bends export.")
            else:
                build_color_backdrop.build(external, None, Path(export) if export else None)
            tool = shutil.which("qsb") or str(Path(os.environ.get("READY_QT_DIR", "/opt/homebrew/opt/qt")) / "bin/qsb")
            build_setup_paint.build(app / "Contents/Resources/SetupPaint", tool)
            configure_branding(app, work)
            build_interface_sounds.stage(app / "Contents/Resources")
            fonts = app / "Contents/Resources/Fonts"
            fonts.mkdir(exist_ok=True)
            for name in ("Geist-ExtraBold.ttf", "Geist-OFL.txt"):
                shutil.copy2(ROOT / "Resources/Fonts" / name, fonts / name)
            # READY_SIGN_IDENTITY (a Developer ID or Apple Development identity) gives Ready and its
            # sensors helper a team signature: the helper only serves code signed by the same team.
            identity = identity or "-"
            if linux_wine_runtime is not None:
                install_linux_wine(app, linux_wine_runtime, identity)
            if resident_engine:
                check_linux_defaults(app)
                check_apple_driver(app)
            if reuse_stores:
                (previous / "StoreTools").rename(app / SUPPORT / "StoreTools")
                manifest = json.loads((app / INVENTORY).read_text())
                prior = json.loads((previous / "frontend-package.json").read_text())
                for key in ("bundledStoreTools", "pythonRequirement", "storeToolsInventory"):
                    manifest[key] = prior[key]
                (app / INVENTORY).write_text(json.dumps(manifest, indent=2, sort_keys=True) + "\n")
            else:
                build_store_runtime.stage(app)
            if resident_engine and not development:
                saved, kept = strip_debug.lighten(app)
                nvidia_distribution.check(app / "Contents/Resources/Engine")
                print(f"Debug information left out: {saved // 1048576} MB. --development keeps it. "
                      f"{len(kept)} files stay as they were built.")
            install_webkit(app, products, identity, work)
            install_native_games(app, work_root)
            output = OUTPUT.parent / "Unsigned/Ready.app" if stage_only else OUTPUT
            output.parent.mkdir(exist_ok=True)
            if not stage_only:
                sign_ready.sign(app, identity, bool(resident_engine))
                if resident_engine:
                    check_held_code(app)
            publish(app, output, work / "previous.app")
    print(f"Staged for signing: {output}" if stage_only else f"Built {output}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--stage-for-signing", action="store_true", help="prepare Build/Unsigned/Ready.app for Scripts/sign_ready.py")
    parser.add_argument("--reuse-bundled-stores", action="store_true",
                        help="reuse matching native-only store tools from the signed resident input")
    engines = parser.add_mutually_exclusive_group()
    engines.add_argument("--engine", type=Path, help="reuse a signed ReadyEngine.app")
    engines.add_argument("--resident-engine", type=Path, help="assemble a single app from a provisioned host with Qt and Wine")
    parser.add_argument("--display-library", type=Path, help="development assets from build_display_library.py")
    parser.add_argument("--linux-wine-runtime", type=Path, help="development Linux host, Wine, graphics.tar.xz and Debian AMD64 root")
    parser.add_argument("--recorder", type=Path, metavar="DIR",
                        help="output of Engine/Host/Recording/build.py for a resident engine built without it")
    parser.add_argument("--development", action="store_true",
                        help="keep debug information in Linux and Windows files")
    arguments = parser.parse_args()
    try:
        if arguments.resident_engine and arguments.display_library:
            parser.error("--resident-engine includes the display backend and cannot use --display-library")
        build(arguments.engine, arguments.display_library, arguments.resident_engine, arguments.linux_wine_runtime,
              arguments.stage_for_signing, arguments.reuse_bundled_stores, arguments.recorder,
              arguments.development)
    except (OSError, ValueError, RuntimeError, subprocess.SubprocessError) as error:
        sys.exit(f"Ready build failed: {error}")


if __name__ == "__main__":
    main()
