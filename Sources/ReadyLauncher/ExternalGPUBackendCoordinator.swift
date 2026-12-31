// SPDX-License-Identifier: GPL-3.0-only
import CryptoKit
import Darwin
import Foundation
import LauncherCore

/// Optional Ready-owned backend process configuration. When this file is
/// absent, Ready retains its existing control-helper-only behavior.
public struct ExternalGPUBackendServiceConfiguration: Codable, Equatable {
  public let schemaVersion: Int
  public let componentManifestPath: String

  public init(componentManifestPath: String) throws {
    guard componentManifestPath.hasPrefix("/"), componentManifestPath != "/",
      URL(fileURLWithPath: componentManifestPath).standardizedFileURL.path == componentManifestPath,
      !componentManifestPath.unicodeScalars.contains(where: {
        CharacterSet.controlCharacters.contains($0)
      })
    else { throw LauncherError.invalid(loc("Il percorso del componente backend GPU esterna non è valido.")) }
    schemaVersion = 1
    self.componentManifestPath = componentManifestPath
  }

  private enum CodingKeys: String, CodingKey { case schemaVersion, componentManifestPath }

  public init(from decoder: Decoder) throws {
    let container = try decoder.container(keyedBy: CodingKeys.self)
    do {
      try self.init(componentManifestPath: container.decode(String.self, forKey: .componentManifestPath))
      guard try container.decode(Int.self, forKey: .schemaVersion) == 1 else {
        throw LauncherError.invalid(loc("Unsupported external GPU backend configuration version."))
      }
    } catch {
      throw DecodingError.dataCorrupted(
        .init(codingPath: decoder.codingPath, debugDescription: error.localizedDescription))
    }
  }

  public static func fileURL(paths: LauncherPaths) -> URL {
    paths.root.appendingPathComponent("ExternalGPUControl/backend.json")
  }

  public func save(paths: LauncherPaths) throws {
    try paths.prepare()
    let relativeDirectory = "ExternalGPUControl"
    try FileManager.default.createDirectory(
      at: paths.root.appendingPathComponent(relativeDirectory, isDirectory: true),
      withIntermediateDirectories: true, attributes: [.posixPermissions: 0o700])
    try SafePath.requireDirectoryChain(relativeDirectory, under: paths.root)
    let url = Self.fileURL(paths: paths)
    var info = stat()
    if lstat(url.path, &info) == 0 {
      try Self.validatePrivateRegularFile(info, maxSize: 16_384)
    } else if errno != ENOENT {
      throw LauncherError.invalid(loc("La configurazione del backend GPU esterna non è leggibile."))
    }
    try AtomicFile.writePrivate(try JSONEncoder().encode(self), to: url)
  }

  fileprivate static func validatePrivateRegularFile(_ info: stat, maxSize: Int) throws {
    guard info.st_mode & mode_t(S_IFMT) == mode_t(S_IFREG), info.st_uid == getuid(),
      info.st_mode & 0o077 == 0, info.st_size > 0, info.st_size <= Int64(maxSize)
    else { throw LauncherError.invalid(loc("La configurazione backend deve essere un file privato dell’utente.")) }
  }
}

public enum ExternalGPUBackendCoordinatorState: String, Codable {
  case unconfigured
  case starting
  case running
  case stopping
  case stopped
  case invalid
  case lost
}

public struct ExternalGPUBackendCoordinatorSnapshot: Equatable {
  public let state: ExternalGPUBackendCoordinatorState
  public let generation: UInt64
  public let serverGenerationID: UInt64?
  public let probeSessionID: UInt64?
  public let processIdentifier: Int32?
  public let diagnostic: String?
}

private struct ExternalGPUBackendManifestV1: Decodable {
  struct Binary: Decodable {
    let path: String
    let sha256: String
    let ownerUID: UInt32
    let mode: String
  }

  let schemaVersion: Int
  let component: String
  let componentDigest: String
  let architecture: String
  let role: String
  let scope: String
  let arguments: [String]
  let binary: Binary
}

private struct ExternalGPUBackendManifestV2: Decodable {
  struct SourceFile: Decodable {
    let path: String
    let sha256: String
  }

  struct Binary: Decodable {
    let binary: String
    let sha256: String
    let role: String
    let ownerUID: UInt32
    let mode: String
    let sourceFiles: [SourceFile]
  }

  struct Child: Decodable {
    let binary: String
    let sha256: String
    let role: String
    let ownerUID: UInt32
    let mode: String
    let backend: String
    let sourceFiles: [SourceFile]
  }

  let schemaVersion: Int
  let schema: String
  let component: String
  let componentDigest: String
  let architecture: String
  let role: String
  let scope: String
  let supervisor: Binary
  let child: Child
}

private struct ExternalGPUBackendExecutable {
  let url: URL
  let manifestPath: String
  let manifestVersion: Int
  let childServerURL: URL?
  let childServerSHA256: String?
}

private struct ExternalGPUBackendReadyMessage: Decodable {
  let schema: String
  let nonce: String
  let ownerGeneration: UInt64
  let serverGeneration: UInt64
  let probeSessionID: UInt64
  let controlSocket: String
  let socketDevice: UInt64
  let socketInode: UInt64
  let socketUID: UInt32
  let socketMode: UInt32
  let childSHA256: String
  let backend: String
  let deviceState: String
  let gpuCapabilities: UInt32
}

