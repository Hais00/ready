#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Tiny synthetic tamper fixtures; no compiler, real snapshot minting or app publish."""
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

sys.dont_write_bytecode = True
import frontend_snapshot as snapshot
ROOT = snapshot.ROOT


def unlisted_includes():
    """Files of NativeEmbedding that the shims include, directly or not, and a snapshot would not notice."""
    folder = ROOT / 'NativeEmbedding'
    listed = set(snapshot.source_inputs(ROOT))
    waiting = [folder / name for name in ('ReadyHostedGameShim.m', 'ReadyNativeMetal.m', 'ReadyNativeTransport.c', 'ReadyNativeShare.c',
                                          'ReadyNativeTrack.c', 'ReadyNativeWindowBridge.m')]
    seen, missing = set(), []
    while waiting:
        path = waiting.pop()
        if path in seen or not path.is_file():
            continue
        seen.add(path)
        if str(path.relative_to(ROOT)) not in listed:
            missing.append(path.name)
        waiting += [folder / name for name in re.findall(r'^\s*#\s*(?:include|import)\s+"([^"/]+)"', path.read_text(), re.M)]
    return sorted(missing)


def main():
    checks = {'everyIncludeOfTheShimsIsAnInput': not unlisted_includes()}
    with tempfile.TemporaryDirectory(prefix='ready-snapshot-v2-fixture-') as raw:
        parent = Path(raw)
        baseline = parent / 'baseline'; baseline.mkdir()
        files = {'Package.swift': '// synthetic package fixture\n',
                 'Sources/LauncherCore/A.swift': '// synthetic Core fixture\n',
                 'Sources/ReadyLauncher/AppDelegate.swift': '// synthetic App fixture\n',
                 'Sources/ReadyLauncherBootstrap/main.swift': '// synthetic bootstrap fixture\n',
                 'Sources/ReadyHostedView/ReadyHostedView.m': '// synthetic owned hosted-view fixture\n',
                 'Sources/ReadyHostedView/RHGStallWatch.h': '// synthetic hosted-view header fixture\n',
                 'Sources/ReadyHostedView/include/ReadyHostedGameProtocol.h': '// synthetic public protocol fixture\n',
                 'NativeEmbedding/ReadyHostedGameShim.m': '// synthetic owned shim fixture\n',
                 'NativeEmbedding/ReadyNativeProfile.h': '// synthetic native Metal component\n',
                 'NativeEmbedding/ReadyNativeDirty.h': '// synthetic native Metal component\n',
                 'NativeEmbedding/ReadyNativeMetal.h': '// synthetic native Metal component\n',
                 'NativeEmbedding/ReadyNativeMetal.m': '// synthetic native Metal component\n',
                 'NativeEmbedding/ReadyNativeTransport.h': '// synthetic native Metal component\n',
                 'NativeEmbedding/ReadyNativeTransport.c': '// synthetic native Metal component\n',
                 'NativeEmbedding/ReadyHostedReplyWait.h': '// synthetic shim dependency fixture\n',
                 'NativeEmbedding/ReadyNativePlacement.h': '// synthetic shim dependency fixture\n',
                 'NativeEmbedding/ReadyNativeLocal.h': '// synthetic shim dependency fixture\n',
                 'NativeEmbedding/ReadyNativeShare.h': '// synthetic shim dependency fixture\n',
                 'NativeEmbedding/ReadyNativeShare.c': '// synthetic shim dependency fixture\n',
                 'NativeEmbedding/ReadyNativeTrack.h': '// synthetic shim dependency fixture\n',
                 'NativeEmbedding/ReadyNativeTrack.c': '// synthetic shim dependency fixture\n',
                 'NativeEmbedding/ReadyOverlayBlurRenderer.inc': '// synthetic shim dependency fixture\n',
                 'NativeEmbedding/ReadyNativeWindowBridge.m': '// synthetic native window bridge fixture\n',
                 'NativeEmbedding/ReadyOpenGLBackdrop.inc': '// synthetic OpenGL backdrop fixture\n',
                 'NativeEmbedding/ReadyMetrics.inc': '// synthetic native metrics fixture\n',
                 'Overlay/Overlay.m': '// synthetic overlay fixture\n',
                 'SessionHost/Host.c': '// synthetic helper fixture\n',
                 'Scripts/build_app.sh': '# synthetic top-level build flags/recipe\n',
                 'Scripts/frontend_snapshot.py': '# synthetic snapshot validator source\n',
                 'Scripts/build_color_backdrop.py': '# synthetic shader recipe\n',
                 'Scripts/build_interface_sounds.py': '# synthetic audio recipe\n',
                 'Scripts/render_interface_sounds.m': '// synthetic audio renderer\n',
                 'Scripts/build_overlay.sh': '# synthetic build recipe\n',
                 'Scripts/build_session_host.sh': '# synthetic build recipe\n',
                 'Scripts/build_wine_job.py': '# synthetic owned PE build recipe\n',
                 'Scripts/build_hosted_game_shim.sh': '# synthetic hosted shim build recipe\n',
                 'Scripts/build_native_windows.sh': '# synthetic native window build recipe\n',
                 'Build/libReadyOverlay.dylib': 'synthetic owned fixture bytes, not native code\n',
                 'Build/ReadySessionHost': 'synthetic owned fixture bytes, not native code\n',
                 'Build/ReadyWineJob.exe': 'synthetic owned PE fixture, never executed\n',
                 'Build/libReadyHostedGame.dylib': 'synthetic owned hosted fixture bytes, not native code\n',
                 'Build/libReadyNativeWindows.dylib': 'synthetic owned native window bridge, not native code\n',
                 'products/ReadyLauncher': 'synthetic owned executable bytes, never executed\n',
                 'products/LauncherCore.swiftmodule/arm64.swiftmodule': 'synthetic compiler-module fixture\n',
                 'products/ReadyLauncher.swiftmodule/arm64.swiftmodule': 'synthetic compiler-module fixture\n'}
        for relative, value in files.items():
            path = baseline / relative; path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(value)
        (baseline / 'products/ReadyLauncher').chmod(0o700)
        inputs = baseline / 'inputs.json'
        snapshot.write_new(inputs, snapshot.encoded(snapshot.capture(baseline)))
        modules = {name: baseline / 'products' / name for name in ('LauncherCore.swiftmodule', 'ReadyLauncher.swiftmodule')}
        produced = baseline / 'snapshot'
        snapshot.record_snapshot(baseline, inputs, baseline / 'products/ReadyLauncher', modules, produced, fixture=True)
        assert snapshot.verify_snapshot(baseline, produced, allow_fixture=True).name == 'ReadyLauncher'
        assert 'Sources/ReadyHostedView/RHGStallWatch.h' in snapshot.capture(baseline)['files']
        checks['completeSyntheticFingerprintAndArtifactHashesVerify'] = True
        try:
            snapshot.verify_snapshot(baseline, produced)
        except ValueError:
            checks['syntheticFixtureCannotBecomeProductionSnapshot'] = True
        else:
            raise AssertionError('Production accepted a test-only manifest')
        def negative(name, mutate):
            root = parent / name
            subprocess.run(['/bin/cp', '-cR', str(baseline), str(root)], check=True)
            mutate(root)
            try:
                snapshot.verify_snapshot(root, root / 'snapshot', allow_fixture=True)
            except (ValueError, OSError):
                checks[name] = True
                return
            raise AssertionError('Tampered snapshot accepted: ' + name)
        negative('changedAppSourceRejected', lambda root: (root / 'Sources/ReadyLauncher/AppDelegate.swift').write_text('changed source'))
        negative('addedCoreSourceRejected', lambda root: (root / 'Sources/LauncherCore/New.swift').write_text('new source'))
        negative('changedPackageRejected', lambda root: (root / 'Package.swift').write_text('changed package/flags'))
        negative('changedTopLevelBuildRecipeRejected', lambda root: (root / 'Scripts/build_app.sh').write_text('changed compiler invocation/flags'))
        negative('changedBackdropRejected', lambda root: (root / 'Scripts/build_color_backdrop.py').write_text('changed shader recipe'))
        negative('changedAudioRendererRejected', lambda root: (root / 'Scripts/render_interface_sounds.m').write_text('changed renderer'))
        negative('changedSnapshotValidatorRejected', lambda root: (root / 'Scripts/frontend_snapshot.py').write_text('changed snapshot validator'))
        negative('changedUIBinaryRejected', lambda root: (root / 'snapshot/ReadyLauncher').write_text('changed synthetic binary'))
        negative('changedCompilerModuleRejected', lambda root: (root / 'snapshot/Modules/LauncherCore.swiftmodule/arm64.swiftmodule').write_text('changed module'))
        negative('unlistedArtifactRejected', lambda root: (root / 'snapshot/Modules/frontend-snapshot.json').write_text('unlisted artifact with metadata-like name'))
        negative('changedNativeSupportRejected', lambda root: (root / 'Build/ReadySessionHost').write_text('changed synthetic native support'))
        negative('changedWindowsJobSupportRejected', lambda root: (root / 'Build/ReadyWineJob.exe').write_text('changed synthetic PE support'))
        negative('changedWindowsJobBuildRecipeRejected', lambda root: (root / 'Scripts/build_wine_job.py').write_text('changed PE build recipe'))
        negative('changedOverlaySourceRejected', lambda root: (root / 'Overlay/Overlay.m').write_text('changed overlay source'))
        negative('changedNativeTransportRejected', lambda root: (root / 'NativeEmbedding/ReadyNativeTransport.c').write_text('changed renderer protocol'))
        negative('changedInProcessRendererInterfaceRejected', lambda root: (root / 'NativeEmbedding/ReadyNativeLocal.h').write_text('changed renderer interface'))
        negative('changedNativeMetalGuestRejected', lambda root: (root / 'NativeEmbedding/ReadyNativeMetal.m').write_text('changed Metal API'))
        negative('changedHostedGameShimSourceRejected', lambda root: (root / 'NativeEmbedding/ReadyHostedGameShim.m').write_text('changed shim source'))
        negative('changedHostedGameBuildRecipeRejected', lambda root: (root / 'Scripts/build_hosted_game_shim.sh').write_text('changed shim build flags'))
        negative('changedHostedViewSourceRejected', lambda root: (root / 'Sources/ReadyHostedView/ReadyHostedView.m').write_text('changed hosted view source'))
        negative('changedHostedViewHeaderRejected', lambda root: (root / 'Sources/ReadyHostedView/include/ReadyHostedGameProtocol.h').write_text('changed protocol header'))
        negative('changedHostedGameSupportRejected', lambda root: (root / 'Build/libReadyHostedGame.dylib').write_text('changed synthetic hosted support'))
        negative('changedNativeWindowSourceRejected', lambda root: (root / 'NativeEmbedding/ReadyNativeWindowBridge.m').write_text('changed native window source'))
        negative('changedNativeWindowIncludeRejected', lambda root: (root / 'NativeEmbedding/ReadyMetrics.inc').write_text('changed native metrics include'))
        negative('changedNativeWindowRecipeRejected', lambda root: (root / 'Scripts/build_native_windows.sh').write_text('changed native window build flags'))
        negative('changedNativeWindowSupportRejected', lambda root: (root / 'Build/libReadyNativeWindows.dylib').write_text('changed native window support'))
        legacy = parent / 'legacy-v1'; legacy.mkdir()
        (legacy / '.ready-controller-policy-core-snapshot.json').write_text('{"sourceSHA256":{},"archiveSHA256":"v1"}')
        try:
            snapshot.verify_snapshot(baseline, legacy)
        except ValueError:
            checks['legacyV1RefusedWithoutRetroactiveAttestation'] = True
        else:
            raise AssertionError('Legacy v1 accepted')
        # Prove rejection occurs before any compiler or app publication in the
        # actual shell entrypoint. The current app and support are only read.
        fakebin = parent / 'fakebin'; fakebin.mkdir()
        invoked = parent / 'compiler-was-invoked'
        for name in ('swift', 'xcrun', 'clang'):
            path = fakebin / name
            path.write_text('#!/bin/sh\n/usr/bin/touch "' + str(invoked) + '"\nexit 99\n')
            path.chmod(0o700)
        app_binary = ROOT / 'Build/ready.app/Contents/MacOS/ready'
        before = snapshot.digest(app_binary) if app_binary.exists() else None
        env = dict(os.environ, PATH=str(fakebin) + ':' + os.environ.get('PATH', ''))
        result = subprocess.run(['/bin/sh', str(ROOT / 'Scripts/build_app.sh'), '--from-snapshot', str(legacy)],
                                cwd=ROOT, env=env, capture_output=True, text=True, timeout=20)
        assert result.returncode == 65 and not invoked.exists()
        assert (snapshot.digest(app_binary) if app_binary.exists() else None) == before
        checks['fromV1InvokesNoCompilerAndLeavesPublishedAppUnchanged'] = True
    report = {'passed': all(checks.values()), 'checks': checks,
              'scope': 'synthetic source/binary/module tamper only; no fresh v2 build or assembly executed',
              'realV2AssemblyExecuted': False, 'legacyV1Refused': True}
    # Retain the earlier twelve-check receipt unchanged.
    output = ROOT / 'Evidence/frontend-snapshot-v2-final-tests.json'
    temporary = output.with_name(output.name + '.pending')
    snapshot.write_new(temporary, snapshot.encoded(report)); os.replace(temporary, output)
    print(json.dumps(report, indent=2))


if __name__ == '__main__':
    main()
