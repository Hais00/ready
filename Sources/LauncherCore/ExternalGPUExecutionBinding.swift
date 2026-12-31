// SPDX-License-Identifier: GPL-3.0-only
import CryptoKit
import Darwin
import Foundation

/// The Vulkan stream's local data endpoint is separate from RGPU control IPC.
/// A path is address metadata only; a live ExternalGPUVulkanDataChannelLease
/// and handshake identity are required before a launch plan can use it.
public enum ExternalGPUVulkanDataEndpointKind: String, Codable {
  case unixDomainSocket
}

public struct ExternalGPUVulkanDataEndpoint: Codable, Equatable {
  public let kind: ExternalGPUVulkanDataEndpointKind
  public let identifier: String

  public init(unixSocketPath: String) throws {
    try ExternalGPUExecutionBindingValidation.validateUnixSocketPath(unixSocketPath)
    kind = .unixDomainSocket
    identifier = unixSocketPath
  }

  public var launchPath: String { identifier }

  private enum CodingKeys: String, CodingKey { case kind, identifier }

  public init(from decoder: Decoder) throws {
    let container = try decoder.container(keyedBy: CodingKeys.self)
    do {
      guard try container.decode(ExternalGPUVulkanDataEndpointKind.self, forKey: .kind) == .unixDomainSocket else {
        throw LauncherError.invalid(loc("Unsupported Vulkan data endpoint kind."))
      }
      try self.init(unixSocketPath: container.decode(String.self, forKey: .identifier))
    } catch {
      throw ExternalGPUExecutionBindingValidation.decodingError(decoder, error)
    }
  }
}

/// Metadata for a distinct graphics data session and server generation. It
/// records the control-session binding but is not itself a handshake or a live
/// connection receipt; encoding it never makes a stream available.
public struct ExternalGPUVulkanDataSessionIdentity: Codable, Equatable {
  public let endpoint: ExternalGPUVulkanDataEndpoint
  public let sessionID: UInt64
  public let connectionGeneration: UInt64
  public let serverGeneration: UInt64
  public let controlSessionID: UInt64
  public let controlServerGeneration: UInt64
  public let streamIdentitySHA256: String

  public init(
    endpoint: ExternalGPUVulkanDataEndpoint, sessionID: UInt64,
    connectionGeneration: UInt64, serverGeneration: UInt64,
    controlSessionID: UInt64, controlServerGeneration: UInt64,
    streamIdentitySHA256: String
  ) throws {
    guard sessionID > 0, connectionGeneration > 0, serverGeneration > 0,
      controlSessionID > 0, controlServerGeneration > 0
    else {
      throw LauncherError.invalid(loc("Vulkan data session has an invalid stream or control generation."))
    }
    try ExternalGPUExecutionBindingValidation.validateSHA256(
      streamIdentitySHA256, field: "Vulkan data stream identity")
    self.endpoint = endpoint
    self.sessionID = sessionID
    self.connectionGeneration = connectionGeneration
    self.serverGeneration = serverGeneration
    self.controlSessionID = controlSessionID
    self.controlServerGeneration = controlServerGeneration
    self.streamIdentitySHA256 = streamIdentitySHA256.lowercased()
  }

  private enum CodingKeys: String, CodingKey {
    case endpoint, sessionID, connectionGeneration, serverGeneration
    case controlSessionID, controlServerGeneration, streamIdentitySHA256
  }

  public init(from decoder: Decoder) throws {
    let container = try decoder.container(keyedBy: CodingKeys.self)
    do {
      try self.init(
        endpoint: container.decode(ExternalGPUVulkanDataEndpoint.self, forKey: .endpoint),
        sessionID: container.decode(UInt64.self, forKey: .sessionID),
        connectionGeneration: container.decode(UInt64.self, forKey: .connectionGeneration),
        serverGeneration: container.decode(UInt64.self, forKey: .serverGeneration),
        controlSessionID: container.decode(UInt64.self, forKey: .controlSessionID),
        controlServerGeneration: container.decode(UInt64.self, forKey: .controlServerGeneration),
        streamIdentitySHA256: container.decode(String.self, forKey: .streamIdentitySHA256))
    } catch {
      throw ExternalGPUExecutionBindingValidation.decodingError(decoder, error)
    }
  }
}

