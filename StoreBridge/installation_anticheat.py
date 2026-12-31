# SPDX-License-Identifier: GPL-3.0-only
"""Read-only evidence from a store-verified Windows installation."""

import fcntl
import os
import pathlib
import stat

from bridge import BridgeError
from ready_installation import file_digest

VERSION = 4
ENTRY_LIMIT = 50_000
DEPTH_LIMIT = 12

_EAC_FILES = {
    "easyanticheat_eos_setup.exe", "easyanticheat_setup.exe",
    "easyanticheat_eos.exe", "easyanticheat_x64.dll", "easyanticheat_x64.so",
    "easyanticheat_eos_x64.dll", "easyanticheat_x86.dll",
}
_EAC_DIRECTORIES = {"easyanticheat", "easyanticheat_eos"}
_BATTLEYE_FILES = {"beservice.exe", "beservice_x64.exe", "belauncher.exe"}
_SKIP_DIRECTORIES = {".depotdownloader", ".egstore"}


def protected_name(name):
    return name == "start_protected_game.exe" or name.endswith(("_eac.exe", "-eac.exe", "_eac_eos.exe"))


def pinned_launcher(root, relative):
    """Hash only a store-resolved Windows entry inside the verified installation."""
    from launch_resolver import inside, pe_architecture

    try:
        protected = inside(root, relative)
        declared = root / relative
        info = os.lstat(declared)
        if not stat.S_ISREG(info.st_mode) or protected != declared or pe_architecture(protected) != "x86_64":
            return None
        fd = os.open(protected, os.O_RDONLY | os.O_NOFOLLOW)
        with os.fdopen(fd, "rb") as stream:
            observed = os.fstat(stream.fileno())
            if (not stat.S_ISREG(observed.st_mode) or not 1 <= observed.st_size <= 512 * 1024 * 1024
                    or (observed.st_dev, observed.st_ino) != (info.st_dev, info.st_ino)):
                return None
            # APFS may accept store metadata with a different spelling. The
            # native supervisor and the Linux bind need the actual path.
            if hasattr(fcntl, "F_GETPATH"):
                name = fcntl.fcntl(stream.fileno(), fcntl.F_GETPATH, bytes(1024)).split(b"\0", 1)[0]
                canonical = pathlib.Path(os.fsdecode(name))
                if not canonical.is_relative_to(root):
                    return None
                relative = canonical.relative_to(root).as_posix()
            digest = file_digest(stream, "sha256").hexdigest()
            final = os.fstat(stream.fileno())
        if (final.st_size, final.st_mtime_ns) != (observed.st_size, observed.st_mtime_ns):
            return None
        return relative, digest
    except (OSError, BridgeError):
        return None


def walk_installation(root, unreadable):
    try:
        yield from os.fwalk(root, follow_symlinks=False, onerror=unreadable)
    except OSError as error:
        unreadable(error)


def _for_launch(report, root, entry, store, chooser_folders, pins):
    result = dict(report, linuxX64Launcher=None, linuxX64LauncherSHA256=None)
    if store not in ("steam", "epic") or "easyAntiCheat" not in result["providers"] or not isinstance(entry, dict):
        return result
    path = entry.get("executable")
    if not isinstance(path, str) or not path.startswith("/") or entry.get("platform") != "windows":
        return result
    try:
        relative = pathlib.Path(path).relative_to(root)
    except ValueError:
        return result
    if not relative.parts or ".." in relative.parts or relative.suffix.casefold() != ".exe":
        return result
    # Keep the publisher's selected entry, working directory and arguments.
    # An installer, an optional offline mode or another provider's bootstrap
    # is not evidence that the selected game uses Linux EAC.
    name = relative.name.casefold()
    if name in _EAC_FILES or name in _BATTLEYE_FILES:
        return result
    # A store-selected mode chooser can offer a protected launch. Only
    # offer a choice of Wine backend here. Keep the chooser as the image.
    chooser = name == "launcher.exe" and report["protectedBootstrap"] and bool(chooser_folders)
    if not protected_name(name):
        if not report["scanComplete"] or "battlEye" in report["providers"]:
            return result
        if not chooser and (report["protectedBootstrap"] or not report.get("linuxModulePair")):
            return result
    if relative not in pins:
        pins[relative] = pinned_launcher(root, relative.as_posix())
    pinned = pins[relative]
    if pinned and chooser and pathlib.Path(pinned[0]).parent not in chooser_folders:
        return result
    if pinned:
        result["linuxX64Launcher"], result["linuxX64LauncherSHA256"] = pinned
    return result


def scan_launches(root, store, entries):
    """Scan once and bind each result to its own store-resolved executable."""
    providers = set()
    count = 0
    complete = True
    protected_bootstrap = False
    linux_pair = False
    chooser_folders = set()
    root = pathlib.Path(root).resolve()

    def unreadable(_):
        nonlocal complete
        complete = False

    for folder, directories, files, parent_fd in walk_installation(root, unreadable):
        depth = len(pathlib.Path(folder).relative_to(root).parts)
        counted = len(files) + len(directories)
        if count + counted > ENTRY_LIMIT:
            complete = False
            break
        count += counted
        kept = []
        for name in directories:
            key = name.casefold()
            if key in _SKIP_DIRECTORIES:
                continue
            try:
                mode = os.stat(name, dir_fd=parent_fd, follow_symlinks=False).st_mode
            except OSError:
                complete = False
                continue
            if not stat.S_ISDIR(mode):
                continue
            if key in _EAC_DIRECTORIES:
                providers.add("easyAntiCheat")
            if key == "battleye":
                providers.add("battlEye")
            kept.append(name)
        directories[:] = kept if depth < DEPTH_LIMIT else []
        if depth >= DEPTH_LIMIT and kept:
            complete = False
        eac_libraries = set()
        protected_count = 0
        for name in files:
            key = name.casefold()
            if key not in _EAC_FILES and key not in _BATTLEYE_FILES and not protected_name(key):
                continue
            try:
                mode = os.stat(name, dir_fd=parent_fd, follow_symlinks=False).st_mode
            except OSError:
                complete = False
                continue
            if not stat.S_ISREG(mode):
                continue
            if key in _EAC_FILES:
                providers.add("easyAntiCheat")
                eac_libraries.add(key)
            if key in _BATTLEYE_FILES:
                providers.add("battlEye")
            if protected_name(key):
                protected_bootstrap = True
                protected_count += 1
                if key != "start_protected_game.exe":
                    providers.add("easyAntiCheat")
        if {"easyanticheat_x64.dll", "easyanticheat_x64.so"} <= eac_libraries:
            linux_pair = True
        if protected_count == 1:
            chooser_folders.add(pathlib.Path(folder).relative_to(root))
    report = {
        "providers": sorted(providers),
        "scanComplete": complete,
        "protectedBootstrap": protected_bootstrap,
        "linuxModulePair": linux_pair,
    }
    pins = {}
    return [_for_launch(report, root, entry, store, chooser_folders, pins) for entry in entries]


def scan_installation(root, store, game_id, entry=None):
    """Single-entry interface. Game IDs never select or replace the launch image."""
    return scan_launches(root, store, [entry])[0]
