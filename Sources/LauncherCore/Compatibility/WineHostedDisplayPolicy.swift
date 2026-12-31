// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import Darwin

/// A hosted fullscreen output uses Wine's pixel coordinates and virtual modes,
/// independently of the host NSWindow's size in AppKit points. Apply once while
/// holding the prefix lease, before preparing resident Steam services or games.
public enum WineHostedDisplayPolicy {
  public static let identity = "retina-emulated-modeset-v1"
  private static func identity(useConfiguredMonitor: Bool) -> String {
    useConfiguredMonitor ? "configured-monitor-emulated-modeset-v1" : identity
  }

  private static func directory(_ prefix: URL) throws -> URL {
    try SafePath.requireDirectoryChain(".ready", under: prefix)
    let directory = prefix.appendingPathComponent(".ready")
    try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true,
      attributes: [.posixPermissions: 0o700])
    return directory
  }
  /// The marker is committed only after Wine has successfully imported this
  /// registry file. A failed/interrupted import is retried, without wineboot.
  public static func pendingRegistry(prefix: URL, useConfiguredMonitor: Bool = false) throws -> URL? {
    let config = try directory(prefix)
    let marker = config.appendingPathComponent("hosted-display-policy")
    var info = stat()
    if lstat(marker.path, &info) == 0 {
      guard info.st_uid == getuid(), info.st_mode & mode_t(S_IFMT) == mode_t(S_IFREG),
        info.st_size <= 128 else { throw LauncherError.invalid(loc("Configurazione display Wine non valida.")) }
      if try Data(contentsOf: marker) == Data(identity(useConfiguredMonitor: useConfiguredMonitor).utf8) { return nil }
    } else if errno != ENOENT { throw LauncherError.unavailable(loc("Configurazione display Wine non accessibile.")) }
    let registry = #"""
      Windows Registry Editor Version 5.00

      [HKEY_CURRENT_USER\Software\Wine\Mac Driver]
      "RetinaMode"="\#(useConfiguredMonitor ? "N" : "Y")"

      [HKEY_CURRENT_USER\Software\Wine\X11 Driver]
      "EmulateModeset"="Y"

      """#
    var data = Data([0xff, 0xfe])
    data.append(registry.data(using: .utf16LittleEndian)!)
    let file = config.appendingPathComponent("hosted-display.reg")
    try AtomicFile.writePrivate(data, to: file)
    return file
  }
  public static func didImport(prefix: URL, useConfiguredMonitor: Bool = false) throws {
    try AtomicFile.writePrivate(Data(identity(useConfiguredMonitor: useConfiguredMonitor).utf8),
      to: try directory(prefix).appendingPathComponent("hosted-display-policy"))
  }
}