final class ExternalGPUDataInvalidationObservation {
  private weak var session: ExternalGPUVulkanDataChannelLease?
  private let token: UUID
  private let lock = NSLock()
  private var cancelled = false

  init(session: ExternalGPUVulkanDataChannelLease, token: UUID) {
    self.session = session
    self.token = token
  }

  func cancel() {
    lock.lock()
    guard !cancelled else { lock.unlock(); return }
    cancelled = true
    let target = session
    session = nil
    lock.unlock()
    target?.removeInvalidationObserver(token)
  }

  deinit { cancel() }
}

/// A live, non-Codable lease for one graphics data stream. A provider may
/// construct it only after its real stream connection/handshake succeeds. The
/// current COW prototype has no such producer; a path or Codable identity alone
/// cannot authorize a launch.
public final class ExternalGPUVulkanDataChannelLease {
  public let identity: ExternalGPUVulkanDataSessionIdentity
  private let lock = NSLock()
  private var invalidationReason: String?
  private var invalidationObservers: [UUID: (String) -> Void] = [:]

  var registeredInvalidationObserverCount: Int {
    lock.lock(); defer { lock.unlock() }
    return invalidationObservers.count
  }

  init(identity: ExternalGPUVulkanDataSessionIdentity) {
    self.identity = identity
  }

  public func requireCurrentDataSession() throws {
    lock.lock(); defer { lock.unlock() }
    guard invalidationReason == nil else {
      throw LauncherError.unavailable(invalidationReason ?? loc("The Vulkan data session is no longer active."))
    }
  }

  func observeInvalidation(_ callback: @escaping (String) -> Void) -> ExternalGPUDataInvalidationObservation {
    let token = UUID()
    let reason: String?
    lock.lock()
    reason = invalidationReason
    if reason == nil { invalidationObservers[token] = callback }
    lock.unlock()
    if let reason { callback(reason) }
    return ExternalGPUDataInvalidationObservation(session: self, token: token)
  }

  public func invalidate(reason: String) {
    let safeReason = ExternalGPUExecutionBindingValidation.sanitizedReason(reason)
    let callbacks: [(String) -> Void]
    lock.lock()
    guard invalidationReason == nil else { lock.unlock(); return }
    invalidationReason = safeReason
    callbacks = Array(invalidationObservers.values)
    invalidationObservers.removeAll()
    lock.unlock()
    callbacks.forEach { $0(safeReason) }
  }

  fileprivate func removeInvalidationObserver(_ token: UUID) {
    lock.lock(); defer { lock.unlock() }
    invalidationObservers.removeValue(forKey: token)
  }
}

/// Exact host-side Wine/Vulkan loader identity captured from the selected
/// base runtime. It deliberately uses `vulkanLibrary` and the wrapper's
/// READY_BASE/vulkan path; `nativeVulkanLibrary` is a separate native-renderer
/// input and is not the loader used by Wine.
public struct ExternalGPUWineRuntimeBinding: Codable, Equatable {
  public let schemaVersion: Int
  public let runtimeIdentity: String
  public let wineWrapperPath: String
  public let wineWrapperSHA256: String
  public let wineMachOPath: String
  public let wineMachOSHA256: String
  public let wineserverPath: String
  public let wineserverSHA256: String
  public let vulkan1BuiltinPath: String
  public let vulkan1BuiltinSHA256: String
  public let winevulkanBuiltinPath: String
  public let winevulkanBuiltinSHA256: String
  public let winevulkanUnixPath: String
  public let winevulkanUnixSHA256: String
  public let win32uUnixPath: String
  public let win32uUnixSHA256: String
  public let vulkanLoaderConfiguredPath: String
  public let vulkanLoaderPath: String
  public let vulkanLoaderSHA256: String
  public let hostArchitecture: BinaryArchitecture
  /// Current Ready/Wine Vulkan route evidence covers PE64 only.
  public let windowsPEArchitecture: BinaryArchitecture