private struct ExternalGPUBackendProcessToken: Equatable {
  let generation: UInt64
  let processIdentity: ObjectIdentifier
}

private final class ExternalGPUBackendProcessGeneration {
  private(set) var generation: UInt64 = 0
  private var processIdentity: ObjectIdentifier?

  func begin(for process: Process, generation: UInt64) -> ExternalGPUBackendProcessToken {
    self.generation = generation
    let identity = ObjectIdentifier(process)
    processIdentity = identity
    return ExternalGPUBackendProcessToken(generation: generation, processIdentity: identity)
  }

  func accepts(_ token: ExternalGPUBackendProcessToken) -> Bool {
    token.generation == generation && token.processIdentity == processIdentity
  }
}

/// Owns one manifest-pinned backend supervisor process and serializes its
/// lifetime with the control client. This foundation currently owns only that
/// declared process; it does not assert that the component starts a VM, server,
/// renderer, or forwarding service, and it cannot produce GPU admission.
public final class ExternalGPUBackendCoordinator {
  private enum StartupConfiguration {
    case controlOnly
    case backend(ExternalGPUBackendExecutable)
    case invalid(String)
  }

  private let queue = DispatchQueue(label: "ready.external-gpu.backend-coordinator")
  private let stateLock = NSLock()
  private let startAuthorizationLock = NSLock()
  private let registry: ExternalGPUControlRegistry
  private let paths: LauncherPaths
  private let startupConfiguration: StartupConfiguration
  private let processGeneration = ExternalGPUBackendProcessGeneration()
  private var lifecycleGenerationCounter: UInt64 = 0
  private var didStart = false
  private var currentProcess: Process?
  private var currentProcessToken: ExternalGPUBackendProcessToken?
  private var pendingReadinessPipe: Pipe?
  private var pendingReadinessBytes = Data()
  private var pendingReadinessNonce: String?
  private var pendingSocketPath: String?
  private var pendingRunDirectory: URL?
  private var pendingSocketIdentity: (device: UInt64, inode: UInt64)?
  private var startupFailedGenerations = Set<UInt64>()
  private var waiterGenerations = Set<UInt64>()
  private var stopCompletions = [(Bool) -> Void]()
  private var stopping = false
  private var stopRequested = false
  private var stopFinished = false
  private var stopWatchdog: DispatchWorkItem?
  private var currentState = ExternalGPUBackendCoordinatorSnapshot(
    state: .unconfigured, generation: 0, serverGenerationID: nil, probeSessionID: nil,
    processIdentifier: nil, diagnostic: nil)

  public var snapshot: ExternalGPUBackendCoordinatorSnapshot {
    stateLock.lock(); defer { stateLock.unlock() }
    return currentState
  }

  public init(paths: LauncherPaths, controlRegistry: ExternalGPUControlRegistry) {
    registry = controlRegistry
    self.paths = paths
    do {
      startupConfiguration = try Self.loadConfiguration(paths: paths)
    } catch {
      startupConfiguration = .invalid(locError(error))
    }
  }

  public func start(whenAuthorized: @escaping () -> Bool = { true }) {
    queue.async { [weak self] in
      guard let self, whenAuthorized(), !self.stopping, self.currentProcess == nil else { return }
      if self.didStart {
        guard case .backend = self.startupConfiguration, self.snapshot.state == .lost else { return }
      }
      self.didStart = true
      switch self.startupConfiguration {
      case .controlOnly:
        let generation = self.nextLifecycleGeneration()
        self.startAuthorizationLock.lock()
        guard !self.stopRequested, whenAuthorized() else {
          self.startAuthorizationLock.unlock()
          return
        }
        self.registry.backendLifecycleDidStart(generation: generation)
        self.setState(.running, generation: generation, process: nil, diagnostic: nil)
        self.startAuthorizationLock.unlock()
      case .invalid(let reason):
        self.startAuthorizationLock.lock()
        guard !self.stopRequested, whenAuthorized() else {
          self.startAuthorizationLock.unlock()
          return
        }
        self.setState(.invalid, generation: self.processGeneration.generation, process: nil, diagnostic: reason)
        self.registry.backendLifecycleDidFail(reason)
        self.startAuthorizationLock.unlock()
      case .backend(let executable):
        do {
          let validatedExecutable = try Self.validateBackendManifest(atPath: executable.manifestPath)
          guard validatedExecutable.url == executable.url,
            validatedExecutable.manifestVersion == executable.manifestVersion
          else {
            throw LauncherError.invalid(loc("Il componente backend GPU esterna è cambiato dopo la verifica."))
          }
          let generation = self.nextLifecycleGeneration()
          if validatedExecutable.manifestVersion == 1 {
            self.launchBackend(
              validatedExecutable, generation: generation, legacy: true,
              whenAuthorized: whenAuthorized)
            return
          }
          self.registry.backendLifecycleWillStart(generation: generation) { [weak self] in
            self?.queue.async { [weak self] in
              guard let self, !self.stopping, !self.stopRequested else { return }
              self.launchBackend(
                validatedExecutable, generation: generation,
                legacy: false,
                whenAuthorized: whenAuthorized)
            }
          }
        } catch {
          let reason = locError(error)
          self.setState(.invalid, generation: self.processGeneration.generation, process: nil, diagnostic: reason)
          self.registry.backendLifecycleDidFail(reason)
        }
      }
    }
  }

