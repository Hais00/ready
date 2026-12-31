// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import LauncherCore

/// A classic install without a cached manifest needs explicit approval,
/// separate from automatic updates. Only reuse a digest recorded at import.
/// The native transaction revalidates the record, launcher and directory.
struct ReadyEpicRecovery: Equatable {
  let launcher: String
  let digest: String
  let fingerprint: String
  let transfer: UInt64
  let reusable: UInt64
  let matched: UInt64
  let different: UInt64
  let missing: UInt64

  static func source(_ variant: GameVariant) -> [String: String]? {
    guard variant.installed, variant.platform == .windows, let root = variant.installationRoot,
          root.hasPrefix("/"), root != "/", let scan = variant.antiCheat, scan.scanComplete,
          let path = scan.linuxX64Launcher, let digest = scan.linuxX64LauncherSHA256,
          validRelativePath(path), validDigest(digest), variant.executable == root + "/" + path else { return nil }
    return ["launcherRelativePath": path, "launcherSHA256": digest]
  }

  private static func validRelativePath(_ relative: String) -> Bool {
    !relative.isEmpty && relative.utf8.count <= 4096 && !relative.utf8.contains(0) &&
      !relative.contains(":") && !relative.contains("\\") &&
      relative.split(separator: "/", omittingEmptySubsequences: false).allSatisfy {
        !$0.isEmpty && $0 != "." && $0 != ".."
      }
  }

  private static func validDigest(_ text: String) -> Bool {
    text.utf8.count == 64 && text.utf8.allSatisfy { (48...57).contains($0) || (97...102).contains($0) }
  }

  init?(_ data: [String: Any]) {
    guard let path = data["launcherRelativePath"] as? String, Self.validRelativePath(path),
          let sha = data["launcherSHA256"] as? String, Self.validDigest(sha),
          let identity = data["installationFingerprint"] as? String, Self.validDigest(identity),
          let bytes = data["requiredChunkBytes"] as? UInt64,
          let reused = data["reusedInstalledBytes"] as? UInt64,
          let valid = data["matchedFiles"] as? UInt64, let changed = data["differentFiles"] as? UInt64,
          let absent = data["missingFiles"] as? UInt64 else { return nil }
    launcher = path
    digest = sha
    fingerprint = identity
    transfer = bytes
    reusable = reused
    matched = valid
    different = changed
    missing = absent
  }

  func describes(_ variant: GameVariant) -> Bool {
    guard let expected = Self.source(variant) else { return false }
    return expected["launcherRelativePath"] == launcher && expected["launcherSHA256"] == digest
  }

  /// Never persist lists of personal files, endpoint URLs or tickets.
  var proof: [String: String] {
    ["launcherRelativePath": launcher, "launcherSHA256": digest, "installationFingerprint": fingerprint]
  }

  func message(title: String, required: UInt64) -> String {
    func size(_ bytes: UInt64) -> String {
      ByteCountFormatter.string(fromByteCount: Int64(clamping: bytes), countStyle: .file)
    }
    return loc("Manca il manifest della versione installata di %1$@. Ready ha verificato %2$@ file riutilizzabili (%3$@). La nuova edizione ha %4$@ file diversi e %5$@ mancanti.",
               title, "\(matched)", size(reusable), "\(different)", "\(missing)")
      + "\n\n" + loc("Il download dei blocchi richiede circa %1$@. Servono %2$@ liberi per preparare e verificare la nuova copia.",
                     size(transfer), size(required))
      + "\n\n" + loc("Ready conserverà l’intera cartella precedente accanto al gioco. Eventuali file personali fuori dal manifest resteranno nel backup. Questa autorizzazione vale solo per la versione verificata.")
  }
}