  public var identitySHA256: String {
    (try? ExternalGPUExecutionBindingValidation.canonicalSHA256(self)) ?? ""
  }

  private enum CodingKeys: String, CodingKey {
    case schemaVersion, runtimeIdentity, wineWrapperPath, wineWrapperSHA256
    case wineMachOPath, wineMachOSHA256, wineserverPath, wineserverSHA256
    case vulkan1BuiltinPath, vulkan1BuiltinSHA256, winevulkanBuiltinPath, winevulkanBuiltinSHA256
    case winevulkanUnixPath, winevulkanUnixSHA256, win32uUnixPath, win32uUnixSHA256
    case vulkanLoaderConfiguredPath, vulkanLoaderPath, vulkanLoaderSHA256
    case hostArchitecture, windowsPEArchitecture
  }

  public static func capture(from runtime: RuntimeConfiguration) throws -> ExternalGPUWineRuntimeBinding {
    guard let rawWrapper = runtime.wine, let rawServer = runtime.wineServer,
      let rawLoader = runtime.vulkanLibrary
    else {
      throw LauncherError.unavailable(loc("The selected Wine runtime lacks an explicit Vulkan loader binding."))
    }
    let wrapper = try ExternalGPUExecutionBindingValidation.regularFileURL(rawWrapper, field: "Wine wrapper")
    let server = try ExternalGPUExecutionBindingValidation.regularFileURL(rawServer, field: "wineserver")
    let wine = try runtime.selectedBaseWineLoader().standardizedFileURL.resolvingSymlinksInPath()
    let wineRoot = wrapper.deletingLastPathComponent().deletingLastPathComponent()
    let expectedWine = wineRoot.appendingPathComponent("bin/wine").standardizedFileURL.resolvingSymlinksInPath()
    guard wine == expectedWine, server.deletingLastPathComponent() == wine.deletingLastPathComponent() else {
      throw LauncherError.invalid(loc("The selected base Wine, wrapper, and wineserver do not belong to one provider."))
    }
    let wrapperText = try String(contentsOf: wrapper, encoding: .utf8)
    let basePath = try ExternalGPUExecutionBindingValidation.literalReadyBase(in: wrapperText)
    let base = try ExternalGPUExecutionBindingValidation.directoryURL(
      basePath, field: "wrapper READY_BASE")
    guard wrapperText.contains("DYLD_LIBRARY_PATH=\"$READY_BASE/vulkan:$READY_DEPS/lib")
    else {
      throw LauncherError.invalid(loc("The selected Wine wrapper does not bind its immutable Vulkan loader directory."))
    }
    let configuredLoader = try ExternalGPUExecutionBindingValidation.regularFileURL(
      rawLoader, field: "Wine Vulkan loader")
    let expectedLoaderDirectory = base.appendingPathComponent("vulkan", isDirectory: true)
      .standardizedFileURL.resolvingSymlinksInPath()
    let expectedLoaderAliasPath = expectedLoaderDirectory.appendingPathComponent("libvulkan.1.dylib").path
    let wrapperSelectedLoader = try ExternalGPUExecutionBindingValidation.regularFileURL(
      expectedLoaderAliasPath,
      field: "wrapper-selected Vulkan loader")
    guard configuredLoader == wrapperSelectedLoader,
      URL(fileURLWithPath: rawLoader).standardizedFileURL.path == expectedLoaderAliasPath,
      ExternalGPUExecutionBindingValidation.isWithin(configuredLoader, root: expectedLoaderDirectory)
    else {
      throw LauncherError.invalid(loc("The configured Vulkan loader is not the exact READY_BASE/vulkan/libvulkan.1.dylib selected by Wine."))
    }
    let windowsRoot = wineRoot.appendingPathComponent("lib/wine/x86_64-windows", isDirectory: true)
    let unixRoot = wineRoot.appendingPathComponent("lib/wine/x86_64-unix", isDirectory: true)
    let vulkan1 = try ExternalGPUExecutionBindingValidation.regularFileURL(
      windowsRoot.appendingPathComponent("vulkan-1.dll").path, field: "Wine vulkan-1 builtin")
    let winevulkanBuiltin = try ExternalGPUExecutionBindingValidation.regularFileURL(
      windowsRoot.appendingPathComponent("winevulkan.dll").path, field: "Wine winevulkan builtin")
    let winevulkanUnix = try ExternalGPUExecutionBindingValidation.regularFileURL(
      unixRoot.appendingPathComponent("winevulkan.so").path, field: "Wine winevulkan Unix module")
    let win32uUnix = try ExternalGPUExecutionBindingValidation.regularFileURL(
      unixRoot.appendingPathComponent("win32u.so").path, field: "Wine win32u Unix module")
    let wineArchitecture = try NativeBinaryProbe.inspect(wine)
    let serverArchitecture = try NativeBinaryProbe.inspect(server)
    let winevulkanArchitecture = try NativeBinaryProbe.inspectLibrary(winevulkanUnix)
    let win32uArchitecture = try NativeBinaryProbe.inspectLibrary(win32uUnix)
    let loaderArchitecture = try NativeBinaryProbe.inspectLibrary(configuredLoader)
    guard ExternalGPUExecutionBindingValidation.supportsX86_64(wineArchitecture),
      ExternalGPUExecutionBindingValidation.supportsX86_64(serverArchitecture),
      ExternalGPUExecutionBindingValidation.supportsX86_64(winevulkanArchitecture),
      ExternalGPUExecutionBindingValidation.supportsX86_64(win32uArchitecture),
      ExternalGPUExecutionBindingValidation.supportsX86_64(loaderArchitecture),
      try ArchitectureProbe.inspect(vulkan1) == .x86_64,
      try ArchitectureProbe.inspect(winevulkanBuiltin) == .x86_64
    else {
      throw LauncherError.invalid(loc("The selected Wine Vulkan call path must use x86_64 PE and Mach-O components."))
    }
    let wrapperSHA = try ExternalGPUExecutionBindingValidation.sha256(wrapper)
    let wineSHA = try ExternalGPUExecutionBindingValidation.sha256(wine)
    let serverSHA = try ExternalGPUExecutionBindingValidation.sha256(server)
    let vulkan1SHA = try ExternalGPUExecutionBindingValidation.sha256(vulkan1)
    let winevulkanPESHA = try ExternalGPUExecutionBindingValidation.sha256(winevulkanBuiltin)
    let winevulkanUnixSHA = try ExternalGPUExecutionBindingValidation.sha256(winevulkanUnix)
    let win32uSHA = try ExternalGPUExecutionBindingValidation.sha256(win32uUnix)
    let loaderSHA = try ExternalGPUExecutionBindingValidation.sha256(configuredLoader)
    return try ExternalGPUWineRuntimeBinding(
      schemaVersion: 1, runtimeIdentity: runtime.runtimeIdentity,
      wineWrapperPath: wrapper.path, wineWrapperSHA256: wrapperSHA,
      wineMachOPath: wine.path, wineMachOSHA256: wineSHA,
      wineserverPath: server.path, wineserverSHA256: serverSHA,
      vulkan1BuiltinPath: vulkan1.path, vulkan1BuiltinSHA256: vulkan1SHA,
      winevulkanBuiltinPath: winevulkanBuiltin.path,
      winevulkanBuiltinSHA256: winevulkanPESHA,
      winevulkanUnixPath: winevulkanUnix.path,
      winevulkanUnixSHA256: winevulkanUnixSHA,
      win32uUnixPath: win32uUnix.path, win32uUnixSHA256: win32uSHA,
      vulkanLoaderConfiguredPath: URL(fileURLWithPath: rawLoader).standardizedFileURL.path,
      vulkanLoaderPath: configuredLoader.path,
      vulkanLoaderSHA256: loaderSHA,
      hostArchitecture: .x86_64, windowsPEArchitecture: .x86_64)
  }