  /// Completion is true only after the control helper and owned supervisor
  /// process have both exited and Process.waitUntilExit has returned.
  public func stop(completion: @escaping (Bool) -> Void = { _ in }) {
    cancelPendingStart()
    queue.async { [weak self] in
      guard let self else { completion(false); return }
      if self.stopFinished { completion(true); return }
      self.stopCompletions.append(completion)
      guard !self.stopping else { return }
      self.stopping = true
      let state = self.snapshot
      self.setState(.stopping, generation: state.generation, process: state.processIdentifier, diagnostic: nil)
      self.registry.stop { [weak self] in
        guard let self else { return }
        self.queue.async { [weak self] in self?.stopOwnedBackend() }
      }
      self.queue.asyncAfter(deadline: .now() + 4) { [weak self] in
        guard let self, self.stopping, !self.stopFinished else { return }
        self.finishStop(success: false, diagnostic: "Timed out waiting for owned GPU backend processes to exit.")
      }
    }
  }

  /// Synchronously prevents a queued or still-validating startup from reaching
  /// Process.run. The caller still uses stop(completion:) to await owned exit.
  func cancelPendingStart() {
    startAuthorizationLock.lock()
    stopRequested = true
    startAuthorizationLock.unlock()
    registry.backendLifecycleWillStop(reason: "External GPU backend owner is being replaced.")
  }

  private func nextLifecycleGeneration() -> UInt64 {
    lifecycleGenerationCounter &+= 1
    return lifecycleGenerationCounter
  }

  private func launchBackend(
    _ executable: ExternalGPUBackendExecutable, generation: UInt64,
    legacy: Bool, whenAuthorized: () -> Bool
  ) {
    let process = Process()
    let token = processGeneration.begin(for: process, generation: generation)
    var readinessPipe: Pipe?
    var socketPath: String?
    var runDirectory: URL?
    var nonce: String?
    if !legacy {
      do {
        let prepared = try prepareReadinessDirectory()
        runDirectory = prepared.directory
        socketPath = prepared.socketPath
        nonce = Self.randomNonce()
        readinessPipe = Pipe()
      } catch {
        let reason = locError(error)
        setState(.invalid, generation: generation, process: nil, diagnostic: reason)
        registry.backendLifecycleDidFail(reason)
        return
      }
    }
    process.executableURL = executable.url
    if legacy {
      process.arguments = ["--ready-backend-supervisor"]
    } else {
      process.arguments = [
        "--ready-backend-supervisor", "--control-socket", socketPath!,
        "--ready-nonce", nonce!, "--owner-generation", String(generation),
        "--ready-fd", "1",
      ]
    }
    process.environment = ["PATH": "/usr/bin:/bin"]
    process.standardInput = FileHandle.nullDevice
    if let readinessPipe { process.standardOutput = readinessPipe }
    else { process.standardOutput = FileHandle.nullDevice }
    process.standardError = FileHandle.nullDevice
    pendingReadinessPipe = readinessPipe
    pendingReadinessBytes.removeAll(keepingCapacity: true)
    pendingReadinessNonce = nonce
    pendingSocketPath = socketPath
    pendingRunDirectory = runDirectory
    pendingSocketIdentity = nil
    process.terminationHandler = { [weak self] task in
      guard let self else { return }
      self.queue.async { [weak self] in self?.observeBackendExit(task, token: token, process: process) }
    }
    currentProcess = process
    currentProcessToken = token
    setState(.starting, generation: token.generation, process: nil, diagnostic: nil)
    do {
      startAuthorizationLock.lock()
      guard !stopRequested, whenAuthorized() else {
        startAuthorizationLock.unlock()
        currentProcess = nil
        currentProcessToken = nil
        closePendingReadinessPipe()
        cleanupReadinessDirectory()
        return
      }
      try process.run()
      readinessPipe?.fileHandleForWriting.closeFile()
      startAuthorizationLock.unlock()
      guard isCurrentBackend(token, process: process) else { return }
      if legacy {
        registry.backendLifecycleDidStart(generation: token.generation)
        setState(.running, generation: token.generation, process: process.processIdentifier, diagnostic: nil)
      } else if let pipe = readinessPipe {
        pipe.fileHandleForReading.readabilityHandler = { [weak self] handle in
          let bytes = handle.availableData
          if bytes.isEmpty { handle.readabilityHandler = nil }
          self?.queue.async { [weak self] in
            guard let self, self.isCurrentBackend(token, process: process) else { return }
            if bytes.isEmpty {
              self.finishReadiness(token: token, process: process, executable: executable)
            } else {
              self.consumeReadiness(bytes, token: token, process: process)
            }
          }
        }
        queue.asyncAfter(deadline: .now() + 5) { [weak self, weak process] in
          guard let self, let process, self.isCurrentBackend(token, process: process),
            self.snapshot.state == .starting
          else { return }
          self.failReadiness("External GPU backend READY handshake timed out.", token: token, process: process)
        }
      }
    } catch {
      startAuthorizationLock.unlock()
      currentProcess = nil
      currentProcessToken = nil
      didStart = false
      closePendingReadinessPipe()
      cleanupReadinessDirectory()
      let reason = locError(error)
      setState(.lost, generation: token.generation, process: nil, diagnostic: reason)
      registry.backendLifecycleDidFail(reason)
    }
  }

