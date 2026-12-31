// SPDX-License-Identifier: GPL-3.0-only
import Foundation
@preconcurrency import LauncherCore

/// Phase 6 host adapter for native C++20 `ReadySteamHost` / `ReadySteamHost.exe`
/// alongside existing `SteamWineHostBinding` and `SteamNativeHostSelection`.
enum ReadySteamHostAdapter {
  struct HostAvailability: Sendable, Equatable {
    let nativeFrameworkPresent: Bool
    let nativeHostBinary: URL?
    let windowsHostBinaries: [BinaryArchitecture: URL]
  }

  static func frameworkPresent(
    project: URL? = nil,
    environment: [String: String] = ProcessInfo.processInfo.environment
  ) -> Bool {
    let fm = FileManager.default
    if let explicitDir = environment["READY_STEAM_FRAMEWORK_DIR"], !explicitDir.isEmpty {
      let candidate = URL(fileURLWithPath: explicitDir)
        .appendingPathComponent("ReadySteam.framework/ReadySteam").path
      if fm.fileExists(atPath: candidate) { return true }
    }
    if let bundleFrameworks = Bundle.main.privateFrameworksURL {
      let bundled = bundleFrameworks.appendingPathComponent("ReadySteam.framework/ReadySteam").path
      if fm.fileExists(atPath: bundled) { return true }
    }
    if let executableDir = Bundle.main.executableURL?.deletingLastPathComponent() {
      let sibling = executableDir.appendingPathComponent("../Frameworks/ReadySteam.framework/ReadySteam").standardizedFileURL.path
      if fm.fileExists(atPath: sibling) { return true }
    }
    if let project {
      let built = project.appendingPathComponent("Build/ReadySteam/darwin-arm64/ReadySteam.framework/ReadySteam").path
      if fm.fileExists(atPath: built) { return true }
    }
    return false
  }

  static func nativeHostBinaryURL(
    project: URL,
    runtimeRoot: URL,
    stateRoot: URL? = nil
  ) -> URL? {
    let fm = FileManager.default
    var candidates = [URL]()
    if let support = Bundle.main.resourceURL {
      candidates.append(support.appendingPathComponent("ReadySupport/ReadySteamHost"))
    }
    if let stateRoot {
      candidates.append(
        stateRoot.appendingPathComponent("Components/ReadySteamHost/ReadySteamHost")
      )
    }
    candidates.append(
      runtimeRoot.appendingPathComponent("Tools/ReadySteamHost/ReadySteamHost")
    )
    candidates.append(
      project.appendingPathComponent("Build/ReadySteam/darwin-arm64/ReadySteamHost")
    )
    if let executableDir = Bundle.main.executableURL?.deletingLastPathComponent() {
      candidates.append(executableDir.appendingPathComponent("ReadySteamHost"))
      candidates.append(executableDir.appendingPathComponent("../Resources/Tools/ReadySteamHost").standardizedFileURL)
    }
    return candidates.first { fm.isExecutableFile(atPath: $0.path) }
  }

  static func windowsHostBinaryURL(
    architecture: BinaryArchitecture,
    project: URL,
    runtimeRoot: URL,
    stateRoot: URL? = nil
  ) -> URL? {
    let archDir: String
    let presetDir: String
    switch architecture {
    case .x86_64:
      archDir = "x86_64"
      presetDir = "windows-x64"
    case .x86:
      archDir = "x86"
      presetDir = "windows-x86"
    case .arm64:
      archDir = "arm64"
      presetDir = "windows-arm64"
    default:
      return nil
    }
    let fm = FileManager.default
    var candidates = [URL]()
    if let support = Bundle.main.resourceURL, architecture == .x86_64 {
      candidates.append(support.appendingPathComponent("ReadySupport/Build/ReadySteamWineHost/native/x86_64/ReadySteamHost.exe"))
    }
    if let stateRoot {
      candidates.append(
        stateRoot.appendingPathComponent("Components/ReadySteamHost/windows/\(archDir)/ReadySteamHost.exe")
      )
    }
    candidates.append(
      runtimeRoot.appendingPathComponent("Tools/ReadySteamHost/windows/\(archDir)/ReadySteamHost.exe")
    )
    candidates.append(
      project.appendingPathComponent("Build/ReadySteam/\(presetDir)/ReadySteamHost.exe")
    )
    return candidates.first { fm.isReadableFile(atPath: $0.path) }
  }

  static func availability(
    project: URL,
    runtimeRoot: URL,
    stateRoot: URL? = nil
  ) -> HostAvailability {
    var windows = [BinaryArchitecture: URL]()
    for arch in [BinaryArchitecture.x86_64, .x86, .arm64] {
      if let url = windowsHostBinaryURL(
        architecture: arch,
        project: project,
        runtimeRoot: runtimeRoot,
        stateRoot: stateRoot
      ) {
        windows[arch] = url
      }
    }
    return HostAvailability(
      nativeFrameworkPresent: frameworkPresent(project: project),
      nativeHostBinary: nativeHostBinaryURL(
        project: project,
        runtimeRoot: runtimeRoot,
        stateRoot: stateRoot
      ),
      windowsHostBinaries: windows
    )
  }

  static func diagnosticsSnapshot(
    project: URL,
    runtimeRoot: URL,
    stateRoot: URL? = nil
  ) -> [String: Any] {
    let info = availability(project: project, runtimeRoot: runtimeRoot, stateRoot: stateRoot)
    return [
      "readySteamNativeAvailable": ReadySteamBackendSelector.isNativeAvailable,
      "readySteamBackendMode": "native",
      "readySteamFrameworkPresent": info.nativeFrameworkPresent,
      "readySteamNativeHostAvailable": info.nativeHostBinary != nil,
      "readySteamWindowsHostArchitectures": info.windowsHostBinaries.keys.map(\.rawValue).sorted(),
    ]
  }
}
