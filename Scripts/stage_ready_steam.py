# SPDX-License-Identifier: GPL-3.0-only
"""Build ReadySteam when its sources changed, and stage the same framework for the engine and final frontend."""
import importlib.util
import os
from pathlib import Path
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
RECIPE = ROOT / "Engine/ReadySteam/build.py"
STEAM_DIR = Path(os.environ.get("READY_STEAM_FRAMEWORK_DIR") or ROOT / "Build/ReadySteam/darwin-arm64").resolve()
FRAMEWORK = STEAM_DIR / "ReadySteam.framework"
INSTALL_NAME = "@rpath/ReadySteam.framework/Versions/A/ReadySteam"
DEPS = Path(os.environ.get("READY_STEAM_DEPS_DIR") or ROOT / "Build/ReadySteamDeps/darwin-arm64").resolve()
WINDOWS_DEPS = Path(os.environ.get("READY_STEAM_WINDOWS_DEPS_DIR") or ROOT / "Build/ReadySteamDeps/windows-x64").resolve()


def recipe():
    specification = importlib.util.spec_from_file_location("ready_steam_build", RECIPE)
    module = importlib.util.module_from_spec(specification)
    specification.loader.exec_module(module)
    return module


def prepare_ready_steam():
    """Before the launcher is compiled: Package.swift links the framework that it finds."""
    if not recipe().is_current(STEAM_DIR):
        subprocess.run([sys.executable, RECIPE], check=True)


def require_current(folder, preset):
    """An app never gets a component of other sources than the ones it says it was built from."""
    if not recipe().is_current(folder):
        raise ValueError(f"{folder} is not a build of these ReadySteam sources. Run Engine/ReadySteam/build.py --preset {preset}")


def windows_worker(architecture="x86_64"):
    """Only embed a Windows worker explicitly selected for this build."""
    setting = os.environ.get("READY_STEAM_WINDOWS_HOST" if architecture=="x86_64" else "READY_STEAM_WINDOWS_HOST_X86")
    preset = "windows-x64" if architecture=="x86_64" else "windows-x86"
    built = ROOT / "Build/ReadySteam" / preset / "ReadySteamHost.exe"
    if not setting and built.is_file():
        setting = str(built)
    if not setting:
        return None
    path = Path(setting)
    if not path.is_absolute() or path.resolve(strict=True) != path or not path.is_file():
        raise ValueError("Select the canonical ReadySteamHost.exe built for this revision")
    if path.name != "ReadySteamHost.exe" or not (FRAMEWORK / "ReadySteam").is_file():
        raise ValueError("The native Wine worker requires the native ReadySteam framework")
    require_current(path.parent, preset)
    return path


def copy_notices(directory, destination, *, windows=False):
    notices = directory / "notices"
    required = ["openssl/LICENSE.txt", "protobuf/LICENSE", "steamkit/LICENSE"]
    if windows:
        required += ["zlib/LICENSE", "protobuf/protobuf-29.3-mingw.patch"]
    if notices.is_symlink() or any(not (notices / name).is_file() for name in required) or any(
        item.is_symlink() for item in notices.rglob("*")
    ):
        raise ValueError("Build the pinned ReadySteam dependencies and their notices before packaging")
    shutil.copytree(notices, destination)


def install_ready_steam(app, *, host=False):
    frameworks = app / "Contents/Frameworks"
    destination = frameworks / "ReadySteam.framework"
    frontend = (frameworks / "libReadyLauncherUI.dylib" if
                (app / "Contents/MacOS/ReadyEngine").is_file() else app / "Contents/MacOS/ready")
    imports = subprocess.check_output(["otool", "-L", frontend], text=True)
    links = {line.strip().split(" (", 1)[0] for line in imports.splitlines()[1:]
             if line[:1].isspace() and "ReadySteam.framework/" in line}
    if links and links != {INSTALL_NAME}:
        raise ValueError("Unexpected ReadySteam install name")
    if host and not links:
        return
    if bool(links) != (FRAMEWORK / "ReadySteam").is_file():
        raise ValueError("The Swift build and ReadySteam framework disagree. Rebuild the launcher.")
    if frameworks.is_symlink() or destination.is_symlink():
        raise ValueError("Unexpected ReadySteam staging symlink")
    if destination.exists():
        shutil.rmtree(destination)
    if not links:
        return
    if FRAMEWORK.is_symlink() or not all((FRAMEWORK / "Versions/A" / name).is_file() for name in
                                         ("ReadySteam", "Modules/module.modulemap", "Headers/ReadySteam.h")):
        raise ValueError("ReadySteam framework is missing its implementation or public module")
    require_current(STEAM_DIR, "darwin-arm64")
    # This selector must not pick up a framework built before the transfer ABI.
    exports = subprocess.check_output(["nm", "-gjU", FRAMEWORK / "Versions/A/ReadySteam"], text=True).splitlines()
    if "_rs_auth_select_guard_method" not in exports:
        raise ValueError("Rebuild the ReadySteam framework with Steam Guard method selection")
    if "_rs_content_install" not in exports:
        raise ValueError("Rebuild the ReadySteam framework with its content installer")
    for path in FRAMEWORK.rglob("*"):
        if path.is_symlink() and (path.readlink().is_absolute() or not path.resolve(strict=True).is_relative_to(FRAMEWORK)):
            raise ValueError("ReadySteam contains an external framework link")
    shutil.copytree(FRAMEWORK, destination, symlinks=True)
    commands = subprocess.check_output(["otool", "-l", frontend], text=True)
    if f"path {STEAM_DIR} (offset " in commands:
        subprocess.run(["install_name_tool", "-delete_rpath", STEAM_DIR, frontend], check=True)
    if host:
        return
    support = app / "Contents/Resources/ReadySupport"
    copy_notices(DEPS, support / "LICENSES/ReadySteam")
    if windows_worker():
        copy_notices(WINDOWS_DEPS, support / "LICENSES/ReadySteam-Windows-x64", windows=True)
    executable = STEAM_DIR / "ReadySteamHost"
    if executable.is_file() and not executable.is_symlink():
        installed = support / "ReadySteamHost"
        shutil.copy2(executable, installed)
        installed.chmod(0o755)