  private func prepareReadinessDirectory() throws -> (directory: URL, socketPath: String) {
    var template = Array("/tmp/rdgpu-\(getuid())-XXXXXX".utf8CString)
    let created = template.withUnsafeMutableBufferPointer { buffer -> UnsafeMutablePointer<CChar>? in
      guard let base = buffer.baseAddress else { return nil }
      return mkdtemp(base)
    }
    guard created != nil else {
      throw LauncherError.unavailable(loc("Could not create a private external GPU readiness directory."))
    }
    let createdPath = String(cString: template)
    guard chmod(createdPath, 0o700) == 0 else {
      _ = rmdir(createdPath)
      throw LauncherError.unavailable(loc("Could not secure the external GPU readiness directory."))
    }
    guard let resolvedPointer = realpath(createdPath, nil) else {
      _ = rmdir(createdPath)
      throw LauncherError.unavailable(loc("Could not canonicalize the external GPU readiness directory."))
    }
    let canonical = String(cString: resolvedPointer)
    free(resolvedPointer)
    var info = stat()
    guard lstat(canonical, &info) == 0,
      info.st_mode & mode_t(S_IFMT) == mode_t(S_IFDIR), info.st_uid == getuid(),
      info.st_mode & 0o777 == 0o700
    else {
      _ = rmdir(canonical)
      throw LauncherError.invalid(loc("External GPU readiness directory ownership or mode is unsafe."))
    }
    let socketPath = canonical + "/backend.sock"
    do { _ = try ExternalGPUControlEndpoint(unixSocketPath: socketPath) }
    catch {
      _ = rmdir(canonical)
      throw LauncherError.invalid(
        loc("Generated readiness socket path failed normalization: %1$@, bytes=%2$@, standardized=%3$@; %4$@", String(reflecting: socketPath), "\(socketPath.utf8.count)", String(reflecting: URL(fileURLWithPath: socketPath).standardizedFileURL.path), locError(error)))
    }
    return (URL(fileURLWithPath: canonical, isDirectory: true), socketPath)
  }

  private static func randomNonce() -> String {
    var bytes = [UInt8](repeating: 0, count: 16)
    bytes.withUnsafeMutableBytes { buffer in
      if let base = buffer.baseAddress { arc4random_buf(base, buffer.count) }
    }
    return bytes.map { String(format: "%02x", $0) }.joined()
  }

  private func closePendingReadinessPipe() {
    guard let pipe = pendingReadinessPipe else { return }
    pipe.fileHandleForReading.readabilityHandler = nil
    pipe.fileHandleForReading.closeFile()
    pipe.fileHandleForWriting.closeFile()
    pendingReadinessPipe = nil
    pendingReadinessBytes.removeAll(keepingCapacity: false)
  }

  private func consumeReadiness(
    _ bytes: Data, token: ExternalGPUBackendProcessToken, process: Process
  ) {
    guard isCurrentBackend(token, process: process), process.isRunning,
      snapshot.state == .starting else { return }
    pendingReadinessBytes.append(bytes)
    guard pendingReadinessBytes.count <= 4096 else {
      failReadiness("External GPU backend READY record exceeded 4096 bytes.", token: token, process: process)
      return
    }
    let newlines = pendingReadinessBytes.filter { $0 == 0x0a }.count
    if newlines > 1 || (newlines == 1 && pendingReadinessBytes.last != 0x0a) {
      failReadiness("External GPU backend emitted duplicate or trailing READY data.", token: token, process: process)
    }
  }