  private init(
    schemaVersion: Int, runtimeIdentity: String,
    wineWrapperPath: String, wineWrapperSHA256: String,
    wineMachOPath: String, wineMachOSHA256: String,
    wineserverPath: String, wineserverSHA256: String,
    vulkan1BuiltinPath: String, vulkan1BuiltinSHA256: String,
    winevulkanBuiltinPath: String, winevulkanBuiltinSHA256: String,
    winevulkanUnixPath: String, winevulkanUnixSHA256: String,
    win32uUnixPath: String, win32uUnixSHA256: String,
    vulkanLoaderConfiguredPath: String, vulkanLoaderPath: String,
    vulkanLoaderSHA256: String, hostArchitecture: BinaryArchitecture,
    windowsPEArchitecture: BinaryArchitecture
  ) throws {
    guard schemaVersion == 1, !runtimeIdentity.isEmpty,
      !runtimeIdentity.unicodeScalars.contains(where: { CharacterSet.controlCharacters.contains($0) }),
      hostArchitecture == .x86_64, windowsPEArchitecture == .x86_64
    else { throw LauncherError.invalid(loc("Wine Vulkan runtime binding metadata is unsupported.")) }
    for (path, field) in [
      (wineWrapperPath, "Wine wrapper"), (wineMachOPath, "Wine Mach-O"),
      (wineserverPath, "wineserver"), (vulkan1BuiltinPath, "vulkan-1 builtin"),
      (winevulkanBuiltinPath, "winevulkan builtin"), (winevulkanUnixPath, "winevulkan Unix module"),
      (win32uUnixPath, "win32u Unix module"),
      (vulkanLoaderConfiguredPath, "configured Vulkan loader"), (vulkanLoaderPath, "Vulkan loader"),
    ] { try ExternalGPUExecutionBindingValidation.validatePath(path, field: field) }
    for (digest, field) in [
      (wineWrapperSHA256, "Wine wrapper"), (wineMachOSHA256, "Wine Mach-O"),
      (wineserverSHA256, "wineserver"), (vulkan1BuiltinSHA256, "vulkan-1 builtin"),
      (winevulkanBuiltinSHA256, "winevulkan builtin"), (winevulkanUnixSHA256, "winevulkan Unix module"),
      (win32uUnixSHA256, "win32u Unix module"), (vulkanLoaderSHA256, "Vulkan loader"),
    ] { try ExternalGPUExecutionBindingValidation.validateSHA256(digest, field: field) }
    self.schemaVersion = schemaVersion
    self.runtimeIdentity = runtimeIdentity
    self.wineWrapperPath = wineWrapperPath
    self.wineWrapperSHA256 = wineWrapperSHA256.lowercased()
    self.wineMachOPath = wineMachOPath
    self.wineMachOSHA256 = wineMachOSHA256.lowercased()
    self.wineserverPath = wineserverPath
    self.wineserverSHA256 = wineserverSHA256.lowercased()
    self.vulkan1BuiltinPath = vulkan1BuiltinPath
    self.vulkan1BuiltinSHA256 = vulkan1BuiltinSHA256.lowercased()
    self.winevulkanBuiltinPath = winevulkanBuiltinPath
    self.winevulkanBuiltinSHA256 = winevulkanBuiltinSHA256.lowercased()
    self.winevulkanUnixPath = winevulkanUnixPath
    self.winevulkanUnixSHA256 = winevulkanUnixSHA256.lowercased()
    self.win32uUnixPath = win32uUnixPath
    self.win32uUnixSHA256 = win32uUnixSHA256.lowercased()
    self.vulkanLoaderConfiguredPath = vulkanLoaderConfiguredPath
    self.vulkanLoaderPath = vulkanLoaderPath
    self.vulkanLoaderSHA256 = vulkanLoaderSHA256.lowercased()
    self.hostArchitecture = hostArchitecture
    self.windowsPEArchitecture = windowsPEArchitecture
  }

