# SPDX-License-Identifier: GPL-3.0-only
"""Offline arm64 staging tests using synthetic frameworks signed ad hoc."""
import importlib.util
from pathlib import Path
import platform
import plistlib
import shutil
import subprocess
import tempfile
import unittest

spec = importlib.util.spec_from_file_location("ready_webkit_package", Path(__file__).resolve().parents[1] / "package.py")
package = importlib.util.module_from_spec(spec)
spec.loader.exec_module(package)


def run(*args):
    return subprocess.check_output(args, stderr=subprocess.PIPE)


def plist(path, **keys):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(plistlib.dumps(keys))


@unittest.skipUnless(platform.system() == "Darwin" and platform.machine() == "arm64", "Apple Silicon only")
class PackageTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        root = Path(tmp.name).resolve()
        self.products = root / "WebKitBuild/Release"
        self.app = root / "Ready.app"
        self.frameworks = self.app / "Contents/Frameworks"
        self.main = self.app / "Contents/MacOS/ready"
        self.main.parent.mkdir(parents=True)
        plist(self.app / "Contents/Info.plist", CFBundleIdentifier="test.ready", CFBundleExecutable="ready",
              CFBundlePackageType="APPL", CFBundleVersion="1", LSMinimumSystemVersion="14.0")
        for name in ("WebCore/LICENSE-APPLE", "WebCore/LICENSE-LGPL-2.1", "JavaScriptCore/COPYING.LIB", "WebKitLegacy/LICENSE"):
            path = root / "Source" / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text("test notice")
        src = root / "test.c"
        src.write_text('const char* api[] = {"readyStopDisplayCapture", "readyDisplayCaptureActive", "readyChooseDisplayForOrigin:requestingOrigin:completionHandler:", "readyDrawWidth:height:completionHandler:", "readyCaptureWidth:height:completionHandler:", "readySetVideoRoute:handler:"}; int main() { return 0; }')
        self.compiler = ["xcrun", "clang", src, "-Wl,-headerpad_max_install_names"]
        for name in package.FRAMEWORKS:
            target = self.products / (name + ".framework")
            a = target / "Versions/A"
            plist(a / "Resources/Info.plist", CFBundleIdentifier="com.apple." + name, CFBundleExecutable=name,
                  CFBundlePackageType="FMWK", CFBundleVersion="1")
            (a / "Headers").mkdir()
            (a / "Headers/Private.h").write_text("unshippable")
            (a.parent / "Current").symlink_to("A")
            for part in ("Resources", "Headers", name):
                (target / part).symlink_to("Versions/Current/" + part)
            run(*self.compiler, "-dynamiclib", "-install_name", f"/System/Library/Frameworks/{name}.framework/Versions/A/{name}",
                "-current_version", "627.1.13", "-compatibility_version", "1.0", "-o", a / name, *(["-framework", "JavaScriptCore"] if name == "WebKit" else []))
            run("codesign", "-fs", "-", target)
        for relative in ("WebKit.framework/Versions/A/Frameworks/libWebKitSwift.dylib", "libwebrtc.dylib"):
            binary = self.products / relative
            binary.parent.mkdir(parents=True, exist_ok=True)
            run(*self.compiler, "-dynamiclib", "-install_name", "@rpath/" + relative, "-o", binary)
        self.xpcs = self.products / "WebKit.framework/Versions/A/XPCServices"
        self.xpcs.mkdir()
        run(*self.compiler, "-framework", "WebKit", "-o", self.main)
        entitlements = root / "test.plist"
        plist(entitlements, **{"com.apple.security.app-sandbox": True})
        for service in package.SERVICES:
            identifier = "com.apple.WebKit." + service
            target = self.products / (identifier + ".xpc")
            (target / "Contents/MacOS").mkdir(parents=True)
            plist(target / "Contents/Info.plist", CFBundleIdentifier=identifier, CFBundleExecutable=identifier,
                  CFBundlePackageType="XPC!", CFBundleVersion="1", XPCService={})
            shutil.copyfile(self.main, target / "Contents/MacOS" / identifier)
            (target / "Contents/MacOS" / identifier).chmod(0o755)
            run("codesign", "-fs", "-", "--entitlements", entitlements, target)
            (self.xpcs / target.name).symlink_to("../../../../" + target.name)

    def test_signed_app(self):
        package.install(self.app, self.products, "-")
        run("codesign", "-fs", "-", self.app)
        run("codesign", "--verify", "--deep", "--strict", self.app)
        self.assertIn(b"@loader_path/../Frameworks/WebKit.framework/Versions/A/WebKit", run("otool", "-L", self.main))
        run(self.main)  # dyld can follow the relocated framework graph.
        wk = self.frameworks / "WebKit.framework"
        self.assertFalse((wk / "Headers").exists())
        self.assertTrue((wk / "Versions/A/Frameworks/libWebKitSwift.dylib").is_file())
        self.assertTrue((self.frameworks / "libwebrtc.dylib").is_file())
        self.assertIn(b"@loader_path/../../../JavaScriptCore.framework/Versions/A/JavaScriptCore", run("otool", "-L", wk / "WebKit"))
        self.assertTrue((self.app / "Contents/Resources/WebKit-Licenses/WebCore/LICENSE-APPLE").is_file())
        xpc = wk / "XPCServices/com.apple.WebKit.GPU.xpc"
        self.assertFalse(xpc.is_symlink())
        self.assertTrue(plistlib.loads(package._entitlements(xpc))["com.apple.security.app-sandbox"])
        self.assertIn(b"@loader_path/", run("otool", "-L", xpc / "Contents/MacOS/com.apple.WebKit.GPU"))
        self.assertTrue((self.xpcs / xpc.name).is_symlink())
        with self.assertRaises(FileExistsError):
            package.install(self.app, self.products, "-")

    def test_resident_ui(self):
        self.frameworks.mkdir()
        ui = self.frameworks / "libReadyLauncherUI.dylib"
        run(*self.compiler, "-dynamiclib", "-framework", "WebKit", "-o", ui)
        initial = self.main.read_bytes()
        package.install(self.app, self.products, "-")
        self.assertIn(b"@loader_path/WebKit.framework/Versions/A/WebKit", run("otool", "-L", ui))
        self.assertEqual(self.main.read_bytes(), initial)

    def test_unpatched_or_incompatible_build(self):
        image = self.products / "WebKit.framework/Versions/A/WebKit"
        run("xcrun", "clang", "-arch", "x86_64", "-dynamiclib", self.compiler[2], "-o", image)
        with self.assertRaisesRegex(ValueError, "Apple Silicon"):
            package.install(self.app, self.products, "-")
        image.write_bytes(b"Unpatched")
        with self.assertRaisesRegex(ValueError, "missing Ready"):
            package.install(self.app, self.products, "-")
        self.assertFalse(self.frameworks.exists())

    def test_incomplete_or_foreign_build(self):
        original = self.main.read_bytes()
        link = self.xpcs / "com.apple.WebKit.Networking.xpc"
        link.unlink()
        with self.assertRaises(ValueError):
            package.install(self.app, self.products, "-")
        link.symlink_to(self.products / "com.apple.WebKit.GPU.xpc")
        with self.assertRaises(ValueError):
            package.install(self.app, self.products, "-")
        self.assertEqual(self.main.read_bytes(), original)
        self.assertFalse(self.frameworks.exists())


if __name__ == "__main__":
    unittest.main()
