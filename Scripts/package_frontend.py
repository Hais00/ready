#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Stage Ready frontend support and an explicitly selected Wine runtime."""
import argparse
import hashlib
import json
import pathlib
import plistlib
import shutil

ROOT = pathlib.Path(__file__).resolve().parents[1]


def stage(destination, wine_runtime=None, wine_hosting_proofs=(), apple_gptk_runtime=None, *, steam_worker=None, steam_guardian=None,
          steam_native_worker=None, steam_native_worker_x86=None):
    if (wine_hosting_proofs or apple_gptk_runtime is not None) and wine_runtime is None:
        raise RuntimeError('Wine hosting proofs and GPTK require a bundled Wine runtime')
    if destination.exists():
        raise RuntimeError('Frontend support destination must be new')
    destination.mkdir(parents=True)
    # Explicit source roots exclude Vendor, Runtime, Evidence, dependency checkouts,
    # caches, dotnet outputs, user data and separately selected runtime assets.
    sources = []
    source_extensions = {
        'Sources': {'.swift', '.m', '.mm', '.h', '.c'}, 'Overlay': {'.m', '.h'},
        'SessionHost': {'.c', '.h'}, 'Synthetic': {'.swift', '.m', '.c'},
        'Tests': {'.swift', '.py'}, 'Docs': {'.md'},
        'Engine': {'.S', '.c', '.cmake', '.comp', '.config', '.cpp', '.frag', '.h', '.hpp', '.in', '.inc',
                   '.json', '.m', '.md', '.mm', '.modulemap', '.patch', '.proto', '.py', '.qml', '.sh',
                   '.swift', '.txt', '.vert'},
    }
    engine_filenames = {'CMakeLists.txt', 'CMakePresets.json', 'source.json', 'LICENSE'}
    for directory, extensions in source_extensions.items():
        for path in (ROOT / directory).rglob('*'):
            if not path.is_file() or any(part in ('__pycache__', '.build') for part in path.parts):
                continue
            if path.is_relative_to(ROOT / 'Tests/NativeLab') or (
                    path.is_relative_to(ROOT / 'Engine/NativeGames') and 'target' in path.relative_to(ROOT).parts):
                continue
            if path.suffix in extensions or (directory == 'Engine' and path.name in engine_filenames):
                sources.append(path)
    sources.extend((ROOT / 'Engine/WebKit/Remote').glob('*.js'))
    sources.extend(ROOT / 'Engine/WebKit/WebGPU' / name for name in ('Cargo.toml', 'Cargo.lock', 'src/lib.rs'))
    for subdir in ("Engine/NativeGames", "Tests/MetalBench", "Tests/NativeBench", "Tests/NativeGPUChannel", "Tests/NativeHosted", "Tests/NativeNVIDIA"):
        extra = {".rs", ".toml", ".lock", ".metal", ".entitlements"}
        if subdir.startswith("Tests/"):
            extra.update({".m", ".mm", ".h", ".c", ".sh", ".md", ".plist"})
        # Cargo leaves its products in `target` when somebody builds a crate in place.
        sources.extend(path for path in (ROOT / subdir).rglob("*") if path.is_file() and path.suffix in extra
                       and 'target' not in path.relative_to(ROOT / subdir).parts)
    sources.extend((ROOT / 'NativeEmbedding').glob('ReadyNative*'))
    # The laboratory works in its own folder: only its sources, none of its settings, builds or runs.
    sources.extend(path for path in (ROOT / 'Tests/NativeLab').iterdir() if path.is_file() and
                   (path.suffix in {'.py', '.c', '.m', '.swift', '.md'} or path.name in {'lab', 'Makefile'}))
    sources.extend((ROOT / 'Resources/Localization').glob('*.json'))
    sources.append(ROOT / 'Engine/ReadyEpic/NOTICE')
    sources.extend(path for path in (ROOT / 'StoreBridge').glob('*.py')
                   if path.name not in {'epic_adapter.py','epic_import.py','epic_cloud.py','epic_resume.py',
                                        'ready_downloads.py','ready_installation.py','steam_install_plan.py'})
    sources.extend((ROOT / 'Windows/Ready.SteamHost').glob('*.json'))
    sources.extend(ROOT / name for name in (
        'LICENSE', 'LICENSES/GPL-2.0-only.txt', 'LICENSES/LGPL-2.1.txt', 'THIRD_PARTY_NOTICES.md',
        'LICENSES/third-party/wine-mono/COPYING', 'LICENSES/third-party/wine-gecko/MPL-2.0.txt',
        'LICENSES/third-party/nvidia/open-gpu-kernel-modules-COPYING.txt', 'Scripts/test_nvidia_distribution.py',
        'LICENSES/third-party/apple/game-porting-toolkit/License.rtf',
        'LICENSES/third-party/apple/game-porting-toolkit/Acknowledgements.rtf', 'Scripts/package_d3dmetal.py',
        'README.md', 'Package.swift', 'sources.lock.json',
        'StoreBridge/NOTICE', 'StoreBridge/dependencies.lock.json',
        'Scripts/build_app.sh', 'Scripts/build_overlay.sh', 'Scripts/build_session_host.sh', 'Scripts/build_wine_job.py',
        'Tests/NativeBench/test_buffer_profile.py', 'Scripts/native_profile.py', 'Scripts/test_native_profile.py', 'Scripts/build_hosted_game_shim.sh', 'NativeEmbedding/ReadyHostedGameShim.m',
        'NativeEmbedding/ReadyNativeProfile.h', 'NativeEmbedding/ReadyNativeDirty.h', 'NativeEmbedding/ReadyNativeMetal.h', 'NativeEmbedding/ReadyNativeMetal.m',
        'NativeEmbedding/ReadyNativeTransport.h', 'NativeEmbedding/ReadyNativeTransport.c',
        'NativeEmbedding/ReadyHostedReplyWait.h', 'NativeEmbedding/ReadyNativePlacement.h',
        'NativeEmbedding/ReadyNativeShare.h', 'NativeEmbedding/ReadyNativeShare.c',
        'NativeEmbedding/ReadyNativeTrack.h', 'NativeEmbedding/ReadyNativeTrack.c',
        'Scripts/gpu_encoders.py', 'Scripts/placement.py',
        'Tests/NativeLab/lab', 'Tests/NativeLab/Makefile', 'Tests/NativeLab/README.md',
        'Tests/NativeLab/Discovery.swift', 'Tests/NativeLab/Replay.m', 'Tests/NativeLab/Stamp.c',
        'Tests/NativeLab/Timer.c', 'Tests/NativeLab/TimerSimulation.c', 'Tests/NativeLab/Sensors.c',
        'Tests/NativeLab/test_timer.py', 'Tests/NativeLab/test_sensors.py',
        'Tests/NativeLab/benchmark_settings.py', 'Tests/NativeLab/test_benchmark_settings.py',
        'Tests/NativeLab/analyze_run.py', 'Tests/NativeLab/test_analyze_run.py', 'Tests/NativeLab/ANALISI_OFFLINE.md',
        'Scripts/build_native_windows.sh', 'NativeEmbedding/ReadyNativeWindowBridge.m', 'NativeEmbedding/ReadyOpenGLBackdrop.inc', 'NativeEmbedding/ReadyMetrics.inc',
        'Scripts/package_frontend.py', 'Scripts/bundle_apple_gptk.py', 'Scripts/test_frontend_package.py',
        'NativeEmbedding/ReadyPyrowaveDecoder.h', 'NativeEmbedding/ReadyPyrowaveDecoder.mm',
        'NativeEmbedding/ReadyPyrowaveBlocks.hpp',
        'Scripts/install_steam_wine_host.py', 'Scripts/build_steam_wine_host.py',
        'Scripts/stage_ready_steam.py', 'Scripts/stage_ready_epic.py', 'Scripts/stage_ready_xbox.py',
        'Scripts/test_steam_native_worker.py', 'Scripts/test_ready_steam_build.py',
        'Scripts/steam_wine_guardian.c', 'Scripts/steam_windows_online_controls.c', 'Scripts/ready_runtime_document.py', 'Scripts/runtime_install_layout.py',
        'build.sh', 'Scripts/build_ready.py', 'Scripts/build_engine.py',
        'Scripts/build_setup_paint.py', 'Scripts/render_setup_mask.m',
        'Scripts/build_interface_sounds.py', 'Scripts/render_interface_sounds.m', 'Scripts/build_color_backdrop.py',
        'Scripts/test_color_backdrop.py', 'Scripts/localization.py', 'Engine/Host/DisplayLibrary/ReadyStrings.js',
        'Scripts/wine_addons.py', 'Scripts/wine_addons.lock.json',
        'Scripts/prepare_windows_redistributables.py', 'Scripts/windows_redistributables.lock.json',
        'Scripts/build_store_runtime.py', 'Scripts/sign_ready.py', 'Scripts/test_bundled_stores.py', 'Scripts/store_runtime.lock.json',
        'Scripts/store_bootstrap.py', 'Scripts/ready_release.json',
        'Scripts/build_display_library.py', 'Scripts/deploy_display_qt.py', 'Resources/Info.plist',
        'Resources/LaunchDaemons/app.ready.sensors.plist',
        'Resources/Fonts/Geist-ExtraBold.ttf', 'Resources/Fonts/Geist-OFL.txt',
        'Resources/OpenPCI/pci.ids', 'Resources/OpenPCI/pci.ids.LICENSE',
        'NativeEmbedding/ReadyOverlayBlurRenderer.inc',
        'Scripts/runtime_build.py', 'Scripts/runtime_build_dependencies.py',
        'Scripts/runtime_dependencies.lock.json', 'Scripts/runtime_prepare_msync.py', 'Scripts/runtime_stage_msync.py',
        'Scripts/patches/wine-11.20-msync-42001e6.patch',
        'Scripts/install_wine_hosted_component.py', 'Recipes/WineHosting/build_projection.py',
        'Scripts/frontend_snapshot.py', 'Scripts/test_frontend_snapshot.py',
    ))
    sources.extend(ROOT / name for name in ('Build/libReadyOverlay.dylib', 'Build/ReadySessionHost', 'Build/libReadyHostedGame.dylib','Build/ReadyWineJob.exe','Build/libReadyNativeWindows.dylib'))
    files = {path.relative_to(ROOT): path for path in sources}
    # The standalone Swift package uses two repository links. Stage their
    # canonical sources as ordinary files without accepting arbitrary symlinks.
    steam = pathlib.Path('Engine/ReadySteam')
    bindings = steam / 'Bindings/Swift'
    files[bindings / 'Sources/ReadySteamDemoCLI/main.swift'] = ROOT / steam / 'Tools/ReadySteamDemoCLI/main.swift'
    for source in (ROOT / steam / 'Tests/Swift').glob('*.swift'):
        files[bindings / 'Tests/ReadySteamKitTests' / source.name] = source
    worker_relative = pathlib.Path('Build/ReadySteamWineHost')
    worker = (ROOT / worker_relative) if steam_worker is None else steam_worker
    if worker.exists():
        files[worker_relative / 'ready-steam-wine-guardian'] = steam_guardian or worker / 'ready-steam-wine-guardian'
    receipts = []
    for arch, image in (("x86_64",steam_native_worker),("x86",steam_native_worker_x86)):
        if image is None:
            continue
        from build_steam_wine_host import native_worker_record
        if not worker.is_dir():
            raise ValueError("A native Steam worker needs its guardian")
        native_receipt = native_worker_record(image, arch)
        receipts.append(native_receipt)
        files[worker_relative / native_receipt["path"]] = image
    inventory = []
    hosted_engines = []
    for relative, path in sorted(files.items()):
        if path.is_symlink() or not path.is_file() or path.resolve(strict=True) != path:
            raise RuntimeError('Required owned payload is missing or a symlink: ' + str(relative))
        target = destination / relative
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(path, target)
        inventory.append({'path': str(relative), 'sha256': hashlib.sha256(target.read_bytes()).hexdigest(), 'size': target.stat().st_size})
    for native_receipt in receipts:
        native = destination / worker_relative / native_receipt["path"]
        if hashlib.sha256(native.read_bytes()).hexdigest() != native_receipt["sha256"]:
            raise ValueError("Steam worker changed during packaging")
        receipt = native.with_name("worker.json")
        receipt.write_text(json.dumps(native_receipt, sort_keys=True) + "\n", encoding="utf-8")
        inventory.append({"path": receipt.relative_to(destination).as_posix(),
                          "sha256": hashlib.sha256(receipt.read_bytes()).hexdigest(),
                          "size": receipt.stat().st_size})
    if wine_runtime is not None:
        from runtime_install_layout import (STAGE_MARKER, copy_view, inventory as runtime_inventory,
                                            launcher, record as file_record, safe_relative)

        wine_runtime = wine_runtime.resolve(strict=True)
        name = 'derivation-manifest.json'
        derived = json.loads((wine_runtime / name).read_text())
        if derived.get('schema') != 1 or derived.get('kind') != 'derived-installed-runtime-layout':
            raise RuntimeError('A verified installed Wine layout is required')
        files = runtime_inventory(wine_runtime, ignore=(STAGE_MARKER,))
        if {path: record for path, record in files.items() if path != name} != derived['files']:
            raise RuntimeError('Installed Wine runtime differs from its manifest')
        config = json.loads((wine_runtime / 'runtime.json').read_text())
        if (config.get('pathFormat') != 'runtime-relative-v1'
                or files['runtime.json']['sha256'] != derived['runtimeConfigSHA256']):
            raise RuntimeError('Bundled Wine requires its verified runtime-relative configuration')
        bundled = destination / 'WineRuntime'
        copy_view(wine_runtime, bundled, files)
        capture = config.get('overlayInputCapture')
        capability_path = bundled / safe_relative(capture['manifestPath']) if capture else None
        capability = json.loads(capability_path.read_text()) if capability_path else None
        providers = capability['providers'].values() if capability else ()
        launchers = {safe_relative(provider['wineRoot']) / 'bin/ready-wine' for provider in providers}
        if capability is None:
            launchers.add(safe_relative(config['wine']))
        for relative in sorted(launchers):
            path = bundled / relative
            if path.read_bytes() != launcher(''):
                raise RuntimeError(f'Unsupported Wine launcher in bundled runtime: {path}')
            path.write_bytes(launcher('', supervised=True))
            files[str(relative)] = file_record(path, bundled)
        if capability is not None:
            for provider in providers:
                relative = safe_relative(provider['wineRoot']) / 'bin/ready-wine'
                provider['wineLauncherSHA256'] = files[str(relative)]['sha256']
            capability_path.write_text(json.dumps(capability, indent=2, sort_keys=True) + '\n')
            entry = file_record(capability_path, bundled)
            files[str(capability_path.relative_to(bundled))] = entry
            capture.update(providers=capability['providers'], engineProviders=capability['engineProviders'],
                           manifestSHA256=entry['sha256'])
        base_config_sha = None
        if apple_gptk_runtime is not None:
            from bundle_apple_gptk import ENGINE, stage as stage_apple_gptk

            base_config = (json.dumps(config, indent=2, sort_keys=True) + '\n').encode()
            base_config_sha = hashlib.sha256(base_config).hexdigest()
            files.update(stage_apple_gptk(bundled, apple_gptk_runtime, config))
        config_path = bundled / 'runtime.json'
        config_path.write_text(json.dumps(config, indent=2, sort_keys=True) + '\n')
        files['runtime.json'] = file_record(config_path, bundled)
        if wine_hosting_proofs:
            from install_wine_hosted_component import stage_bundled_hosting

            hosted_engines = stage_bundled_hosting(bundled, wine_hosting_proofs, base_config_sha=base_config_sha)
            for path in (bundled / 'WineHosting').rglob('*'):
                if path.is_file():
                    files[str(path.relative_to(bundled))] = file_record(path, bundled)
            files['wine-hosting-package.json'] = file_record(bundled / 'wine-hosting-package.json', bundled)
        if apple_gptk_runtime is not None and ENGINE not in hosted_engines:
            info = destination.parents[1] / 'Info.plist'
            if not info.is_file() or plistlib.loads(info.read_bytes()).get('CFBundleIdentifier') != 'app.ready.launcher.wine-qualification':
                raise RuntimeError('GPTK requires a passing frontend proof in the Ready bundle')
        for path, record in sorted(files.items()):
            item = {'path': 'WineRuntime/' + path}
            if record['kind'] == 'symlink':
                item['symlink'] = record['target']
            else:
                item.update(sha256=record['sha256'], size=record['bytes'])
            inventory.append(item)
    manifest = {
        'schemaVersion': 1,
        'scope': 'ready-owned frontend support and corresponding original source',
        'license': 'GPL-3.0-only',
        'licenseScope': 'Default for original Ready code. File-level notices specify any other terms.',
        'externalRuntimeIncluded': False,
        'proprietaryAppleFilesIncluded': apple_gptk_runtime is not None,
        'wholeApplicationRedistributionApproved': False,
        'dependencyGateScope': '25 source-built shared libraries/modules only; no runtime payload is included here',
        'pythonRequirement': 'External Python 3 interpreter; no interpreter or third-party store tools bundled',
        'files': inventory,
    }
    if wine_runtime is not None:
        manifest.update(scope=manifest['scope'] + ' with local runtime assets',
                        externalRuntimeIncluded=True,
                        bundledWineRuntime=True,
                        bundledWineHostedEngines=hosted_engines,
                        dependencyGateScope='25 source-built shared libraries/modules only; does not cover the complete runtime')
    (destination / 'frontend-package.json').write_text(json.dumps(manifest, indent=2, sort_keys=True) + '\n')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('destination', type=pathlib.Path)
    parser.add_argument('--wine-runtime', type=pathlib.Path, help='embed the verified installed Wine and graphics layout')
    parser.add_argument('--wine-hosting-proof', type=pathlib.Path, action='append', default=[],
                        help='embed the driver and bridge from a passing frontend proof (repeat for each engine)')
    parser.add_argument('--apple-gptk-runtime', type=pathlib.Path, help="include Ready’s existing local WineCX/GPTK runtime")
    args = parser.parse_args()
    stage(args.destination, args.wine_runtime, args.wine_hosting_proof, args.apple_gptk_runtime)