  public init(from decoder: Decoder) throws {
    let container = try decoder.container(keyedBy: CodingKeys.self)
    do {
      try self.init(
        schemaVersion: container.decode(Int.self, forKey: .schemaVersion),
        runtimeIdentity: container.decode(String.self, forKey: .runtimeIdentity),
        wineWrapperPath: container.decode(String.self, forKey: .wineWrapperPath),
        wineWrapperSHA256: container.decode(String.self, forKey: .wineWrapperSHA256),
        wineMachOPath: container.decode(String.self, forKey: .wineMachOPath),
        wineMachOSHA256: container.decode(String.self, forKey: .wineMachOSHA256),
        wineserverPath: container.decode(String.self, forKey: .wineserverPath),
        wineserverSHA256: container.decode(String.self, forKey: .wineserverSHA256),
        vulkan1BuiltinPath: container.decode(String.self, forKey: .vulkan1BuiltinPath),
        vulkan1BuiltinSHA256: container.decode(String.self, forKey: .vulkan1BuiltinSHA256),
        winevulkanBuiltinPath: container.decode(String.self, forKey: .winevulkanBuiltinPath),
        winevulkanBuiltinSHA256: container.decode(String.self, forKey: .winevulkanBuiltinSHA256),
        winevulkanUnixPath: container.decode(String.self, forKey: .winevulkanUnixPath),
        winevulkanUnixSHA256: container.decode(String.self, forKey: .winevulkanUnixSHA256),
        win32uUnixPath: container.decode(String.self, forKey: .win32uUnixPath),
        win32uUnixSHA256: container.decode(String.self, forKey: .win32uUnixSHA256),
        vulkanLoaderConfiguredPath: container.decode(String.self, forKey: .vulkanLoaderConfiguredPath),
        vulkanLoaderPath: container.decode(String.self, forKey: .vulkanLoaderPath),
        vulkanLoaderSHA256: container.decode(String.self, forKey: .vulkanLoaderSHA256),
        hostArchitecture: container.decode(BinaryArchitecture.self, forKey: .hostArchitecture),
        windowsPEArchitecture: container.decode(BinaryArchitecture.self, forKey: .windowsPEArchitecture))
    } catch {
      throw ExternalGPUExecutionBindingValidation.decodingError(decoder, error)
    }
  }
}

