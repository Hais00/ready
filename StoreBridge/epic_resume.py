# SPDX-License-Identifier: GPL-3.0-only
"""Recover a Ready-owned Epic install from files verified against Epic's manifest."""
import logging
import os
from pathlib import Path, PurePosixPath
import sys

from ready_installation import file_digest, owned_file


def relative_name(raw):
    if (not raw or any(char in raw for char in "\\:\x00\r\n") or raw != raw.strip()
            or any(part in ("", ".", "..") for part in raw.split("/"))):
        return None
    path = PurePosixPath(raw)
    return path.as_posix() if not path.is_absolute() else None


def verified_files(target, files):
    complete = []
    total = 0
    for entry in files:
        name = relative_name(entry.filename)
        if name is None or entry.symlink_target:
            continue
        try:
            with owned_file(target, name) as (descriptor, before):
                if before.st_size != entry.file_size:
                    continue
                with os.fdopen(os.dup(descriptor), "rb") as stream:
                    digest = file_digest(stream, "sha1").digest()
                after = os.fstat(descriptor)
                if (before.st_size, before.st_mtime_ns, before.st_ctime_ns) != (
                    after.st_size, after.st_mtime_ns, after.st_ctime_ns
                ):
                    continue
        except (OSError, ValueError):
            continue
        if digest == entry.sha_hash:
            complete.append(f"{digest.hex()}:{name}\n")
            total += entry.file_size
    return complete, total


def manifest_file_identity(manifest):
    return sorted((entry.filename, entry.file_size, entry.sha_hash, entry.symlink_target)
                  for entry in manifest.file_manifest_list.elements)


def recover(app, platform, target):
    from legendary.core import LegendaryCore
    from legendary.lfs.utils import clean_filename

    core = LegendaryCore(timeout=15)
    try:
        if not core.login():
            print("Login failed", flush=True)
            return 1
        game = core.get_game(app, update_meta=True, platform=platform)
        if game is None or game.app_name != app:
            return 1
        raw, _, _, preloaded, secrets = core.get_cdn_manifest(game, platform)
        if preloaded:
            return 1
        manifest = core.load_manifest(raw)
        if not manifest.decrypt(secrets):
            return 1
        files = manifest.file_manifest_list.elements
        verified, total = verified_files(target, files)
        if not verified:
            return None  # The first interrupted file may still be incomplete.
        cache = Path(core.lgd.get_tmp_path())
        receipt = cache / clean_filename(f"{app}.resume")
        receipt.write_text("".join(verified), encoding="utf-8")
        print(f"READY_EPIC_VERIFIED {total}", flush=True)

        if len(verified) != len(files) or platform != "Windows":
            return None  # Continue through Legendary's normal installation.
        # Legendary 0.20.43 import_game fetches a Windows manifest. Avoid the
        # download manager for this already complete Windows installation.
        imported, installed = core.import_game(game, str(target), platform=platform)
        if (imported.meta.build_id != manifest.meta.build_id or installed.platform != platform
                or installed.version != manifest.meta.build_version
                or installed.executable != manifest.meta.launch_exe
                or installed.launch_parameters != manifest.meta.launch_command
                or Path(installed.install_path).resolve() != target
                or manifest_file_identity(imported) != manifest_file_identity(manifest)):
            print("READY_EPIC_RECOVERY_UNCONFIRMED", flush=True)
            return 1
        # The complete authenticated manifest was just verified byte for byte.
        installed.needs_verification = False
        core.install_game(installed)
        print("READY_EPIC_RECOVERY_COMPLETE", flush=True)
        return 0
    finally:
        core.exit()


def main():
    os.umask(0o077)
    logging.disable(logging.CRITICAL)
    app, platform, directory = sys.argv[1:]
    target = Path(directory).resolve(strict=True)
    try:
        status = recover(app, platform, target)
    except Exception:
        print("READY_EPIC_RECOVERY_UNCONFIRMED", flush=True)
        return 1
    if status is not None:
        return status
    args = [sys.executable, "-m", "legendary.cli", "--yes", "install", app,
            "--platform", platform, "--base-path", str(target.parent), "--game-folder", target.name,
            "--skip-dlcs", "--disable-sdl"]
    os.execv(sys.executable, args)


if __name__ == "__main__":
    sys.exit(main())
