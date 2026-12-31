#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Build ReadyEngine.app, the process every Windows game runs in.

The executable starts Wine (macOS arm64 + FEX) in its own process, presents the game's Vulkan
frames (Metal window, PyroWave stream from an external GPU, or the external GPU's monitor) and,
with an external GPU, loads ReadyGPU.dylib (Engine/Backend). Frameworks:
  ReadyGPU.dylib, libvulkan.1.dylib, ReadyVulkanPresent.dylib, libReadyWineVulkan.dylib,
  ReadyPyrowave.dylib, libpyrowave-shared.1.dylib, libReadyWineHostedBridge.dylib
The app is an agent (LSUIElement): when Ready hosts the game (its window shows the game, its
overlay stays on top), no engine process has a Dock icon. libReadyWineHostedBridge.dylib
(NativeEmbedding/ReadyWineHostedBridge.m) is Ready's side of that hosting, loaded by Wine's Mac
driver in the game's process only (Engine/Wine/patches/0002-ready-hosted-presentation.patch).
--resources is the engine payload staged by Scripts/build_engine.py (Wine, drivers, Windows
libraries); it becomes Contents/Resources/Engine before the app is signed.

Windows games need macOS's x86-64 address-space layout in an arm64 process. Apple grants it
with the cross-architecture entitlement, through a development provisioning profile for the
bundle identifier below and the Apple Development identity it names (--profile). Without a
profile the app is signed ad hoc: it builds and links, but macOS will not start Windows games in it.

usage: build.py --backend DIR --vulkan DIR --pyrowave DIR --output DIR [--resources DIR] [--profile FILE]
"""
import argparse, hashlib, os, plistlib, re, shutil, struct, subprocess, tempfile
from datetime import datetime, timezone
from importlib.util import module_from_spec, spec_from_file_location
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent.parent
DIRECT_VULKAN = HERE / 'DirectVulkan'
TELEMETRY = ROOT / 'Sources/ReadyTelemetry'
BUNDLE_ID = 'app.ready.inprocess'
EXECUTABLE = 'ReadyEngine'
MINIMUM_OS = '26.5'
# Windows layout: 4 GiB page zero, 16 KiB segments, the x86-64 layout emulation; NVIDIA's Linux code keeps
# x18, which the SDK 11 ABI leaves to applications.
LAYOUT = ['-Wl,-segalign,0x4000,-pagezero_size,0x200000000', '-Wl,-no_fixup_chains', '-Wl,-x86_64_layout_emulation',
          '-Wl,-platform_version,macos,11.0,11.0', '-DREADY_APPLE_WINDOWS_LAYOUT=1', '-DREADY_NVIDIA_LEGACY_X18_PROBE=1']
MH_EXECUTE, MH_DYLIB = 2, 6


def require_arm64(path, kind):
    magic, cpu, _, filetype = struct.unpack_from('<4I', path.read_bytes()[:16])
    if (magic, cpu, filetype) != (0xFEEDFACF, 0x0100000C, kind):
        raise SystemExit(f'expected a thin arm64 Mach-O: {path}')


def development_signing(profile):
    """The profile's team, Apple Development identity and the entitlements it allows."""
    decoded = plistlib.loads(subprocess.check_output(['/usr/bin/security', 'cms', '-D', '-i', str(profile)]))
    allowed = decoded.get('Entitlements', {})
    teams = decoded.get('TeamIdentifier', [])
    capability = [key for key in ('com.apple.developer.cross-architecture-support',
                                  'com.apple.developer.cross-architecture-support-unmanaged') if allowed.get(key) is True]
    if len(teams) != 1 or len(capability) != 1 or 'OSX' not in decoded.get('Platform', []):
        raise SystemExit('the profile must grant macOS cross-architecture support')
    application_id = f'{teams[0]}.{BUNDLE_ID}'
    if allowed.get('com.apple.application-identifier') != application_id:
        raise SystemExit(f'expected a profile for {application_id}')
    expiration = decoded.get('ExpirationDate')
    if not isinstance(expiration, datetime) or expiration.replace(tzinfo=timezone.utc) <= datetime.now(timezone.utc):
        raise SystemExit('the provisioning profile has expired')
    certified = {hashlib.sha1(c).hexdigest().upper() for c in decoded.get('DeveloperCertificates', [])}
    available = subprocess.check_output(['/usr/bin/security', 'find-identity', '-v', '-p', 'codesigning'], text=True)
    identities = certified & set(re.findall(r'^\s*\d+\) ([0-9A-F]{40}) "Apple Development:', available, re.M))
    if len(identities) != 1:
        raise SystemExit('expected one installed Apple Development identity from the profile')
    entitlements = {capability[0]: True, 'com.apple.application-identifier': application_id,
                    'com.apple.developer.team-identifier': teams[0], 'com.apple.security.hypervisor': True}
    # Request only the installed OpenPCI service, and only when this
    # provisioning profile explicitly authorizes that service.
    userclient = 'com.apple.developer.driverkit.userclient-access'
    if isinstance(allowed.get(userclient), list) and 'org.openpci.driver' in allowed[userclient]:
        entitlements[userclient] = ['org.openpci.driver']
    return identities.pop(), entitlements


def check_lookups(present):
    """The Direct Display library finds these by name and goes on without the ones it does not find. A name
    missing from the exports above then takes a feature away without a word, so the build stops instead."""
    source = (HERE / 'DisplayLibrary/DisplayLibrary.cpp').read_text()
    wanted = set(re.findall(r'dlsym\(present, "(\w+)"\)', source)) | set(re.findall(r'READY_KMS_SYMBOL\(\w+, "(\w+)"\)', source))
    symbols = subprocess.check_output(['/usr/bin/xcrun', 'nm', '-gUj', str(present)], text=True).split()
    missing = sorted(name for name in wanted if '_' + name not in symbols)
    if not wanted or missing:
        raise SystemExit(f'{present.name} does not export: ' + (', '.join(missing) or 'no name found in DisplayLibrary.cpp'))


def clang(*args, cxx=False):
    subprocess.run(['/usr/bin/xcrun', 'clang++' if cxx else 'clang', '-arch', 'arm64', *args], check=True)


def compile_executable(executable, vulkan_headers):
    """Build the resident entry point with this revision's interface memory policy."""
    clang('-mmacosx-version-min=11.0', *LAYOUT, '-DREADY_NVIDIA_DEVICE_PROBE=1', '-framework', 'QuartzCore', '-framework', 'Metal', '-isystem', str(vulkan_headers),
          # System Swift overlays also depend on WebKit by its canonical
          # name. Resolve those indirect imports to the same embedded build.
          '-Wl,-dyld_env,DYLD_FRAMEWORK_PATH=@executable_path/../Frameworks',
          '-Wl,-rpath,@executable_path/../Frameworks', '-O2', '-fobjc-arc', '-framework', 'AppKit',
          # Copies made by fork() may begin to use Objective-C classes. libobjc refuses that unless the
          # program says so. A Linux title's host does nothing with them in other threads before
          # (DisplayLibrary/ReadyLinuxFamily.h), and Wine's copies never do.
          '-Wl,-sectcreate,__DATA,__objc_fork_ok,/dev/null',
          *[str(HERE / name) for name in ('ReadyInProcess.m', 'ReadyRuntime.c', 'ReadyWindowsHost.c',
                                           'ReadyWineLauncher.m', 'ReadyDeviceAccess.c',
                                           'ReadySeparateWine.m')],
          str(ROOT / 'SessionHost/InstallationLease.c'),
          '-I', str(ROOT / 'Sources/ReadyHeldCode/include'), str(ROOT / 'Sources/ReadyHeldCode/ReadyHeldCode.c'),
          # CUDA of Linux x86-64 titles: the host side, in the process that has the guest.
          '-I', str(ROOT / 'Engine/LinuxWine/bridge'), '-I', str(ROOT / 'Engine/LinuxWine/cuda'),
          str(ROOT / 'Engine/LinuxWine/cuda/ReadyLinuxCudaHost.c'),
          *[str(DIRECT_VULKAN / name) for name in ('ReadyNvidiaHost.c', 'ReadyNvidiaHostProbe.S', 'ReadyDirectVulkan.c',
                                                     'ReadyDirectVulkanHandoff.c', 'ReadyDirectVulkanReadback.c',
                                                     'ReadyDirectVulkanLibraryProbe.c', 'ReadyNvidiaPresentProbe.m')],
          '-o', str(executable))
    require_arm64(executable, MH_EXECUTE)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--backend', type=Path, required=True, help='Engine/Backend output (ReadyGPU.dylib)')
    parser.add_argument('--kosmickrisp', type=Path, help='Engine/KosmicKrisp output: Vulkan on the Apple GPU')
    parser.add_argument('--vulkan', type=Path, required=True, help='Engine/Vulkan output (include/, lib/)')
    parser.add_argument('--pyrowave', type=Path, required=True, help='Engine/PyroWave output')
    parser.add_argument('--output', type=Path, required=True, help='directory that receives ReadyEngine.app')
    parser.add_argument('--profile', type=Path, help='development provisioning profile with cross-architecture support')
    parser.add_argument('--resources', type=Path, help='engine payload for Contents/Resources/Engine')
    parser.add_argument('--shared-gpu', type=Path, help='Engine/Backend/SharedLKL output: Wine gets its own process and driver')
    parser.add_argument('--resident-ui', type=Path, help='optional Swift launcher library for resident host validation')
    parser.add_argument('--resident-display-assets', type=Path, help='Qt module, client and resources for resident display validation')
    parser.add_argument('--resident-qt', type=Path, help='deploy Qt into the resident application from this SDK')
    parser.add_argument('--resident-qt-libpath', type=Path, action='append', default=[],
                        help='additional search directory for Qt dependencies')
    args = parser.parse_args()
    if args.resident_qt and not args.resident_display_assets:
        parser.error('--resident-qt requires --resident-display-assets')
    if args.resident_qt_libpath and not args.resident_qt:
        parser.error('--resident-qt-libpath requires --resident-qt')
    vulkan_headers = args.vulkan.resolve() / 'include'
    pyrowave = args.pyrowave.resolve()
    args.output.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='.ready-engine-', dir=args.output) as temp:
        stage = Path(temp)
        app = stage / 'ReadyEngine.app'
        contents = app / 'Contents'
        frameworks = contents / 'Frameworks'
        (contents / 'MacOS').mkdir(parents=True)
        licenses = contents / 'Resources' / 'LICENSES'
        licenses.mkdir(parents=True)
        shutil.copy2(ROOT / 'LICENSES' / 'GPL-2.0-only.txt', licenses)
        frameworks.mkdir()
        target = f'-mmacosx-version-min={MINIMUM_OS}'

        # Presentation layer: Metal window, PyroWave stream or the GPU's own monitor.
        glue = stage / 'ReadyVulkanPresentPyroWave.o'
        clang('-x', 'objective-c++', '-std=c++17', target, '-O2', '-fobjc-arc', '-fvisibility=hidden', '-c',
              '-isystem', str(vulkan_headers), '-I', str(pyrowave), '-I', str(TELEMETRY / 'include'), str(DIRECT_VULKAN / 'ReadyVulkanPresentPyroWave.mm'),
              '-o', str(glue), cxx=True)
        native_layers = []
        for name in ('ReadyPresentPainter', 'ReadyNativePresentLayers', 'ReadyKmsSwapchain', 'ReadyPortPresent', 'ReadyVulkanUploads'):
            obj = stage / f'{name}.o'
            clang('-std=c++17', target, '-O2', '-fvisibility=hidden', '-I', str(vulkan_headers), '-c',
                  str(DIRECT_VULKAN / f'{name}.cpp'), '-o', str(obj), cxx=True)
            native_layers.append(str(obj))
        present = frameworks / 'ReadyVulkanPresent.dylib'
        clang(target, '-O2', '-fobjc-arc', '-fvisibility=hidden', '-dynamiclib', '-isystem', str(vulkan_headers),
              '-Wl,-install_name,@rpath/ReadyVulkanPresent.dylib', '-Wl,-rpath,@loader_path',
              '-Wl,-exported_symbol,_ready_linux_stream_api_v1', '-Wl,-exported_symbol,_ready_linux_stream_selected_v1',
              '-Wl,-exported_symbol,_ready_linux_stream_mark_v1', '-Wl,-exported_symbol,_ready_linux_stream_mode_v1',
              '-Wl,-exported_symbol,_ready_linux_stats_api_v1',
              '-Wl,-exported_symbol,_ready_native_bind_hud_v1', '-Wl,-exported_symbol,_ready_native_hud_publisher_v1',
              '-Wl,-exported_symbol,_ready_linux_gpu_clock_v1', '-Wl,-exported_symbol,_ready_native_paint_hud_v1',
              '-Wl,-exported_symbol,_ready_vulkan_present_install', '-Wl,-exported_symbol,_ready_vulkan_present_statistics',
              '-Wl,-exported_symbol,_ready_vulkan_present_dump_threads', '-Wl,-exported_symbol,_ready_vulkan_present_monitor',
              '-Wl,-exported_symbol,_ready_port_api_v1',
              # The Direct Display library presents through this KMS swapchain.
              *[f'-Wl,-exported_symbol,_ready_kms_{name}' for name in (
                  'presenter_create', 'presenter_destroy', 'swapchain_create', 'swapchain_destroy',
                  'swapchain_images', 'swapchain_acquire', 'swapchain_release_image', 'swapchain_present',
                  'swapchain_present_selected', 'swapchain_complete', 'swapchain_set_immediate', 'swapchain_configure')],
              '-I', str(TELEMETRY / 'include'),
              str(DIRECT_VULKAN / 'ReadyVulkanPresent.m'), str(TELEMETRY / 'ReadyTelemetry.c'),
              str(glue), *native_layers, str(pyrowave / 'ReadyPyrowave.dylib'), '-lc++', '-framework', 'Metal', '-framework', 'QuartzCore',
              '-framework', 'AppKit', '-framework', 'IOSurface', '-o', str(present))
        check_lookups(present)
        # Wine's Vulkan entry: the GPU chosen for the session, through Ready's front end.
        clang(target, '-std=c11', '-O2', '-fvisibility=hidden', '-dynamiclib', '-isystem', str(vulkan_headers),
              '-Wl,-install_name,@rpath/libReadyWineVulkan.dylib', '-Wl,-rpath,@loader_path',
              *[str(DIRECT_VULKAN / f'{name}.c') for name in ('ReadyDirectVulkan', 'ReadyDirectVulkanLoader', 'ReadyWineVulkan')],
              str(present), '-o', str(frameworks / 'libReadyWineVulkan.dylib'))
        # Ready's hosted presentation: loaded by Wine's Mac driver when Ready shows the game.
        clang(target, '-std=gnu11', '-O2', '-fobjc-arc', '-fblocks', '-dynamiclib',
              '-I', str(ROOT / 'Sources/ReadyHostedView/include'), '-I', str(ROOT / 'Sources/ReadyTelemetry/include'),
              '-Wl,-install_name,@rpath/libReadyWineHostedBridge.dylib', str(ROOT / 'NativeEmbedding/ReadyWineHostedBridge.m'),
              str(ROOT / 'Sources/ReadyTelemetry/ReadyTelemetry.c'),
              '-framework', 'Cocoa', '-framework', 'Metal', '-framework', 'QuartzCore', '-framework', 'IOSurface',
              '-o', str(frameworks / 'libReadyWineHostedBridge.dylib'))
        # The executable.
        executable = contents / 'MacOS' / EXECUTABLE
        compile_executable(executable, vulkan_headers)
        # Ready's launcher runs Wine programs as `ready-wine PROGRAM ARGS` (RuntimeConfiguration.wine).
        (contents / 'MacOS/ready-wine').symlink_to(EXECUTABLE)
        for source in (args.backend / 'ReadyGPU.dylib', args.vulkan / 'lib/libvulkan.1.dylib',
                       pyrowave / 'ReadyPyrowave.dylib', pyrowave / 'libpyrowave-shared.1.dylib'):
            shutil.copy2(source, frameworks / source.name)
        if args.kosmickrisp:  # named by Resources/Engine/apple/kosmickrisp_icd.json
            shutil.copy2(args.kosmickrisp / 'libvulkan_kosmickrisp.dylib', frameworks / 'libvulkan_kosmickrisp.dylib')
        if args.shared_gpu:
            for name in ('ReadyGPUOwner.dylib', 'ReadyGPUClient.dylib'):
                shutil.copy2(args.shared_gpu / name, frameworks / name)
            # Records the card's monitor, as a program of the owner like the library and the games.
            spec = spec_from_file_location('ready_recorder', HERE / 'Recording/build.py')
            recorder = module_from_spec(spec)
            spec.loader.exec_module(recorder)
            shutil.copy2(recorder.build(stage / 'recorder', vulkan_headers), contents / 'MacOS')
        if args.resident_display_assets:
            display = args.resident_display_assets.resolve()
            module = display / 'libReadyResidentDisplay.dylib'
            client = display / 'ReadyLibraryClient'
            offscreen = Path('PlugIns/platforms/libqoffscreen.dylib')
            assets = display / 'ReadyExternalDisplay'
            require_arm64(module, MH_DYLIB)
            require_arm64(client, MH_EXECUTE)
            require_arm64(assets / 'ReadyGPU.dylib', MH_DYLIB)
            for image in (module, client, display / offscreen, assets / 'ReadyGPU.dylib'):
                if image.is_symlink() or not image.is_file():
                    raise ValueError(f'Expected a regular signed display input at {image}')
                subprocess.run(['/usr/bin/codesign', '--verify', '--strict', str(image)], check=True)
            if not os.access(client, os.X_OK):
                raise ValueError('ReadyLibraryClient is not executable')
            shutil.copy2(module, frameworks / module.name)
            shutil.copy2(client, contents / 'MacOS' / client.name)
            (contents / offscreen).parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(display / offscreen, contents / offscreen)
            shutil.copy2(assets / 'ReadyGPU.dylib', frameworks / 'ReadyGPU.dylib')
            resources = contents / 'Resources/ReadyExternalDisplay'
            resources.mkdir(parents=True, exist_ok=True)
            for path in assets.iterdir():
                if path.suffix in ('.qml', '.qsb', '.js') and path.is_file() and not path.is_symlink():  # .js: ReadyStrings.js, the scenes' texts
                    shutil.copy2(path, resources / path.name)
        if args.resident_ui:
            require_arm64(args.resident_ui, MH_DYLIB)
            shutil.copy2(args.resident_ui, frameworks / 'libReadyLauncherUI.dylib')
        for image in frameworks.iterdir():
            require_arm64(image, MH_DYLIB)

        # Qt walks the complete import graph before the final product is
        # packaged. Stage every store framework linked by the resident UI.
        if args.resident_ui:
            for store in ('epic', 'steam'):
                name = 'stage_ready_' + store
                spec = spec_from_file_location(name, ROOT / 'Scripts' / (name + '.py'))
                module = module_from_spec(spec)
                spec.loader.exec_module(module)
                getattr(module, 'install_ready_' + store)(app, host=True)
                library = 'Ready' + store.capitalize()
                bundle = frameworks / (library + '.framework')
                if bundle.is_dir():
                    require_arm64(bundle / 'Versions/A' / library, MH_DYLIB)

        subprocess.run(['/usr/bin/xcrun', 'actool', '--compile', str(contents / 'Resources'), '--app-icon', 'Ready',
                        '--platform', 'macosx', '--minimum-deployment-target', MINIMUM_OS,
                        '--output-partial-info-plist', str(stage / 'icon.plist'), str(ROOT / 'Resources/Ready.icon')],
                       check=True, stdout=subprocess.DEVNULL)
        info = {'CFBundleDevelopmentRegion': 'en', 'CFBundleDisplayName': 'Ready', 'CFBundleExecutable': EXECUTABLE,
                'CFBundleIdentifier': BUNDLE_ID, 'CFBundleInfoDictionaryVersion': '6.0', 'CFBundleName': 'Ready',
                'CFBundlePackageType': 'APPL', 'CFBundleShortVersionString': '1.0', 'CFBundleVersion': '1',
                'LSMinimumSystemVersion': MINIMUM_OS, 'LSRequiresNativeExecution': True, 'LSUIElement': True,
                'NSHighResolutionCapable': True, 'NSPrincipalClass': 'NSApplication',
                **plistlib.loads((stage / 'icon.plist').read_bytes())}
        (contents / 'Info.plist').write_bytes(plistlib.dumps(info))

        identity, entitlements = '-', {'com.apple.security.hypervisor': True}
        if args.profile:
            identity, entitlements = development_signing(args.profile.resolve())
            shutil.copy2(args.profile, contents / 'embedded.provisionprofile')
        (stage / 'engine.entitlements').write_bytes(plistlib.dumps(entitlements))
        for image in frameworks.iterdir():
            subprocess.run(['/usr/bin/codesign', '--force', '--sign', identity, str(image)], check=True)
        if args.resident_qt:
            spec = spec_from_file_location('deploy_display_qt', ROOT / 'Scripts/deploy_display_qt.py')
            deploy_qt = module_from_spec(spec)
            spec.loader.exec_module(deploy_qt)
            deploy_qt.deploy(app, args.resident_qt.resolve(), args.resident_qt_libpath,
                             HERE / 'DisplayLibrary', identity, (frameworks / 'libReadyResidentDisplay.dylib',))
        elif args.resident_display_assets:
            for image in (contents / 'MacOS/ReadyLibraryClient', contents / offscreen):
                subprocess.run(['/usr/bin/codesign', '--force', '--sign', identity, '--timestamp=none', str(image)],
                               check=True)
        if args.shared_gpu:
            subprocess.run(['/usr/bin/codesign', '--force', '--sign', identity, '--timestamp=none',
                            str(contents / 'MacOS/ReadyRecorder')], check=True)
            # The owner keeps its own signature: the rights to OpenPCI are in it.
            (contents / 'Helpers').mkdir(exist_ok=True)
            shutil.copy2(args.shared_gpu / 'ReadyGPUOwner', contents / 'Helpers')
        if args.resources:
            def link_or_copy(source, destination):  # hard links: the payload is large and only ever replaced
                try:
                    os.link(source, destination)
                except OSError:
                    shutil.copy2(source, destination)
            shutil.copytree(args.resources, contents / 'Resources/Engine', symlinks=True, copy_function=link_or_copy)
        subprocess.run(['/usr/bin/codesign', '--force', '--sign', identity, '--timestamp=none', '--entitlements',
                        str(stage / 'engine.entitlements'), str(app)], check=True)
        subprocess.run(['/usr/bin/codesign', '--verify', '--deep', '--strict', str(app)], check=True)
        final = args.output / 'ReadyEngine.app'
        if final.exists():
            shutil.rmtree(final)
        app.rename(final)
    print(f'engine host: {final}' + ('' if args.profile else ' (ad hoc: Windows games need --profile)'))


if __name__ == '__main__':
    main()