enum ExternalGPUExecutionBindingValidation {
  static func supportsX86_64(_ architecture: BinaryArchitecture) -> Bool {
    architecture == .x86_64 || architecture == .universal
  }

  static func validateUnixSocketPath(_ path: String) throws {
    try validatePath(path, field: "Vulkan data Unix socket")
    guard path.utf8.count <= 103 else {
      throw LauncherError.invalid(loc("Vulkan data Unix socket path exceeds the platform limit."))
    }
  }

  static func validatePath(_ path: String, field: String) throws {
    guard path.hasPrefix("/"), path != "/",
      !path.unicodeScalars.contains(where: { CharacterSet.controlCharacters.contains($0) }),
      !path.split(separator: "/", omittingEmptySubsequences: false).contains(where: { $0 == "." || $0 == ".." }),
      URL(fileURLWithPath: path).standardizedFileURL.path == path
    else { throw LauncherError.invalid(loc("External GPU %1$@ path is not normalized and absolute.", field)) }
  }

  static func literalReadyBase(in wrapper: String) throws -> String {
    let assignments = wrapper.split(whereSeparator: \.isNewline).compactMap { rawLine
      -> (path: String, commented: Bool)? in
      var line = rawLine.trimmingCharacters(in: .whitespaces)
      let commented = line.hasPrefix("#")
      if commented { line = line.dropFirst().trimmingCharacters(in: .whitespaces) }
      guard line.hasPrefix("READY_BASE=") else { return nil }
      let value = String(line.dropFirst("READY_BASE=".count))
      guard value.count >= 2, let first = value.first,
        (first == "'" || first == "\""), value.last == first
      else { return nil }
      let path = String(value.dropFirst().dropLast())
      guard path.hasPrefix("/"), !path.contains("$"), !path.contains("`") else { return nil }
      return (path, commented)
    }
    // Prefer an executable assignment. A single commented copy is accepted
    // only for the Python lifecycle wrapper fixture, which cannot execute shell.
    let active = assignments.filter { !$0.commented }
    let values = active.isEmpty ? assignments.filter { $0.commented } : active
    guard values.count == 1, let path = values.first else {
      throw LauncherError.invalid(loc("The selected Wine wrapper has no unique literal READY_BASE directory."))
    }
    try validatePath(path.path, field: "wrapper READY_BASE")
    return path.path
  }

