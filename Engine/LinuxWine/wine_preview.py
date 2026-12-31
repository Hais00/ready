# SPDX-License-Identifier: GPL-3.0-only
from pathlib import Path
import hashlib
import shutil
import subprocess
import tempfile

from build_host import HERE, git, pinned_checkout


def verify_preview_tree(root, preview):
    sources = {**preview['wine']['overlay']['sourceFiles'], 'configure': preview['configureSHA256']}
    for relative, expected in sources.items():
        file = root / relative
        if not file.is_file() or file.resolve() != file or hashlib.sha256(file.read_bytes()).hexdigest() != expected:
            raise ValueError(f'Wine preview source differs: {relative}')


def prepare_preview(work, preview):
    lock = preview['wine']
    driver_lock = preview['driversSource']
    source_dir = work / 'wine-source'
    upstream = source_dir / lock['commit']
    drivers = source_dir / driver_lock['commit']
    for path, revision in ((upstream, lock), (drivers, driver_lock)):
        pinned_checkout(path, revision)
        if git(path, 'status', '--porcelain', '--untracked-files=all'):
            raise ValueError(f'Unclean pinned checkout {path}')
    patch = HERE / 'patches/wine12-linux.patch'
    eac_patch = HERE / 'patches/wine12-eac-exports.patch'
    native_syscall_patch = HERE / 'patches/wine12-native-syscall-range.patch'
    exe_base_patch = HERE / 'patches/wine12-exe-base.patch'
    fasthid_patch = HERE / 'patches/wine12-obelisk-fasthid.patch'
    # One file for both of Ready's Wines.
    memory_query_patch = HERE.parent / 'Wine/patches/0011-cache-memory-queries.patch'
    overlay = lock['overlay']
    patch_digest = hashlib.sha256(patch.read_bytes()).hexdigest()
    if patch_digest != overlay['patchSHA256']:
        raise ValueError('Linux Wine preview patch differs from its pin')
    eac_patch_digest = hashlib.sha256(eac_patch.read_bytes()).hexdigest()
    if eac_patch_digest != overlay['eacExportPatchSHA256']:
        raise ValueError('Linux Wine EAC exports patch differs from its pin')
    native_syscall_digest = hashlib.sha256(native_syscall_patch.read_bytes()).hexdigest()
    if native_syscall_digest != overlay['nativeSyscallPatchSHA256']:
        raise ValueError('Linux Wine native syscall range patch differs from its pin')
    exe_base_digest = hashlib.sha256(exe_base_patch.read_bytes()).hexdigest()
    if exe_base_digest != overlay['exeBasePatchSHA256']:
        raise ValueError('Linux Wine exe base patch differs from its pin')
    fasthid_digest = hashlib.sha256(fasthid_patch.read_bytes()).hexdigest()
    if fasthid_digest != overlay['obeliskFastHidPatchSHA256']:
        raise ValueError('Linux Wine Obelisk HID fast path patch differs from its pin')
    memory_query_digest = hashlib.sha256(memory_query_patch.read_bytes()).hexdigest()
    if memory_query_digest != overlay['memoryQueryPatchSHA256']:
        raise ValueError('Memory query cache patch differs from its pin')
    target = source_dir / '-'.join((lock['commit'], patch_digest[:16], eac_patch_digest[:16],
                                  native_syscall_digest[:16], exe_base_digest[:16], fasthid_digest[:16],
                                  memory_query_digest[:16]))
    if not target.exists():
        with tempfile.TemporaryDirectory(prefix='.wine-preview-input-', dir=source_dir) as work_dir:
            stage = Path(work_dir) / 'source'
            stage.mkdir()
            with subprocess.Popen(['git', '-C', upstream, 'archive', 'HEAD'], stdout=subprocess.PIPE) as archive:
                with archive.stdout:
                    subprocess.run(['/usr/bin/tar', '-xf', '-', '-C', stage], stdin=archive.stdout, check=True)
                if archive.wait():
                    raise RuntimeError('Could not export pinned Wine source')
            for name in overlay['drivers']:
                original = drivers / name
                if original.is_dir():
                    shutil.copytree(original, stage / name, symlinks=True)
                else:
                    shutil.copy2(original, stage / name, follow_symlinks=False)
            subprocess.run(['git', 'apply', '--no-index', '--whitespace=nowarn', patch], cwd=stage, check=True)
            subprocess.run(['git', 'apply', '--no-index', '--whitespace=nowarn', eac_patch], cwd=stage, check=True)
            subprocess.run(['git', 'apply', '--no-index', '--whitespace=nowarn', native_syscall_patch],
                           cwd=stage, check=True)
            subprocess.run(['git', 'apply', '--no-index', '--whitespace=nowarn', exe_base_patch], cwd=stage, check=True)
            subprocess.run(['git', 'apply', '--no-index', '--whitespace=nowarn', fasthid_patch], cwd=stage, check=True)
            subprocess.run(['git', 'apply', '--no-index', '--whitespace=nowarn', memory_query_patch], cwd=stage, check=True)
            subprocess.run(['autoconf'], cwd=stage, check=True)
            verify_preview_tree(stage, preview)
            stage.rename(target)
    verify_preview_tree(target, preview)
    return target
