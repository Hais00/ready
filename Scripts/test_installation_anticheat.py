#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Verify install-time anti-cheat evidence and its library encoding."""
import hashlib
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "StoreBridge"))
from installation_anticheat import scan_installation, scan_launches

LAUNCHER = "Binaries/Win64/Example_EAC.exe"


def fixture(root):
    launcher = root / LAUNCHER
    launcher.parent.mkdir(parents=True)
    pe = b"MZ" + bytes(58) + struct.pack("<I", 64) + b"PE\0\0" + struct.pack("<H", 0x8664)
    launcher.write_bytes(pe)
    return launcher


def check_scanner(root):
    launcher = fixture(root)
    content = launcher.read_bytes()
    chooser = launcher.with_name("Launcher.exe")
    entry = {"platform": "windows", "executable": str(chooser)}
    assert scan_installation(root, "epic", "Title", entry)["linuxX64Launcher"] is None
    chooser.write_bytes(content + b"store chooser")
    unrelated = root / "Launcher.exe"
    unrelated.write_bytes(content)
    for store in ("steam", "epic"):
        report, protected, other, missing = scan_launches(root, store, [
            entry, dict(entry, executable=str(launcher)), dict(entry, executable=str(unrelated)), None])
        assert report["providers"] == ["easyAntiCheat"] and report["scanComplete"]
        assert report["linuxX64Launcher"] == chooser.relative_to(root).as_posix()
        assert report["linuxX64LauncherSHA256"] == hashlib.sha256(chooser.read_bytes()).hexdigest()
        assert protected["linuxX64Launcher"] == LAUNCHER
        assert protected["linuxX64LauncherSHA256"] == hashlib.sha256(content).hexdigest()
        assert not other["linuxX64Launcher"] and not missing["linuxX64Launcher"]
    assert scan_installation(root, "gog", "Title", entry)["linuxX64Launcher"] is None
    alternative = launcher.with_name("Other_EAC.exe")
    alternative.write_bytes(content)
    assert not scan_installation(root, "epic", "Title", entry)["linuxX64Launcher"]
    alternative.unlink()
    chooser.write_bytes(b"not an executable")
    assert not scan_installation(root, "epic", "Title", entry)["linuxX64Launcher"]
    chooser.write_bytes(content)
    assert launcher.read_bytes() == content

    renamed = launcher.with_name("outside.exe")
    launcher.rename(renamed)
    launcher.symlink_to(renamed)
    assert scan_installation(root, "epic", "Title", entry)["linuxX64Launcher"] is None
    launcher.unlink()
    renamed.rename(launcher)

    title = root / "Another title"
    title.mkdir()
    ordinary = title / "Game.exe"
    ordinary.write_bytes(content)
    setup = title / "EasyAntiCheat_EOS_Setup.exe"
    setup.write_bytes(content)
    ordinary_entry = dict(entry, executable=str(ordinary))
    assert not scan_installation(title, "epic", "Other", ordinary_entry)["linuxX64Launcher"]
    protected = title / "start_protected_game.exe"
    protected.write_bytes(content)
    for store, game_id in (("epic", "Other"), ("steam", "100")):
        selected = dict(entry, executable=str(protected))
        report = scan_installation(title, store, game_id, selected)
        assert report["linuxX64Launcher"] == protected.name and report["protectedBootstrap"]
        assert not scan_installation(title, store, game_id, ordinary_entry)["linuxX64Launcher"]
        assert not scan_installation(title, store, game_id, dict(entry, executable=str(launcher)))["linuxX64Launcher"]
    protected.unlink()
    for library in ("easyanticheat_x64.dll", "easyanticheat_x64.so"):
        (title / library).touch()
    assert scan_installation(title, "steam", "100", ordinary_entry)["linuxX64Launcher"] == "Game.exe"
    (title / "BattlEye").mkdir()
    assert not scan_installation(title, "epic", "Other", ordinary_entry)["linuxX64Launcher"]