  private func finishReadiness(
    token: ExternalGPUBackendProcessToken, process: Process,
    executable: ExternalGPUBackendExecutable
  ) {
    guard isCurrentBackend(token, process: process), process.isRunning,
      snapshot.state == .starting else { return }
    let bytes = pendingReadinessBytes
    guard !bytes.isEmpty, bytes.count <= 4096, bytes.last == 0x0a,
      bytes.dropLast().allSatisfy({ $0 != 0x0a }),
      let nonce = pendingReadinessNonce,
      let socketPath = pendingSocketPath,
      let childHash = executable.childServerSHA256
    else {
      failReadiness("External GPU backend closed its READY channel without one complete record.", token: token, process: process)
      return
    }
    do {
      let data = Data(bytes.dropLast())
      let raw = try JSONSerialization.jsonObject(with: data, options: [])
      guard let object = raw as? [String: Any],
        Set(object.keys) == Set([
          "schema", "nonce", "ownerGeneration", "serverGeneration", "probeSessionID",
          "controlSocket", "socketDevice", "socketInode", "socketUID", "socketMode",
          "childSHA256", "backend", "deviceState", "gpuCapabilities",
        ])
      else { throw LauncherError.invalid(loc("READY record fields do not match the closed v1 schema.")) }
      let message = try JSONDecoder().decode(ExternalGPUBackendReadyMessage.self, from: data)
      guard message.schema == "ready-backend-supervisor.v1",
        message.nonce == nonce, message.ownerGeneration == token.generation,
        message.serverGeneration > 0, message.probeSessionID > 0,
        message.controlSocket == socketPath, message.socketUID == UInt32(getuid()),
        message.socketMode == 0o600, message.childSHA256 == childHash,
        message.backend == "none", message.deviceState == "unavailable",
        message.gpuCapabilities == 0
      else { throw LauncherError.invalid(loc("READY record does not match the current supervisor generation.")) }
      try validateReadySocket(path: socketPath, message: message)
      do {
        try registry.backendLifecycleDidStart(
          generation: token.generation, socketPath: socketPath,
          serverGenerationID: message.serverGeneration)
      } catch {
        throw LauncherError.invalid(
          loc("Registry rejected READY socket path %1$@, bytes=%2$@, standardized=%3$@: %4$@", String(reflecting: socketPath), "\(socketPath.utf8.count)", String(reflecting: URL(fileURLWithPath: socketPath).standardizedFileURL.path), locError(error)))
      }
      pendingSocketIdentity = (message.socketDevice, message.socketInode)
      closePendingReadinessPipe()
      pendingReadinessNonce = nil
      setState(
        .running, generation: token.generation, serverGenerationID: message.serverGeneration,
        probeSessionID: message.probeSessionID,
        process: process.processIdentifier, diagnostic: nil)
    } catch {
      failReadiness(locError(error), token: token, process: process)
    }
  }

  private func validateReadySocket(path: String, message: ExternalGPUBackendReadyMessage) throws {
    var info = stat()
    guard lstat(path, &info) == 0,
      info.st_mode & mode_t(S_IFMT) == mode_t(S_IFSOCK), info.st_uid == getuid(),
      info.st_mode & 0o777 == 0o600,
      UInt64(info.st_dev) == message.socketDevice,
      UInt64(info.st_ino) == message.socketInode
    else { throw LauncherError.invalid(loc("READY socket identity or ownership does not match the live endpoint.")) }
  }

  private func failReadiness(
    _ reason: String, token: ExternalGPUBackendProcessToken, process: Process
  ) {
    guard isCurrentBackend(token, process: process), snapshot.state == .starting else { return }
    startupFailedGenerations.insert(token.generation)
    closePendingReadinessPipe()
    setState(.invalid, generation: token.generation, process: process.processIdentifier, diagnostic: reason)
    registry.backendLifecycleDidFail(reason)
    if process.isRunning { process.terminate() }
    queue.asyncAfter(deadline: .now() + 1.5) { [weak self, weak process] in
      guard let self, let process,
        self.isCurrentBackend(token, process: process), process.isRunning
      else { return }
      _ = Darwin.kill(process.processIdentifier, SIGKILL)
    }
  }

  /// Runs only after the owned supervisor has exited and waitUntilExit has
  /// returned. It removes only a same-user socket whose identity is known.
  private func cleanupReadinessDirectory() {
    guard let directory = pendingRunDirectory, let socketPath = pendingSocketPath else { return }
    var directoryInfo = stat()
    guard lstat(directory.path, &directoryInfo) == 0,
      directoryInfo.st_mode & mode_t(S_IFMT) == mode_t(S_IFDIR),
      directoryInfo.st_uid == getuid(), directoryInfo.st_mode & 0o777 == 0o700
    else { return }
    var socketInfo = stat()
    if lstat(socketPath, &socketInfo) == 0 {
      guard let expectedIdentity = pendingSocketIdentity else { return }
      let identityMatches = UInt64(socketInfo.st_dev) == expectedIdentity.device
        && UInt64(socketInfo.st_ino) == expectedIdentity.inode
      guard socketInfo.st_mode & mode_t(S_IFMT) == mode_t(S_IFSOCK),
        socketInfo.st_uid == getuid(), identityMatches
      else { return }
      guard unlink(socketPath) == 0 else { return }
    } else if errno != ENOENT {
      return
    }
    if rmdir(directory.path) == 0 {
      pendingRunDirectory = nil
      pendingSocketPath = nil
      pendingSocketIdentity = nil
    }
  }

  private func observeBackendExit(_ task: Process, token: ExternalGPUBackendProcessToken, process: Process) {
    guard isCurrentBackend(token, process: process), !waiterGenerations.contains(token.generation) else { return }
    waiterGenerations.insert(token.generation)
    let expected = stopping
    let failedStartup = startupFailedGenerations.contains(token.generation)
    closePendingReadinessPipe()
    if !expected && !failedStartup {
      let reason = "External GPU backend supervisor exited with status \(task.terminationStatus)."
      setState(.lost, generation: token.generation, process: nil, diagnostic: reason)
      registry.backendLifecycleDidStop(generation: token.generation, reason: reason)
    }
    DispatchQueue.global(qos: .utility).async { [weak self] in
      process.waitUntilExit()
      self?.queue.async { [weak self] in
        guard let self, self.isCurrentBackend(token, process: process) else { return }
        self.currentProcess = nil
        self.currentProcessToken = nil
        self.closePendingReadinessPipe()
        self.cleanupReadinessDirectory()
        self.waiterGenerations.remove(token.generation)
        if self.stopping {
          self.stopWatchdog?.cancel()
          self.stopWatchdog = nil
          self.finishStop(success: true, diagnostic: nil)
        } else if !expected && !failedStartup {
          self.didStart = false
          self.setState(.lost, generation: token.generation, process: nil,
                        diagnostic: "External GPU backend supervisor exited.")
        } else if failedStartup {
          self.didStart = false
          self.startupFailedGenerations.remove(token.generation)
          let diagnostic = self.snapshot.diagnostic
          self.setState(
            .invalid, generation: token.generation, process: nil, diagnostic: diagnostic)
        }
      }
    }
  }

