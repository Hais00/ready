# SPDX-License-Identifier: GPL-3.0-only
"""Explicit import of a complete external Epic Windows game. No download fallback."""
import hashlib
import logging
import os
from pathlib import Path
import tempfile

from bridge import BridgeError
from epic_resume import relative_name, verified_files, manifest_file_identity
from install_lock import installation_lease, verify_installation, private_directory
from launch_resolver import epic_installation_record, resolve_installed_launch
from ready_downloads import anticheat_result, atomic, validate_tree
from ready_installation import owned_file


def require_match(value, reason="mismatch"):
    if not value:
        raise BridgeError('epic_import_' + reason, 'Epic installation identity or content changed')


def verify_build(asset, manifest):
    # The build label inside a publisher manifest can name a different
    # pipeline than the storefront app. get_cdn_manifest verifies the bytes
    # against the hash returned for this exact authenticated Windows asset.
    require_match(asset.build_version and asset.build_version == manifest.meta.build_version
                  and manifest.meta.app_name and manifest.meta.build_id, 'build')


def audit(root, manifest):
    entries = manifest.file_manifest_list.elements
    names = [relative_name(item.filename) for item in entries]
    require_match(names and all(names) and not any(item.symlink_target for item in entries), 'paths')
    require_match(len(set(name.casefold() for name in names)) == len(names), 'duplicate')
    verified, total = verified_files(root, entries)
    complete = {line[41:-1] for line in verified}
    missing = [item for item in entries if item.filename not in complete]
    return dict(verifiedBytes=total, verifiedFiles=len(verified), missingFiles=len(missing),
                missingBytes=sum(item.file_size for item in missing),
                missingPaths=[item.filename for item in missing[:32]])


def verify_launcher(root, manifest, selected):
    require_match(selected and selected['architecture'] == 'x86_64')
    path = Path(selected['executable'])
    name = path.relative_to(root).as_posix()
    matches = [f for f in manifest.file_manifest_list.elements if f.filename.casefold() == name.casefold()]
    require_match(len(matches) == 1)
    sha1, sha256 = hashlib.sha1(), hashlib.sha256()
    with owned_file(root, name) as (fd, before):
        with os.fdopen(os.dup(fd), 'rb') as binary:
            for block in iter(lambda: binary.read(1 << 20), b''):
                sha1.update(block)
                sha256.update(block)
        after = path.lstat()
        require_match(os.path.samestat(before, after) and before.st_ctime_ns == after.st_ctime_ns
                      and sha1.digest() == matches[0].sha_hash and before.st_size == matches[0].file_size)
    scan = selected.get('antiCheat') or {}
    if scan.get('linuxX64Launcher'):
        require_match(scan['linuxX64Launcher'].casefold() == name.casefold()
                      and scan['linuxX64LauncherSHA256'] == sha256.hexdigest())
    return sha256.hexdigest()


def import_windows(request):
    from backend import game_config, profile_config, legendary_credentials
    options = request['options']
    app = options['gameID']
    verify_only = options.get('verifyOnly', False)
    require_match(type(verify_only) is bool)
    credentials = request['credentials']
    account = credentials.get('account_id') or credentials.get('accountId')
    require_match(request['store'] == 'epic' and options['platform'] == 'windows' and account
                  and isinstance(app, str) and relative_name(app) == app and '/' not in app, 'request')
    target = Path(options['installDir'])
    require_match(target.is_absolute() and target.resolve(strict=True) == target
                  and target.is_dir() and target.parent != target, 'target')
    metadata = options['metadata']
    require_match(metadata.get('appName') == app and metadata.get('namespace') and metadata.get('catalogItemId'), 'metadata')
    config = game_config(request, profile_config(request))
    previous = epic_installation_record(request, config, config, target)
    with installation_lease(target) as lease, tempfile.TemporaryDirectory(
            dir=os.getenv('READY_STORE_SECRET_PARENT')) as scratch:
        # StoreBridge services exactly one request per process.
        from contextlib import redirect_stdout
        with open(os.devnull, 'w') as silent, redirect_stdout(silent):
            logging.disable(logging.CRITICAL)
            private = Path(scratch) / 'legendary-config'
            private_directory(private)
            atomic(private / 'user.json', credentials)
            os.environ['LEGENDARY_CONFIG_PATH'] = str(private)
            from legendary.core import LegendaryCore
            core = LegendaryCore(timeout=20)
            try:
                if not core.login():
                    raise BridgeError('authentication_required', 'Sign in to Epic before importing')
                require_match(core.lgd.userdata['account_id'] == account and not core.egl_sync_enabled, 'session')
                asset = core.get_asset(app, platform='Windows', update=True)
                require_match(asset.app_name == app and asset.namespace == metadata['namespace']
                              and asset.catalog_item_id == metadata['catalogItemId'], 'asset')
                game = core.get_game(app, update_meta=True, platform='Windows')
                require_match(game and game.app_name == app and not game.is_dlc, 'edition')
                raw, _, _, preloaded, secrets = core.get_cdn_manifest(asset, 'Windows')
                require_match(not preloaded, 'preload')
                manifest = core.load_manifest(raw)
                require_match(manifest.decrypt(secrets), 'decrypt')
                verify_build(asset, manifest)
                validate_tree(target)
                if any(f.is_symlink() for f in target.rglob('*')):
                    raise BridgeError('unsafe_installation', 'External Epic imports require ordinary files')
                result = audit(target, manifest)
                result.update(version=manifest.meta.build_version, complete=False,
                              launcher=manifest.meta.launch_exe, verifiedOnly=verify_only)
                if not result['missingFiles']:
                    imported, installed = core.import_game(game, str(target), platform='Windows')
                    require_match(imported.meta.build_id == manifest.meta.build_id
                                  and imported.meta.app_name == manifest.meta.app_name and installed.app_name == app
                                  and installed.platform == 'Windows' and installed.version == result['version']
                                  and Path(installed.install_path).resolve() == target
                                  and installed.executable == manifest.meta.launch_exe
                                  and installed.launch_parameters == manifest.meta.launch_command
                                  and manifest_file_identity(imported) == manifest_file_identity(manifest))
                    installed.needs_verification = False
                    core.install_game(installed)
                    record = epic_installation_record(request, private, Path(scratch), target)
                    require_match(record and record.get('needs_verification') is False)
                    launch = resolve_installed_launch(request, private, Path(scratch), target)
                    variant = anticheat_result(request, target, launch)['installedVariant']
                    digest = verify_launcher(target, manifest, variant)
                    verify_installation(target, lease.identity)
                    require_match(epic_installation_record(request, config, config, target) == previous)
                    if not verify_only:
                        directory = private_directory(config / 'windows')
                        atomic(directory / 'installed.json', {app: record})
                    result.update(complete=True, installedVariant=variant, launcherSHA256=digest)
            finally:
                core.exit()
            refreshed = legendary_credentials(private, credentials)
            if refreshed:
                result['credentials'] = refreshed
            return result
