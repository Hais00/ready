# SPDX-License-Identifier: GPL-3.0-only
"""Validate and embed the optional frameworks of the stores before each native signing pass."""
import os
from pathlib import Path
import shutil
import subprocess

ROOT = Path(__file__).resolve().parents[1]
READY_EPIC_DIR = Path(os.environ.get("READY_EPIC_FRAMEWORK_DIR") or ROOT / "Build/ReadyEpic/darwin-arm64").resolve()
READY_EPIC_FRAMEWORK = READY_EPIC_DIR / "ReadyEpic.framework"


def install_framework(app, name, directory, *, host=False):
    """Stage NAME.framework when the compiled launcher links it. Returns whether it does."""
    built = directory / f"{name}.framework"
    destination = app / f"Contents/Frameworks/{name}.framework"
    frontend = (destination.parent / "libReadyLauncherUI.dylib" if
                (app / "Contents/MacOS/ReadyEngine").is_file() else app / "Contents/MacOS/ready")
    libraries = subprocess.check_output(["otool", "-L", frontend], text=True)
    links = {line.strip().split(" (", 1)[0] for line in libraries.splitlines()[1:]
             if line[:1].isspace() and f"{name}.framework/" in line}
    if links and links != {f"@rpath/{name}.framework/Versions/A/{name}"}:
        raise ValueError(f"Unexpected {name} framework install name")
    linked = bool(links)
    if host and not linked:
        return False
    if linked != (built / name).is_file():
        raise ValueError(f"The Swift build and {name} framework disagree. Rebuild the launcher.")
    if destination.is_symlink() or destination.parent.is_symlink():
        raise ValueError(f"Unexpected {name} framework staging symlink")
    if linked:
        if built.is_symlink() or not all((built / relative).is_file() for relative in (
            f"Versions/A/{name}", "Versions/A/Resources/LICENSE.MIT", "Versions/A/Resources/LICENSE",
            "Versions/A/Resources/NOTICE", "Versions/A/Modules/module.modulemap",
        )):
            raise ValueError(f"{name} is missing its binary, module map, licenses or notices")
        for path in built.rglob("*"):
            if path.is_symlink() and (path.readlink().is_absolute() or
                                      not path.resolve(strict=True).is_relative_to(built)):
                raise ValueError(f"Unexpected {name} framework symlink")
    if destination.exists():
        shutil.rmtree(destination)
    if linked:
        shutil.copytree(built, destination, symlinks=True)
        commands = subprocess.check_output(["otool", "-l", frontend], text=True)
        if f"path {directory} (offset " in commands:
            subprocess.run(["install_name_tool", "-delete_rpath", directory, frontend], check=True)
    return linked


def install_ready_epic(app, *, host=False):
    """Stage the framework that matches the compiled launcher."""
    linked = install_framework(app, "ReadyEpic", READY_EPIC_DIR, host=host)
    if host and not linked:
        return

    # Never carry a proprietary runtime across builds by accident.
    worker = app / "Contents/MacOS/ReadyEpicInvites"
    sdk = app / "Contents/Frameworks/libEOSSDK-Mac-Shipping.dylib"
    if worker.parent.is_symlink() or worker.is_symlink() or sdk.is_symlink():
        raise ValueError("Unexpected Epic invites staging symlink")
    enabled = os.environ.get("READY_EPIC_EOS_ENABLED") == "1"
    if enabled and not linked:
        raise ValueError("Epic invites requires a ReadyEpic build")
    for target in (worker, sdk):
        target.unlink(missing_ok=True)
        if enabled:
            source = READY_EPIC_DIR / target.name
            if source.is_symlink() or not source.is_file():
                raise ValueError(f"Build ReadyEpicInvites with the Epic C SDK first (missing {target.name})")
            shutil.copy2(source, target)
