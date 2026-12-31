// SPDX-License-Identifier: GPL-3.0-only
import Foundation

/// The DLL that runs 32-bit Windows programs. Its name is in the registry of the
/// prefix, and Wine's setup never replaces a name that is already there: a prefix
/// from an engine for another processor keeps `wow64cpu.dll`. Every 32-bit program
/// then crashes before its first instruction, also the installer of Wine Mono.
public enum Wow64Emulator {
  static let name = "libwow64fex.dll"

  /// Puts the engine's own emulator in the place of one that the engine does not
  /// have. True when it did. The caller holds the lease of the prefix, and no
  /// Windows process runs in it: its wineserver would write the old name again.
  /// MODULES holds the engine's Windows DLLs for this processor.
  public static func repair(prefix: URL, modules: URL) throws -> Bool {
    let fm = FileManager.default, registry = prefix.appendingPathComponent("system.reg")
    guard fm.isReadableFile(atPath: modules.appendingPathComponent(name).path),
      try fm.fileExists(atPath: registry.path)
        && registry.resourceValues(forKeys: [.isRegularFileKey]).isRegularFile == true
    else { return false }
    var data = try Data(contentsOf: registry)
    guard let key = data.range(of: Data(#"[Software\\Microsoft\\Wow64\\x86]"#.utf8)) else { return false }
    let end = data.range(of: Data("\n[".utf8), in: key.upperBound..<data.endIndex)?.lowerBound ?? data.endIndex
    guard let value = data.range(of: Data("\n@=\"".utf8), in: key.upperBound..<end),
      let quote = data.range(of: Data("\"".utf8), in: value.upperBound..<end),
      let found = String(data: data[value.upperBound..<quote.lowerBound], encoding: .utf8),
      // A path is somebody's own choice.
      !found.isEmpty, !found.contains("\\"), !found.contains("/"),
      !fm.fileExists(atPath: modules.appendingPathComponent(found.lowercased()).path)
    else { return false }
    data.replaceSubrange(value.upperBound..<quote.lowerBound, with: Data(name.utf8))
    try AtomicFile.writePrivate(data, to: registry)
    return true
  }
}