  private func stopOwnedBackend() {
    guard let process = currentProcess, let token = currentProcessToken,
      isCurrentBackend(token, process: process)
    else {
      finishStop(success: true, diagnostic: nil)
      return
    }
    if !waiterGenerations.contains(token.generation) {
      waiterGenerations.insert(token.generation)
      DispatchQueue.global(qos: .utility).async { [weak self] in
        process.waitUntilExit()
        self?.queue.async { [weak self] in
          guard let self, self.isCurrentBackend(token, process: process) else { return }
          self.currentProcess = nil
          self.currentProcessToken = nil
          self.closePendingReadinessPipe()
          self.cleanupReadinessDirectory()
          self.waiterGenerations.remove(token.generation)
          self.finishStop(success: true, diagnostic: nil)
        }
      }
    }
    if process.isRunning { process.terminate() }
    let watchdog = DispatchWorkItem { [weak self, weak process] in
      guard let self, let process,
        self.isCurrentBackend(token, process: process), process.isRunning
      else { return }
      _ = Darwin.kill(process.processIdentifier, SIGKILL)
    }
    stopWatchdog = watchdog
    queue.asyncAfter(deadline: .now() + 1.5, execute: watchdog)
  }

  private func isCurrentBackend(_ token: ExternalGPUBackendProcessToken, process: Process) -> Bool {
    processGeneration.accepts(token) && currentProcessToken == token
      && currentProcess.map(ObjectIdentifier.init) == token.processIdentity
      && ObjectIdentifier(process) == token.processIdentity
  }

  private func finishStop(success: Bool, diagnostic: String?) {
    guard stopping, !stopFinished else { return }
    stopFinished = success
    let state: ExternalGPUBackendCoordinatorState = success ? .stopped : .lost
    setState(state, generation: snapshot.generation,
             process: currentProcess?.processIdentifier, diagnostic: diagnostic)
    let completions = stopCompletions
    stopCompletions.removeAll()
    completions.forEach { $0(success) }
  }

  private func setState(
    _ state: ExternalGPUBackendCoordinatorState, generation: UInt64,
    serverGenerationID: UInt64? = nil, probeSessionID: UInt64? = nil,
    process: Int32?, diagnostic: String?
  ) {
    stateLock.lock()
    currentState = ExternalGPUBackendCoordinatorSnapshot(
      state: state, generation: generation, serverGenerationID: serverGenerationID,
      probeSessionID: probeSessionID,
      processIdentifier: process, diagnostic: diagnostic)
    stateLock.unlock()
  }

  private static func loadConfiguration(paths: LauncherPaths) throws -> StartupConfiguration {
    try SafePath.requireDirectoryChain("ExternalGPUControl", under: paths.root)
    let url = try SafePath.resolve("ExternalGPUControl/backend.json", under: paths.root)
    var info = stat()
    guard lstat(url.path, &info) == 0 else {
      if errno == ENOENT { return .controlOnly }
      throw LauncherError.invalid(loc("La configurazione backend GPU esterna non è leggibile."))
    }
    try ExternalGPUBackendServiceConfiguration.validatePrivateRegularFile(info, maxSize: 16_384)
    let configuration = try JSONDecoder().decode(
      ExternalGPUBackendServiceConfiguration.self, from: Data(contentsOf: url, options: .mappedIfSafe))
    let executable = try validateBackendManifest(atPath: configuration.componentManifestPath)
    return .backend(executable)
  }