  static func validateSHA256(_ value: String, field: String) throws {
    let digest = value.lowercased()
    guard digest.utf8.count == 64,
      digest.utf8.allSatisfy({ (48...57).contains($0) || (97...102).contains($0) })
    else { throw LauncherError.invalid(loc("External GPU %1$@ identity must be a SHA-256 digest.", field)) }
  }

  static func regularFileURL(_ rawPath: String, field: String) throws -> URL {
    try validatePath(rawPath, field: field)
    let path = URL(fileURLWithPath: rawPath).standardizedFileURL.resolvingSymlinksInPath()
    var info = stat()
    guard lstat(path.path, &info) == 0,
      info.st_mode & mode_t(S_IFMT) == mode_t(S_IFREG),
      info.st_uid == getuid(), info.st_mode & 0o022 == 0,
      info.st_size > 0, info.st_size <= 1024 * 1024 * 1024,
      FileManager.default.isReadableFile(atPath: path.path)
    else { throw LauncherError.invalid(loc("External GPU %1$@ must be an owned, readable regular file.", field)) }
    return path
  }

  static func directoryURL(_ rawPath: String, field: String) throws -> URL {
    try validatePath(rawPath, field: field)
    let path = URL(fileURLWithPath: rawPath).standardizedFileURL.resolvingSymlinksInPath()
    var info = stat()
    guard lstat(path.path, &info) == 0,
      info.st_mode & mode_t(S_IFMT) == mode_t(S_IFDIR), info.st_uid == getuid(),
      info.st_mode & 0o022 == 0
    else { throw LauncherError.invalid(loc("External GPU %1$@ must be a user-owned directory.", field)) }
    return path
  }

  static func isWithin(_ path: URL, root: URL) -> Bool {
    path.path == root.path || path.path.hasPrefix(root.path + "/")
  }

  static func sha256(_ url: URL) throws -> String {
    SHA256.hash(data: try Data(contentsOf: url, options: .mappedIfSafe))
      .map { String(format: "%02x", $0) }.joined()
  }

  static func canonicalSHA256<T: Encodable>(_ value: T) throws -> String {
    let encoder = JSONEncoder()
    encoder.outputFormatting = [.sortedKeys]
    let data = try encoder.encode(value)
    return SHA256.hash(data: data).map { String(format: "%02x", $0) }.joined()
  }

  static func decodingError(_ decoder: Decoder, _ error: Error) -> DecodingError {
    .dataCorrupted(.init(codingPath: decoder.codingPath, debugDescription: error.localizedDescription))
  }

  static func sanitizedReason(_ input: String) -> String {
    let value = String(input.unicodeScalars.filter {
      !CharacterSet.controlCharacters.contains($0)
    }.prefix(256)).trimmingCharacters(in: .whitespacesAndNewlines)
    return value.isEmpty ? loc("The Vulkan data channel was disconnected.") : value
  }
}
