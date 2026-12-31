# SPDX-License-Identifier: GPL-3.0-only
"""Stage Xcode's macOS WebKit products before sign_ready signs the launcher.

Keep runtime resources and XPC services, never Xcode's private headers. Resolve
build-tree links in a temporary copy. Neither the products nor the application
being replaced by the build are edited in place.
"""
import mmap
import os
from pathlib import Path
import plistlib
import re
import shutil
import subprocess
import tempfile


FRAMEWORKS = ("WebKit", "WebKitLegacy", "JavaScriptCore", "WebCore", "WebGPU", "WebInspectorUI")
SERVICES = ("WebContent", "WebContent.CaptivePortal", "WebContent.EnhancedSecurity",
            "WebContent.Development", "GPU", "Networking", "Model")
LIBRARIES = ("libANGLE-shared.dylib", "libwebrtc.dylib", "libWebKitSwift.dylib")
SELECTORS = (b"readyStopDisplayCapture\0", b"readyDisplayCaptureActive\0", b"readyChooseDisplayForOrigin:requestingOrigin:completionHandler:\0",
             b"readyDrawWidth:height:completionHandler:\0", b"readySetVideoRoute:handler:\0", b"readyCaptureWidth:height:completionHandler:\0")


def _tool(command, *args):
    return subprocess.check_output(["/usr/bin/" + command, *args], text=True)


def _version(value):
    return tuple(int(part) for part in (value + ".0.0").split(".")[:3])


def _image(path, kind):
    if path.is_symlink() or not path.is_file() or not os.access(path, os.X_OK):
        raise ValueError(f"Missing {kind} binary: {path}")
    if _tool("lipo", "-archs", path).strip() != "arm64":
        raise ValueError(f"Expected an Apple Silicon build: {path}")
    if kind not in _tool("otool", "-hv", path).split():
        raise ValueError(f"Expected {kind}: {path}")
    commands = _tool("otool", "-l", path)
    version = re.search(r"cmd LC_BUILD_VERSION\s+cmdsize \d+\s+platform (?:1|MACOS)\s+minos ([0-9.]+)", commands)
    if not version:
        raise ValueError(f"Not a macOS build: {path}")
    names = re.findall(r"cmd LC_(\w+_DYLIB)\s+cmdsize \d+\s+name (.+?) \(offset \d+\)", commands)
    dependencies = [name for cmd, name in names if cmd != "ID_DYLIB"]
    if len(set(dependencies)) != len(dependencies):
        raise ValueError(f"Duplicate load command: {path}")
    return version[1], dependencies


def _info(path, kind, expected):
    info = plistlib.loads(path.read_bytes())
    executable = info.get("CFBundleExecutable", "")
    if (info.get("CFBundlePackageType") != kind or info.get("CFBundleIdentifier") != expected
            or not executable or Path(executable).name != executable or not info.get("CFBundleVersion")):
        raise ValueError(f"Incompatible bundle: {path}")
    return executable, info["CFBundleVersion"]