  private static func validateBackendManifest(atPath path: String) throws -> ExternalGPUBackendExecutable {
    guard path.hasPrefix("/"), path != "/",
      URL(fileURLWithPath: path).standardizedFileURL.path == path
    else { throw LauncherError.invalid(loc("External GPU backend manifest path is invalid.")) }
    let manifestURL = URL(fileURLWithPath: path)
    let binDirectory = manifestURL.deletingLastPathComponent()
    let componentDirectory = binDirectory.deletingLastPathComponent()
    guard manifestURL.lastPathComponent == "component.json",
      binDirectory.lastPathComponent == "bin",
      validSHA256(componentDirectory.lastPathComponent)
    else { throw LauncherError.invalid(loc("External GPU backend component path is invalid.")) }
    try validateOwnedDirectoryChain(componentDirectory.path)
    try validateOwnedDirectoryChain(binDirectory.path)
    var manifestInfo = stat()
    guard lstat(path, &manifestInfo) == 0 else {
      throw LauncherError.invalid(loc("External GPU backend manifest is unavailable."))
    }
    try ExternalGPUBackendServiceConfiguration.validatePrivateRegularFile(manifestInfo, maxSize: 65_536)
    let manifestData = try Data(contentsOf: manifestURL, options: .mappedIfSafe)
    guard let root = try JSONSerialization.jsonObject(with: manifestData) as? [String: Any],
      let version = root["schemaVersion"] as? Int
    else { throw LauncherError.invalid(loc("External GPU backend manifest is malformed.")) }

    if version == 1 {
      try requireManifestKeys(root, [
        "schemaVersion", "component", "componentDigest", "architecture", "role", "scope",
        "arguments", "binary",
      ])
      let manifest = try JSONDecoder().decode(ExternalGPUBackendManifestV1.self, from: manifestData)
      guard manifest.component == "ready-external-gpu-backend-supervisor",
        manifest.componentDigest == componentDirectory.lastPathComponent,
        validSHA256(manifest.componentDigest), manifest.architecture == "arm64",
        manifest.role == "external-gpu-backend-supervisor",
        manifest.scope == "backend-lifecycle-only",
        manifest.arguments == ["--ready-backend-supervisor"],
        manifest.binary.path == "ready-external-gpu-backend-supervisor",
        manifest.binary.ownerUID == UInt32(getuid()), manifest.binary.mode.hasPrefix("0o"),
        let mode = Int(manifest.binary.mode.dropFirst(2), radix: 8), mode & 0o7000 == 0,
        mode & 0o022 == 0, validSHA256(manifest.binary.sha256)
      else { throw LauncherError.invalid(loc("External GPU backend v1 manifest is unsupported or unsafe.")) }
      let binary = binDirectory.appendingPathComponent(manifest.binary.path)
      try validatePrivateRegularFileAtPath(binary.path, maxSize: Int.max, executable: true)
      var binaryInfo = stat()
      guard lstat(binary.path, &binaryInfo) == 0,
        Int(binaryInfo.st_mode & 0o777) == mode, binaryInfo.st_mode & 0o7000 == 0
      else { throw LauncherError.invalid(loc("External GPU backend executable mode differs from its manifest.")) }
      let hash = SHA256.hash(data: try Data(contentsOf: binary, options: .mappedIfSafe))
        .map { String(format: "%02x", $0) }.joined()
      guard hash == manifest.binary.sha256.lowercased() else {
        throw LauncherError.invalid(loc("External GPU backend executable hash does not match its manifest."))
      }
      let architecture = try NativeBinaryProbe.inspect(binary)
      guard architecture == .arm64 || architecture == .universal else {
        throw LauncherError.invalid(loc("External GPU backend supervisor is not an ARM64 macOS executable."))
      }
      return ExternalGPUBackendExecutable(
        url: binary, manifestPath: path, manifestVersion: 1,
        childServerURL: nil, childServerSHA256: nil)
    }

    try requireManifestKeys(root, [
      "architecture", "child", "component", "componentDigest", "role", "schema",
      "schemaVersion", "scope", "supervisor",
    ])
    let manifest = try JSONDecoder().decode(ExternalGPUBackendManifestV2.self, from: manifestData)
    try requireManifestKeys(root["supervisor"] as? [String: Any] ?? [:], [
      "binary", "mode", "ownerUID", "role", "sha256", "sourceFiles",
    ])
    try requireManifestKeys(root["child"] as? [String: Any] ?? [:], [
      "backend", "binary", "mode", "ownerUID", "role", "sha256", "sourceFiles",
    ])
    guard manifest.schemaVersion == 2,
      manifest.schema == "ready-backend-supervisor-component.v2",
      manifest.component == "BackendSupervisor",
      manifest.componentDigest == componentDirectory.lastPathComponent,
      validSHA256(manifest.componentDigest), manifest.architecture == "arm64",
      manifest.role == "ready-external-gpu-backend-supervisor",
      manifest.scope == "local RGPU transport readiness only; no GPU/VM admission",
      manifest.supervisor.binary == "ready-external-gpu-backend-supervisor",
      manifest.supervisor.role == "owns the fixed remote-gpu-server child and reports actual RGPU transport readiness",
      manifest.supervisor.ownerUID == UInt32(getuid()), manifest.supervisor.mode == "0o0555",
      validSHA256(manifest.supervisor.sha256),
      manifest.child.binary == "remote-gpu-server",
      manifest.child.role == "RGPU transport server, backend none only; no GPU/VM admission",
      manifest.child.ownerUID == UInt32(getuid()), manifest.child.mode == "0o0555",
      manifest.child.backend == "none", validSHA256(manifest.child.sha256)
    else { throw LauncherError.invalid(loc("External GPU backend v2 manifest has unsupported fixed values.")) }
    try validateSourceFiles(manifest.supervisor.sourceFiles, expected: [
      "BackendSupervisor/CMakeLists.txt", "BackendSupervisor/README.md",
      "BackendSupervisor/build_and_stage.py", "BackendSupervisor/src/component_config.hpp.in",
      "BackendSupervisor/src/main.cpp",
    ])
    try validateSourceFiles(manifest.child.sourceFiles, expected: [
      "CMakeLists.txt", "include/remote_gpu/client.hpp", "include/remote_gpu/protocol.hpp",
      "src/client.cpp", "src/protocol.cpp", "src/server.cpp", "src/socket_io.cpp", "src/socket_io.hpp",
    ])
    var unsignedManifest = root
    unsignedManifest.removeValue(forKey: "componentDigest")
    let canonical = try JSONSerialization.data(
      withJSONObject: unsignedManifest, options: [.sortedKeys, .withoutEscapingSlashes])
    let digest = SHA256.hash(data: canonical).map { String(format: "%02x", $0) }.joined()
    guard digest == manifest.componentDigest else {
      throw LauncherError.invalid(loc("External GPU backend v2 canonical component digest does not match."))
    }
    guard manifestInfo.st_mode & 0o777 == 0o600,
      manifestInfo.st_uid == getuid()
    else { throw LauncherError.invalid(loc("External GPU backend component manifest must be owned mode 0600.")) }
    var componentInfo = stat()
    var binInfo = stat()
    guard lstat(componentDirectory.path, &componentInfo) == 0,
      lstat(binDirectory.path, &binInfo) == 0,
      componentInfo.st_uid == getuid(), componentInfo.st_mode & 0o777 == 0o700,
      binInfo.st_uid == getuid(), binInfo.st_mode & 0o777 == 0o555
    else { throw LauncherError.invalid(loc("External GPU backend component directories have unsafe ownership or modes.")) }
    let binary = binDirectory.appendingPathComponent(manifest.supervisor.binary)
    let child = binDirectory.appendingPathComponent(manifest.child.binary)
    try validateFixedV2Binary(binary, sha256: manifest.supervisor.sha256)
    try validateFixedV2Binary(child, sha256: manifest.child.sha256)
    let architecture = try NativeBinaryProbe.inspect(binary)
    let childArchitecture = try NativeBinaryProbe.inspect(child)
    guard (architecture == .arm64 || architecture == .universal),
      (childArchitecture == .arm64 || childArchitecture == .universal)
    else { throw LauncherError.invalid(loc("External GPU backend component is not an ARM64 macOS executable pair.")) }
    return ExternalGPUBackendExecutable(
      url: binary, manifestPath: path, manifestVersion: 2,
      childServerURL: child, childServerSHA256: manifest.child.sha256)
  }

