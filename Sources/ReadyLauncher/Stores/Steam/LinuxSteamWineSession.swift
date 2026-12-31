// SPDX-License-Identifier: GPL-3.0-only
import Darwin
import Foundation
import LauncherCore

/// Locations of one Linux Wine session. The private process registry is a
/// sibling of the service's host scratch directory, outside all guest mounts.
struct LinuxSteamWineSession: Sendable {
  let directory: URL
  let sockets: URL
  let prefix: URL
  let image: URL
  let sdk: URL
  let imageDigest: String
  let sdkDigest: String
  let installation: URL
  let manifestDigest: String
  var home: URL { prefix.deletingLastPathComponent() }
  var family: URL { directory.appendingPathComponent("family", isDirectory: true) }
  var temporary: URL { directory.appendingPathComponent("tmp", isDirectory: true) }

  static func create(sockets: URL, prefix: URL, binding: SteamWineHostBinding,
                     selection: SteamWineGameSelection) throws -> Self {
    guard binding.usesInProcessEngine, binding.architecture == .x86_64,
      selection.architecture == .x86_64, binding.guardianProtocol == 2, binding.supportsDistinctLogonInstance,
      binding.path("wine").path == Bundle.main.executableURL?.resolvingSymlinksInPath().path,
      LinuxWinePrefix(rawValue: prefix.lastPathComponent) != nil else {
      throw SteamWineSessionPreparation.Failure.invalidContext
    }
    try SteamWineHostBinding.directory(prefix)
    try SafePath.requireDirectoryChain("drive_c/ReadySteam", under: prefix)
    if FileManager.default.fileExists(atPath: prefix.appendingPathComponent(".ready-windows-auth-prefix").path) {
      throw SteamWineHostProcess.Failure.existingServer
    }
    var pattern = Array("/private/tmp/ready-linux-steam.XXXXXX".utf8CString)
    guard let path = pattern.withUnsafeMutableBufferPointer({
      mkdtemp($0.baseAddress!).map { String(cString: $0) }
    }) else { throw SteamWineHostProcess.Failure.system(errno) }
    let result = Self(directory: URL(fileURLWithPath: path, isDirectory: true), sockets: sockets, prefix: prefix,
      image: selection.executable, sdk: selection.sdk, imageDigest: selection.executableSHA256,
      sdkDigest: selection.sdkSHA256, installation: selection.installation, manifestDigest: binding.sessionBindingDigest)
    do {
      for folder in [result.family, result.temporary] {
        guard mkdir(folder.path, 0o700) == 0 else { throw SteamWineHostProcess.Failure.system(errno) }
      }
      return result
    } catch { result.remove(); throw error }
  }

  func matches(_ binding: SteamWineHostBinding, _ selection: SteamWineGameSelection) -> Bool {
    binding.sessionBindingDigest == manifestDigest && binding.usesInProcessEngine &&
      selection.installation == installation && selection.executable == image && selection.sdk == sdk &&
      selection.executableSHA256 == imageDigest && selection.sdkSHA256 == sdkDigest
  }

  func remove() {
    // Called after the worker, guardian, and guest are all finished.
    try? FileManager.default.removeItem(at: directory)
  }

  func policy(_ binding: SteamWineHostBinding, offline: Bool) -> String {
    LinuxSteamPolicy.make(engine: binding.path("wine"), guardian: binding.path("guardian"),
      readRoots: binding.readRoots + [installation], home: home, ipc: sockets, family: family,
      temporary: temporary, offline: offline, wineNetworkPolicy: WineNetworkPolicyFile.shared.url)
  }

  func environment(_ binding: SteamWineHostBinding) -> [String: String] {
    var environment = ["READY_LINUX_STORE_IPC": sockets.path, "READY_LINUX_STORE_FAMILY": family.path,
     "READY_LINUX_STORE_GAME": installation.path, "READY_LINUX_STORE_IMAGE": image.path,
     "READY_LINUX_STORE_IMAGE_SHA256": imageDigest, "READY_LINUX_STORE_SDK": sdk.path,
     "READY_STEAM_SDK_SHA256": sdkDigest,
     "READY_LINUX_STORE_CLIENT": binding.path("client").deletingLastPathComponent().path,
     "READY_LINUX_STORE_DOTNET": binding.reservedMount,
     "READY_LINUX_STORE_WORKER": binding.workerPath.deletingLastPathComponent().path,
     "READY_LINUX_STORE_WORKER_SHA256": binding.workerDigest,
     "TMPDIR": temporary.path + "/", "MallocNanoZone": "0"]
    environment["READY_LINUX_STORE_NATIVE_WORKER"] = "native-pe-v1"
    return environment
  }

  // The SessionManager worker already holds the prefix lease. Complete Wine
  // initialization offline before asking the account broker for a grant.
  func bootstrap(binding: SteamWineHostBinding, sessionID: UUID) throws {
    let context = SteamWineHostProcess.Context(prefix: prefix, wine: binding.path("wine"),
      wineserver: binding.path("wineserver"), sessionID: sessionID,
      nonce: UUID().uuidString.replacingOccurrences(of: "-", with: "").lowercased(), linux: self)
    let rules = directory.appendingPathComponent("bootstrap.sb")
    try AtomicFile.writePrivate(Data(policy(binding, offline: true).utf8), to: rules)
    let task = Process()
    task.executableURL = URL(fileURLWithPath: "/usr/bin/sandbox-exec")
    task.arguments = ["-f", rules.path, context.wine.path, "--ready-linux-store", "bootstrap"]
    task.currentDirectoryURL = temporary
    task.environment = SteamWineHostProcess.environment(binding: binding, context: context, state: directory)
    task.standardInput = FileHandle.nullDevice
    task.standardOutput = FileHandle.nullDevice
    task.standardError = FileHandle.nullDevice
    try task.run()
    task.waitUntilExit()
    guard task.terminationReason == .exit, task.terminationStatus == 0,
      FileManager.default.fileExists(atPath: family.appendingPathComponent("processes").path),
      FileManager.default.fileExists(atPath: prefix.appendingPathComponent("system.reg").path) else {
      throw LauncherError.unavailable(loc("Wine Linux non ha inizializzato il prefix privato di Steam."))
    }
  }
}