def _copy_products(products, frameworks):
    # The Release project emits a symlink per service to the top-level
    # product. Keep Apple's bundle layout but replace each link with its code.
    bundles = {}
    names = list(FRAMEWORKS)
    if (products / "_WebKit_SwiftUI.framework").exists():
        names.append("_WebKit_SwiftUI")
    for name in names:
        src = products / (name + ".framework")
        dst = frameworks / src.name
        if src.is_symlink() or not src.is_dir():
            raise ValueError(f"Missing WebKit product: {src}")
        a = src / "Versions/A"
        if a.resolve(strict=True) != a or (src / name).resolve(strict=True) != a / name:
            raise ValueError(f"Incompatible framework version: {src}")
        identifier = "com.apple." + name if name != "_WebKit_SwiftUI" else "com.apple.WebKit.-WebKit-SwiftUI"
        binary, version = _info(a / "Resources/Info.plist", "FMWK", identifier)
        if binary != name:
            raise ValueError(f"Unexpected framework executable: {binary}")
        bundles[dst] = dst / "Versions/A" / name
        target = dst / "Versions/A"
        target.mkdir(parents=True)
        (dst / "Versions/Current").symlink_to("A")
        for entry in ("Resources", name):
            source = a / entry
            if source.is_symlink():
                raise ValueError(f"Unexpected framework link: {source}")
            if entry == name:
                shutil.copy2(source, target / entry)
            else:
                shutil.copytree(source, target / entry, symlinks=True)
            (dst / entry).symlink_to("Versions/Current/" + entry)
        if name == "WebKit":
            webkit_version = version
            with (target / name).open("rb") as f, mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as image:
                if any(image.find(marker) == -1 for marker in SELECTORS):
                    raise ValueError("WebKit is missing Ready's drawing or video API")
    source = products / "WebKit.framework/Versions/A/XPCServices"
    target = frameworks / "WebKit.framework/Versions/A/XPCServices"
    target.mkdir()
    (frameworks / "WebKit.framework/XPCServices").symlink_to("Versions/Current/XPCServices")
    if source.resolve(strict=True) != source:
        raise ValueError(f"Unexpected XPCServices link: {source}")
    for service in SERVICES:
        identifier = "com.apple.WebKit." + service
        name = identifier + ".xpc"
        src = source / name
        if src.is_symlink():
            if src.resolve(strict=True) != products / name:
                raise ValueError(f"Unexpected XPC link: {src}")
        elif (products / name).exists():
            raise ValueError(f"Ambiguous XPC products: {src}")
        dst = target / name
        shutil.copytree(src, dst, symlinks=True)
        binary, version = _info(dst / "Contents/Info.plist", "XPC!", identifier)
        if version != webkit_version:
            raise ValueError(f"Mismatched WebKit and XPC versions: {name}")
        bundles[dst] = dst / "Contents/MacOS" / binary

    for name in LIBRARIES:
        source = products / name
        parent = frameworks
        if name == "libWebKitSwift.dylib":
            # WebKitSwift.xcconfig builds directly into this subdirectory.
            # WebKitSwiftSoftLink.mm and the sandbox require the same path.
            subpath = Path("WebKit.framework/Versions/A/Frameworks")
            nested = products / subpath / name
            if nested.is_file():
                if source.exists() and not nested.samefile(source):
                    raise ValueError(f"Ambiguous WebKit libraries: {name}")
                source = nested
            parent = frameworks / subpath
            parent.mkdir()
            (frameworks / "WebKit.framework/Frameworks").symlink_to("Versions/Current/Frameworks")
        elif name == "libANGLE-shared.dylib" and not source.exists():
            continue  # Some builds link ANGLE statically.
        if not source.is_file() or source.resolve(strict=True) != source:
            raise ValueError(f"Missing WebKit runtime library: {source}")
        shutil.copy2(source, parent / name)
        bundles[parent / name] = parent / name
    for entry in frameworks.rglob("*"):
        if entry.is_symlink() and (entry.readlink().is_absolute() or not entry.resolve(strict=True).is_relative_to(frameworks)):
            raise ValueError(f"External WebKit link: {entry}")
    return bundles


def _relocate(path, kind, root, images, dependencies, launcher=False):
    changes = []
    if not launcher and kind == "DYLIB":
        changes.extend(("-id", "@rpath/" + images[path.name].relative_to(root).as_posix()))
    targets = set()
    for old in sorted(dependencies):
        name = Path(old).name
        if name in images:
            if name in targets:
                raise ValueError(f"Duplicate dependency {name} in {path}")
            targets.add(name)
            new = "@loader_path/" + os.path.relpath(images[name], path.parent)
            if new != old:
                changes.extend(("-change", old, new))
        elif name in LIBRARIES or (not launcher and not old.startswith(("/System/Library/", "/usr/lib/", "@rpath/libswift"))):
            raise ValueError(f"Unresolved WebKit dependency {old} in {path}")
    if (launcher or kind == "EXECUTE") and "WebKit" not in targets:
        raise ValueError(f"Missing WebKit load command: {path}")
    if changes:
        subprocess.run(["/usr/bin/install_name_tool", *changes, path], check=True)


def _entitlements(path):
    return subprocess.check_output(["/usr/bin/codesign", "-d", "--entitlements", "-", "--xml", path],
                                   stderr=subprocess.DEVNULL)


def _sign(bundle, identity, entitlements, work):
    flags = ["--preserve-metadata=identifier,flags"]
    if entitlements:
        source = work / "original-entitlements.plist"
        source.write_bytes(entitlements)
        flags += ["--entitlements", str(source)]
    subprocess.run(["/usr/bin/codesign", "--force", "--sign", identity, "--timestamp=none", *flags, bundle], check=True)
    if entitlements and plistlib.loads(_entitlements(bundle)) != plistlib.loads(entitlements):
        raise ValueError(f"Entitlements changed: {bundle}")