  private static func requireManifestKeys(_ object: [String: Any], _ keys: [String]) throws {
    guard Set(object.keys) == Set(keys) else {
      throw LauncherError.invalid(loc("External GPU backend manifest contains missing or unknown fields."))
    }
  }

  private static func validateSourceFiles(
    _ entries: [ExternalGPUBackendManifestV2.SourceFile], expected: [String]
  ) throws {
    guard entries.map(\.path) == expected, entries.allSatisfy({ validSHA256($0.sha256) }) else {
      throw LauncherError.invalid(loc("External GPU backend source attestation list is unsupported."))
    }
  }

  private static func validateFixedV2Binary(_ url: URL, sha256 expected: String) throws {
    try validatePrivateRegularFileAtPath(url.path, maxSize: Int.max, executable: true)
    var info = stat()
    guard lstat(url.path, &info) == 0, info.st_uid == getuid(),
      info.st_mode & 0o777 == 0o555, info.st_mode & 0o7000 == 0
    else { throw LauncherError.invalid(loc("External GPU backend v2 binary must be owned mode 0555.")) }
    let digest = SHA256.hash(data: try Data(contentsOf: url, options: .mappedIfSafe))
      .map { String(format: "%02x", $0) }.joined()
    guard digest == expected else {
      throw LauncherError.invalid(loc("External GPU backend v2 binary digest does not match its manifest."))
    }
  }

  private static func validSHA256(_ value: String) -> Bool {
    value.utf8.count == 64
      && value.utf8.allSatisfy { (48...57).contains($0) || (97...102).contains($0) }
  }

  private static func validatePrivateRegularFileAtPath(
    _ path: String, maxSize: Int, executable: Bool = false
  ) throws {
    var info = stat()
    guard lstat(path, &info) == 0, info.st_mode & mode_t(S_IFMT) == mode_t(S_IFREG),
      info.st_uid == getuid(), info.st_mode & 0o022 == 0,
      info.st_size > 0, info.st_size <= Int64(maxSize),
      !executable || info.st_mode & 0o111 != 0
    else { throw LauncherError.invalid(loc("External GPU backend files must be owned private regular files.")) }
  }

  private static func validateOwnedDirectoryChain(_ path: String) throws {
    guard path.hasPrefix("/"), URL(fileURLWithPath: path).standardizedFileURL.path == path else {
      throw LauncherError.invalid(loc("External GPU backend directory path is invalid."))
    }
    let components = URL(fileURLWithPath: path).pathComponents.dropFirst()
    var current = URL(fileURLWithPath: "/", isDirectory: true)
    for component in components {
      current.appendPathComponent(component, isDirectory: true)
      var info = stat()
      let ownedComponent = current.path == path
        || current.path == URL(fileURLWithPath: path).deletingLastPathComponent().path
      guard lstat(current.path, &info) == 0,
        info.st_mode & mode_t(S_IFMT) == mode_t(S_IFDIR),
        info.st_mode & 0o002 == 0, (info.st_mode & 0o020 == 0 || info.st_uid == 0),
        !ownedComponent || (info.st_uid == getuid() && info.st_mode & 0o022 == 0)
      else { throw LauncherError.invalid(loc("External GPU backend directory chain is writable or unsafe.")) }
    }
  }
}