SWIFT = r'''
import CryptoKit
import Foundation
import LauncherCore

// Keep the GPU picker test independent of IOKit and the host PCI database.
struct ExternalGPUDescription {
  let name: String
  let board: String? = nil
  init(_ device: ExternalGPUDeviceInfo) { name = device.pciID }
}

@main struct Check {
  static func main() throws {
    let root = URL(fileURLWithPath: CommandLine.arguments[1])
    let launcher = "Binaries/Win64/Example_EAC.exe"
    let original = root.appendingPathComponent(launcher)
    let digest = SHA256.hash(data: try Data(contentsOf: original)).map { String(format: "%02x", $0) }.joined()
    let evidence = InstallationAntiCheat(providers: [.easyAntiCheat], scanComplete: true,
      protectedBootstrap: false, linuxX64Launcher: launcher, linuxX64LauncherSHA256: digest)
    let variant = GameVariant(id: "win", platform: .windows, architecture: .x86_64,
      executable: original.path, installationRoot: root.path, installed: true, antiCheat: evidence)
    var pe = try Data(contentsOf: original)
    precondition(!ArchitectureProbe.requiresX64CLR(pe))
    pe.append(Data(repeating: 0, count: 328 - pe.count))
    pe[64 + 20] = 240
    let optional = 64 + 24
    pe[optional] = 11
    pe[optional + 1] = 2
    pe[optional + 108] = 16
    let clr = optional + 112 + 14 * 8
    pe[clr + 1] = 0x20
    pe[clr + 4] = 72
    precondition(ArchitectureProbe.requiresX64CLR(pe))
    precondition(!ArchitectureProbe.requiresX64CLR(pe.prefix(clr + 7)))
    pe[optional + 108] = 14
    precondition(!ArchitectureProbe.requiresX64CLR(pe))
    pe[0x3f] = 255
    precondition(!ArchitectureProbe.requiresX64CLR(pe))

    let cards = [ExternalGPUDeviceInfo(vendorID: 0x10de, deviceID: 0x1e07, pciRegistryID: 8,
      pciBus: 1, pciSlot: "0", isTunnelled: true)]
    let choices = EngineGPUOption.available(devices: cards, residentID: 8)
    precondition(choices.map(\.choice) == [.automatic, .apple, .external(vendorID: 0x10de)])
    precondition(choices[0].detail.contains("10de:1e07") && choices[2].title.contains("10de:1e07"))
    precondition(EngineGPUOption.available(devices: [], residentID: 8).count == 2)
    var writer = ProtobufWriter()
    LibraryProtobufCodec.encodeGameVariant(variant, to: &writer)
    var reader = ProtobufReader(data: writer.data)
    precondition(LibraryProtobufCodec.decodeGameVariant(from: &reader) == variant)
    print("Anti-cheat metadata round-trip passed.")
  }
}
'''


def main():
    subprocess.run(["swift", "build", "--product", "LauncherCore"], cwd=ROOT, check=True)
    output = Path(subprocess.check_output(["swift", "build", "--show-bin-path"], cwd=ROOT, text=True).strip())
    modules = output if (output / "LauncherCore.swiftmodule").exists() else output / "Modules"
    with tempfile.TemporaryDirectory(prefix="ready-eac-offline-") as directory:
        work = Path(directory).resolve()
        installation = work / "game"
        installation.mkdir()
        check_scanner(installation)
        source = work / "Check.swift"
        source.write_text(SWIFT)
        binary = work / "check"
        subprocess.run(["swiftc", "-swift-version", "5", "-parse-as-library", "-I", str(modules),
                        str(source), str(ROOT / "Sources/ReadyLauncher/Settings/EngineGPUChoice.swift"),
                        str(output / "libLauncherCore.a"),
                        "-framework", "IOKit", "-framework", "Security", "-o", str(binary)], cwd=ROOT, check=True)
        subprocess.run([binary, installation], cwd=work, check=True, timeout=60)


if __name__ == "__main__":
    main()