def _notices(products, destination):
    source = products.parent.parent / "Source"
    for required in ("WebCore/LICENSE-APPLE", "WebCore/LICENSE-LGPL-2.1", "JavaScriptCore/COPYING.LIB", "WebKitLegacy/LICENSE"):
        if not (source / required).is_file():
            raise ValueError(f"WebKit source checkout required for notices: {source / required}")
    for folder, _, names in os.walk(source):
        for name in names:
            if not re.fullmatch(r"(LICENSE|LICENCE|COPYING|NOTICE|PATENTS)([-._].*)?", name):
                continue
            path = Path(folder) / name
            if path.is_symlink() or not path.is_file():
                continue
            target = destination / path.relative_to(source)
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(path, target)
    for path in Path(__file__).parent.iterdir():
        if path.suffix in (".json", ".patch", ".md") and path.is_file():
            shutil.copyfile(path, destination / path.name)
    receipt = products / "ready-webkit.json"
    if receipt.is_file():
        shutil.copyfile(receipt, destination / receipt.name)


def install(app: Path, products: Path, identity: str):
    """Called on a disposable Ready.app stage. The caller signs the outer image."""
    products = products.resolve(strict=True)
    contents = app.resolve(strict=True) / "Contents"
    frameworks = contents / "Frameworks"
    resources = contents / "Resources"
    info = contents / "Info.plist"
    if not identity or any(p.is_symlink() for p in (contents, frameworks, resources, info)):
        raise ValueError("Invalid Ready staging layout or signing identity")
    metadata = plistlib.loads(info.read_bytes())
    executable = metadata["CFBundleExecutable"]
    if Path(executable).name != executable:
        raise ValueError("Invalid Ready executable")
    ui = frameworks / "libReadyLauncherUI.dylib"
    launcher = ui if ui.is_file() else contents / "MacOS" / executable
    if launcher.is_symlink() or launcher.resolve(strict=True) != launcher:
        raise ValueError(f"Unexpected launcher link: {launcher}")
    with tempfile.TemporaryDirectory(prefix="ready-webkit-", dir=app.resolve().parent) as tmp:
        work = Path(tmp)
        stage = work / "Frameworks"
        bundles = _copy_products(products, stage)
        notices = work / "WebKit-Licenses"
        for path in [resources / notices.name, frameworks / "libWebKitSwift.dylib",
                     *(frameworks / item.name for item in stage.iterdir())]:
            if path.exists() or path.is_symlink():
                raise FileExistsError(path)
        # Point at the actual versioned images. Loader-relative paths inside
        # them then have the same base with or without symlink resolution.
        images = {bundle.stem: binary for bundle, binary in bundles.items() if bundle.suffix == ".framework"}
        images.update({p.name: p for p in bundles if p.suffix == ".dylib"})
        minimum = [metadata.get("LSMinimumSystemVersion", "14.0")]
        for bundle, binary in sorted(bundles.items(), key=lambda pair: -len(pair[0].parts)):
            kind = "EXECUTE" if bundle.suffix == ".xpc" else "DYLIB"
            version, dependencies = _image(binary, kind)
            minimum.append(version)
            original = _entitlements(binary)
            _relocate(binary, kind, stage, images, dependencies)
            _sign(bundle, identity, original, work)
        for bundle in stage.iterdir():
            subprocess.run(["/usr/bin/codesign", "--verify", "--deep", "--strict", bundle], check=True)
        staged_launcher = work / launcher.relative_to(contents)
        staged_launcher.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(launcher, staged_launcher)
        kind = "DYLIB" if launcher == ui else "EXECUTE"
        version, dependencies = _image(staged_launcher, kind)
        minimum.append(version)
        _relocate(staged_launcher, kind, stage, images, dependencies, launcher=True)
        _notices(products, notices)
        metadata["LSMinimumSystemVersion"] = max(minimum, key=_version)
        frameworks.mkdir(exist_ok=True)
        resources.mkdir(exist_ok=True)
        for item in list(stage.iterdir()):
            if item != staged_launcher:
                item.rename(frameworks / item.name)
        notices.rename(resources / notices.name)
        staged_launcher.replace(launcher)
        info.write_bytes(plistlib.dumps(metadata))
