// SPDX-License-Identifier: GPL-3.0-only
import CryptoKit
import Darwin
import Foundation
import LauncherCore

/// Administrative connection configuration. This contains only a helper
/// component path and an existing AF_UNIX service endpoint; it never starts a
/// VM, server, driver, or renderer.
public struct ExternalGPUControlServiceConfiguration: Codable, Equatable {
  public let schemaVersion: Int
  public let componentManifestPath: String
  public let socketPath: String
  public let clientName: String

  public init(
    componentManifestPath: String, socketPath: String, clientName: String = "Ready"
  ) throws {
    guard componentManifestPath.hasPrefix("/"), componentManifestPath != "/",
      URL(fileURLWithPath: componentManifestPath).standardizedFileURL.path == componentManifestPath,
      !componentManifestPath.unicodeScalars.contains(where: { CharacterSet.controlCharacters.contains($0) })
    else {
      throw LauncherError.invalid(loc("Il percorso del componente di controllo GPU esterno non è valido."))
    }
    _ = try ExternalGPUControlEndpoint(unixSocketPath: socketPath)
    guard !clientName.isEmpty, clientName.utf8.count <= 128,
      !clientName.unicodeScalars.contains(where: { CharacterSet.controlCharacters.contains($0) })
    else {
      throw LauncherError.invalid(loc("Il nome del client di controllo GPU esterno non è valido."))
    }
    schemaVersion = 1
    self.componentManifestPath = componentManifestPath
    self.socketPath = socketPath
    self.clientName = clientName
  }

  private enum CodingKeys: String, CodingKey {
    case schemaVersion, componentManifestPath, socketPath, clientName
  }

  public init(from decoder: Decoder) throws {
    let container = try decoder.container(keyedBy: CodingKeys.self)
    do {
      try self.init(
        componentManifestPath: container.decode(String.self, forKey: .componentManifestPath),
        socketPath: container.decode(String.self, forKey: .socketPath),
        clientName: container.decode(String.self, forKey: .clientName))
      guard try container.decode(Int.self, forKey: .schemaVersion) == 1 else {
        throw LauncherError.invalid(loc("Unsupported external GPU control service configuration version."))
      }
    } catch {
      throw DecodingError.dataCorrupted(
        .init(codingPath: decoder.codingPath, debugDescription: error.localizedDescription))
    }
  }

  public static func fileURL(paths: LauncherPaths) -> URL {
    paths.root.appendingPathComponent("ExternalGPUControl/service.json")
  }

  public func save(paths: LauncherPaths) throws {
    try paths.prepare()
    let relativeDirectory = "ExternalGPUControl"
    try SafePath.requireDirectoryChain(relativeDirectory, under: paths.root)
    let directory = try SafePath.resolve(relativeDirectory, under: paths.root)
    try FileManager.default.createDirectory(
      at: directory, withIntermediateDirectories: true,
      attributes: [.posixPermissions: 0o700])
    try SafePath.requireDirectoryChain(relativeDirectory, under: paths.root)
    let destination = directory.appendingPathComponent("service.json")
    var info = stat()
    if lstat(destination.path, &info) == 0 {
      try ExternalGPUControlRegistry.validatePrivateRegularFile(info, maxSize: 16_384)
    } else if errno != ENOENT {
      throw LauncherError.invalid(loc("Il file di configurazione GPU esterna non è leggibile."))
    }
    try AtomicFile.writePrivate(try JSONEncoder().encode(self), to: destination)
  }
}

public enum ExternalGPUControlRegistryState: String, Codable {
  case unconfigured
  case starting
  case transportReady
  case fixtureOnly
  case deviceReported
  case lost
  case invalid
  case stopped
}

/// Control-plane facts only. The RGPU1.0 protocol does not provide a Vulkan
/// device UUID or a rendering proof, so this value never identifies a launchable
/// adapter and never claims GPU readiness.
public struct ExternalGPUControlSnapshot: Equatable {
  public let state: ExternalGPUControlRegistryState
  public let serverName: String?
  public let controlSessionID: UInt64?
  public let serverGenerationID: UInt64?
  public let backend: String?
  public let deviceState: String?
  public let backendName: String?
  public let provenance: String?
  public let vendorID: UInt16?
  public let deviceID: UInt16?
  public let transportCapabilities: UInt32?
  public let gpuCapabilities: UInt32?
  public let diagnostic: String?

  public var hasAdapterIdentity: Bool { false }
  public var canLaunch: Bool { false }

  public var userMessageItalian: String {
    switch state {
    case .unconfigured:
      return loc("Il servizio GPU esterna non è configurato.")
    case .starting:
      return loc("Connessione al servizio GPU esterna in corso. Riprova tra poco.")
    case .transportReady:
      return loc("Il servizio GPU esterna risponde, ma nessun adattatore Vulkan è disponibile.")
    case .fixtureOnly:
      return loc("Il servizio GPU esterna è in modalità di verifica e non può avviare giochi.")
    case .deviceReported:
      return loc("Il servizio segnala un dispositivo, ma Ready non ha una prova di rendering.")
    case .lost:
      return loc("Il collegamento al servizio GPU esterna è stato interrotto.")
    case .invalid:
      return loc("La configurazione del servizio GPU esterna non è valida.")
    case .stopped:
      return loc("Il servizio GPU esterna è stato arrestato.")
    }
  }

  static let unconfigured = ExternalGPUControlSnapshot(
    state: .unconfigured, serverName: nil, controlSessionID: nil,
    serverGenerationID: nil, backend: nil, deviceState: nil,
    backendName: nil, provenance: nil, vendorID: nil, deviceID: nil,
    transportCapabilities: nil, gpuCapabilities: nil, diagnostic: nil)
}

private struct ExternalGPUControlHostManifest: Decodable {
  struct Binary: Decodable {
    let path: String
    let sha256: String
    let ownerUID: UInt32
    let mode: String
  }
  struct HardwareClaims: Decodable {
    let physicalGPUProbed: Bool
    let deviceUUIDAvailable: Bool
    let rendererOrPresentationAvailable: Bool
  }

  let schemaVersion: Int
  let component: String
  let componentDigest: String
  let architecture: String
  let protocolIdentifier: String
  let scope: String
  let binary: Binary
  let hardwareClaims: HardwareClaims

  private enum CodingKeys: String, CodingKey {
    case schemaVersion, component, componentDigest, architecture, scope, binary, hardwareClaims
    case protocolIdentifier = "protocol"
  }
}

private struct ExternalGPUControlHostEvent: Decodable {
  let schema: Int
  let event: String
  let scope: String?
  let protocolIdentifier: String?
  let sessionID: String?
  let serverGenerationID: String?
  let serverName: String?
  let backend: String?
  let deviceState: String?
  let backendName: String?
  let provenance: String?
  let vendorID: UInt16?
  let deviceID: UInt16?
  let transportCapabilities: UInt32?
  let gpuCapabilities: UInt32?
  let message: String?
  let errorKind: String?

  private enum CodingKeys: String, CodingKey {
    case schema, event, scope, backend, provenance
    case serverName = "server_name"
    case deviceState = "device_state"
    case backendName = "backend_name"
    case vendorID = "vendor_id"
    case deviceID = "device_id"
    case transportCapabilities = "transport_capabilities"
    case gpuCapabilities = "gpu_capabilities"
    case message
    case errorKind = "error_kind"
    case protocolIdentifier = "protocol"
    case sessionID = "session_id"
    case serverGenerationID = "server_generation_id"
  }
}

private final class WeakExternalGPUActiveSession {
  weak var value: ExternalGPUActiveSession?
  init(_ value: ExternalGPUActiveSession) { self.value = value }
}

/// Binds asynchronous helper callbacks to the exact process launch that
/// installed them. A process object identity alone is insufficient after a
/// reconnect; the monotonic generation rejects queued callbacks from old runs.
struct ExternalGPUHelperCallbackToken: Equatable {
  let generation: UInt64
  let processIdentity: ObjectIdentifier
  let backendGeneration: UInt64?

  init(generation: UInt64, processIdentity: ObjectIdentifier, backendGeneration: UInt64? = nil) {
    self.generation = generation
    self.processIdentity = processIdentity
    self.backendGeneration = backendGeneration
  }
}

final class ExternalGPUHelperCallbackGeneration {
  private(set) var generation: UInt64 = 0
  private var processIdentity: ObjectIdentifier?

  func begin(for process: Process, backendGeneration: UInt64? = nil) -> ExternalGPUHelperCallbackToken {
    generation &+= 1
    let identity = ObjectIdentifier(process)
    processIdentity = identity
    return ExternalGPUHelperCallbackToken(
      generation: generation, processIdentity: identity, backendGeneration: backendGeneration)
  }

  func accepts(_ token: ExternalGPUHelperCallbackToken) -> Bool {
    token.generation == generation && token.processIdentity == processIdentity
  }
}

/// A persistent helper-process registry for the frozen RGPU1.0 control
/// transport. It tracks only live control leases. It does not turn STATUS or
/// PING into an adapter, Vulkan, or hardware-rendering admission.
public final class ExternalGPUControlRegistry {
  private let paths: LauncherPaths
  private let queue = DispatchQueue(label: "ready.external-gpu.control-registry")
  private let snapshotLock = NSLock()
  private let backendLifecycleLock = NSLock()
  private var currentSnapshot = ExternalGPUControlSnapshot.unconfigured
  private var configuration: ExternalGPUControlServiceConfiguration?
  private var helperURL: URL?
  private var process: Process?
  private var input: FileHandle?
  private var output: FileHandle?
  private var outputBuffer = Data()
  private var intentionalStop = false
  private let helperCallbackGeneration = ExternalGPUHelperCallbackGeneration()
  private var helperCallbackToken: ExternalGPUHelperCallbackToken?
  private let backendLifecycleManaged: Bool
  private var backendLifecycleGeneration: UInt64?
  private var backendLifecycleAvailable: Bool
  private var backendLifecycleEndedGeneration: UInt64?
  private var backendSocketPath: String?
  private var expectedBackendServerGenerationID: UInt64?
  private var stopCompletions = [UInt64: [() -> Void]]()
  private var liveSessions = [UUID: WeakExternalGPUActiveSession]()
  private var leaseObservations = [UUID: ExternalGPUSessionObservation]()
  private var renderingRequests = [String: ExternalGPUExecutionRequest]()

  public var snapshot: ExternalGPUControlSnapshot {
    snapshotLock.lock(); defer { snapshotLock.unlock() }
    return currentSnapshot
  }

  public init(
    paths: LauncherPaths, startImmediately: Bool = true,
    backendLifecycleManaged: Bool = false
  ) {
    self.paths = paths
    self.backendLifecycleManaged = backendLifecycleManaged
    backendLifecycleAvailable = !backendLifecycleManaged
    do {
      try SafePath.requireDirectoryChain("ExternalGPUControl", under: paths.root)
      let url = try SafePath.resolve("ExternalGPUControl/service.json", under: paths.root)
      var configInfo = stat()
      guard lstat(url.path, &configInfo) == 0 else {
        if errno == ENOENT { return }
        throw LauncherError.invalid(loc("La configurazione del servizio GPU esterna non è leggibile."))
      }
      try Self.validatePrivateRegularFile(configInfo, maxSize: 16_384)
      let value = try JSONDecoder().decode(
        ExternalGPUControlServiceConfiguration.self, from: Data(contentsOf: url, options: .mappedIfSafe))
      guard value.schemaVersion == 1 else {
        throw LauncherError.invalid(loc("Unsupported external GPU control service configuration version."))
      }
      _ = try ExternalGPUControlEndpoint(unixSocketPath: value.socketPath)
      configuration = value
      helperURL = try Self.validateHelperManifest(atPath: value.componentManifestPath)
      setSnapshot(Self.snapshot(
        state: .starting, diagnostic: nil))
      if startImmediately {
        queue.async { [weak self] in self?.startHelper() }
      }
    } catch {
      setSnapshot(Self.snapshot(state: .invalid, diagnostic: error.localizedDescription))
    }
  }

  /// A stored selection is intentionally not enough to construct a launch
  /// request. Current RGPU1.0 reports no deviceUUID/rendering proof, including
  /// when a control session successfully reaches a backend:none server.
  public func executionRequest(
    for selection: ExternalGPUExecutionSelection
  ) throws -> ExternalGPUExecutionRequest? {
    let state = snapshot
    snapshotLock.lock()
    let admitted = renderingRequests[Self.selectionKey(selection)]
    snapshotLock.unlock()
    if let admitted {
      try admitted.validateBinding(profile: selection.profileID, gameID: selection.gameID)
      guard admitted.selection == selection, let session = admitted.session else {
        throw LauncherError.invalid(loc("Vulkan service admission does not match the saved selection."))
      }
      try session.requireCurrentRenderingSession()
      guard session.controlSessionID == state.controlSessionID,
        session.serverGeneration == state.serverGenerationID
      else {
        throw LauncherError.unavailable(loc("The rendering admission belongs to an older control session."))
      }
      return admitted
    }
    switch state.state {
    case .unconfigured:
      throw LauncherError.unavailable(loc("Il servizio GPU esterna non è configurato."))
    case .starting:
      throw LauncherError.unavailable(loc("Connessione GPU esterna in corso; riprova tra poco."))
    case .transportReady:
      throw LauncherError.unavailable(
        loc("Il servizio GPU esterna è raggiungibile ma non segnala un adattatore Vulkan disponibile."))
    case .fixtureOnly:
      throw LauncherError.unavailable(
        loc("Una fixture di protocollo non può autorizzare l’avvio tramite GPU esterna."))
    case .deviceReported:
      throw LauncherError.unavailable(
        loc("Manca una prova Vulkan legata all’adattatore e alla sessione corrente."))
    case .lost:
      reconnect()
      throw LauncherError.unavailable(loc("La sessione di controllo GPU esterna è stata persa."))
    case .invalid:
      throw LauncherError.unavailable(loc("La configurazione del servizio GPU esterna non è valida."))
    case .stopped:
      reconnect()
      throw LauncherError.unavailable(loc("Il servizio GPU esterna è arrestato."))
    }
  }

  /// Lists only selections with a live, already-admitted rendering request for
  /// this exact profile and game. RGPU control status alone never creates a
  /// picker entry. Requests are copied under the registry lock, then checked
  /// against their current binding, lease, and control generation after unlock.
  public func admittedRenderingRequests(
    profile: UUID, gameID: String
  ) -> [ExternalGPUExecutionRequest] {
    snapshotLock.lock()
    let candidates = Array(renderingRequests.values.filter {
      $0.selection.profileID == profile && $0.selection.gameID == gameID
    })
    snapshotLock.unlock()

    let control = snapshot
    guard control.state == .deviceReported,
      control.backend == "driver", control.deviceState == "ready",
      let controlSessionID = control.controlSessionID,
      let serverGenerationID = control.serverGenerationID
    else { return [] }

    let validated = candidates.filter { request in
      guard let session = request.session else { return false }
      do {
        try request.validateBinding(profile: profile, gameID: gameID)
        try session.requireCurrentRenderingSession()
        return session.controlSessionID == controlSessionID
          && session.serverGeneration == serverGenerationID
      } catch {
        return false
      }
    }
    let current = snapshot
    guard current.state == .deviceReported,
      current.backend == "driver", current.deviceState == "ready",
      let currentControlSessionID = current.controlSessionID,
      let currentServerGenerationID = current.serverGenerationID
    else { return [] }
    return validated.filter { request in
      guard let session = request.session else { return false }
      do {
        try session.requireCurrentRenderingSession()
        return session.controlSessionID == currentControlSessionID
          && session.serverGeneration == currentServerGenerationID
      } catch {
        return false
      }
    }.sorted {
      let lhs = $0.selection
      let rhs = $1.selection
      if lhs.adapterUUID != rhs.adapterUUID { return lhs.adapterUUID < rhs.adapterUUID }
      if lhs.route != rhs.route { return lhs.route.rawValue < rhs.route.rawValue }
      return lhs.presentationMode.rawValue < rhs.presentationMode.rawValue
    }
  }

  /// The future Vulkan admission service may register only a live, already
  /// verified device-bound request. Current control STATUS cannot satisfy it.
  func registerRenderingRequest(_ request: ExternalGPUExecutionRequest) throws {
    try request.validateBinding(
      profile: request.selection.profileID, gameID: request.selection.gameID)
    let current = snapshot
    guard current.state == .deviceReported,
      current.backend == "driver",
      current.deviceState == "ready",
      current.controlSessionID == request.session?.controlSessionID,
      current.serverGenerationID == request.session?.serverGeneration
    else {
      throw LauncherError.unavailable(loc("The active control session has no verified Vulkan device."))
    }
    guard let session = request.session, let snapshot = request.snapshot,
      snapshot.hasRealHardwareRenderingEvidence,
      let evidence = snapshot.evidence,
      evidence.scope == .realHardware,
      evidence.executionProofs.contains(where: { $0.route == request.selection.route }),
      evidence.presentationModes.contains(request.selection.presentationMode),
      let transport = snapshot.transport,
      let dataEndpoint = transport.vulkanDataEndpoint,
      transport.endpoint.kind == .unixDomainSocket,
      transport.endpoint.identifier == activeControlSocketPath(),
      session.endpoint == transport.endpoint,
      evidence.vulkanDataSession == session.vulkanDataChannel.identity,
      session.vulkanDataChannel.identity.endpoint == dataEndpoint,
      session.vulkanDataChannel.identity.controlSessionID == session.controlSessionID,
      session.vulkanDataChannel.identity.controlServerGeneration == session.serverGeneration,
      session.vulkanDataChannel.identity.streamIdentitySHA256 == transport.vulkanStream?.identitySHA256,
      transport.controlProtocolIdentifier == "RGPU1.0"
    else {
      throw LauncherError.unavailable(loc("The active session lacks a device-bound hardware rendering proof."))
    }
    guard request.selection.adapterUUID == snapshot.identity.deviceUUID else {
      throw LauncherError.invalid(loc("Rendering admission UUID does not match its selected adapter."))
    }
    let sessionID = session.id
    let observation = session.observeInvalidation { [weak self] _ in
      self?.queue.async { [weak self] in self?.forgetRenderingSession(sessionID) }
    }
    snapshotLock.lock()
    liveSessions[session.id] = WeakExternalGPUActiveSession(session)
    leaseObservations[session.id] = observation
    renderingRequests[Self.selectionKey(request.selection)] = request
    snapshotLock.unlock()
    do { try session.requireCurrentRenderingSession() }
    catch {
      forgetRenderingSession(session.id)
      throw error
    }
  }

  public func stop(completion: @escaping () -> Void = {}) {
    if backendLifecycleManaged {
      backendLifecycleWillStop(reason: loc("External GPU backend lifecycle stopped."))
    }
    queue.async { [self] in stopHelper(completion: completion) }
  }

  /// Starts the configured control client when there is no separate backend
  /// process owner. The default initializer continues to start it immediately.
  func start() {
    queue.async { [weak self] in
      guard let self, self.backendLifecycleAllowsConnection() else { return }
      self.startHelper()
    }
  }

  /// The backend coordinator authorizes one exact process generation before
  /// opening the control client. A stale generation can never reopen it.
  func backendLifecycleDidStart(generation: UInt64) {
    backendLifecycleLock.lock()
    guard backendLifecycleManaged,
      backendLifecycleGeneration.map({ generation > $0 }) ?? true
    else { backendLifecycleLock.unlock(); return }
    let generationChanged = backendLifecycleGeneration != nil
    backendLifecycleGeneration = generation
    backendLifecycleEndedGeneration = nil
    backendLifecycleAvailable = true
    backendSocketPath = nil
    expectedBackendServerGenerationID = nil
    backendLifecycleLock.unlock()
    if generationChanged {
      markLost(loc("External GPU backend generation changed."))
    }
    queue.async { [weak self] in
      guard let self, self.configuration != nil,
        self.backendLifecycleAllowsConnection(generation: generation)
      else { return }
      self.setSnapshot(Self.snapshot(state: .starting, diagnostic: nil))
      self.startHelper()
    }
  }

  /// Reserves a new supervisor generation and drains the previous control
  /// client before the new backend process is allowed to start.
  func backendLifecycleWillStart(generation: UInt64, completion: @escaping () -> Void) {
    backendLifecycleLock.lock()
    guard backendLifecycleManaged,
      backendLifecycleGeneration.map({ generation > $0 }) ?? true
    else { backendLifecycleLock.unlock(); completion(); return }
    let generationChanged = backendLifecycleGeneration != nil
    backendLifecycleGeneration = generation
    backendLifecycleEndedGeneration = nil
    backendLifecycleAvailable = false
    backendSocketPath = nil
    expectedBackendServerGenerationID = nil
    backendLifecycleLock.unlock()
    if generationChanged { markLost(loc("External GPU backend generation changed.")) }
    queue.async { [weak self] in
      guard let self else { completion(); return }
      self.stopHelper { [weak self] in
        guard let self else { completion(); return }
        if self.configuration != nil {
          self.setSnapshot(Self.snapshot(state: .starting, diagnostic: nil))
        }
        completion()
      }
    }
  }

  /// Publishes a nonce-validated supervisor endpoint. The control helper is
  /// launched only after the caller has accepted the real server handshake.
  func backendLifecycleDidStart(
    generation: UInt64, socketPath: String, serverGenerationID: UInt64
  ) throws {
    _ = try ExternalGPUControlEndpoint(unixSocketPath: socketPath)
    guard serverGenerationID != 0 else {
      throw LauncherError.invalid(loc("The backend handshake has an invalid server generation."))
    }
    backendLifecycleLock.lock()
    guard backendLifecycleManaged, backendLifecycleGeneration == generation,
      backendLifecycleEndedGeneration != generation, !backendLifecycleAvailable
    else {
      backendLifecycleLock.unlock()
      throw LauncherError.unavailable(loc("The supervisor generation is no longer current."))
    }
    backendSocketPath = socketPath
    expectedBackendServerGenerationID = serverGenerationID
    backendLifecycleAvailable = true
    backendLifecycleLock.unlock()
    queue.async { [weak self] in
      guard let self, self.configuration != nil,
        self.backendLifecycleAllowsConnection(generation: generation)
      else { return }
      self.setSnapshot(Self.snapshot(state: .starting, diagnostic: nil))
      self.startHelper()
    }
  }

  /// Rejects a malformed or unavailable backend manifest without starting the
  /// control client. This never creates an adapter or rendering admission.
  func backendLifecycleDidFail(_ reason: String) {
    backendLifecycleLock.lock()
    backendLifecycleAvailable = false
    backendLifecycleLock.unlock()
    let previous = snapshot
    setSnapshot(ExternalGPUControlSnapshot(
      state: .invalid, serverName: previous.serverName,
      controlSessionID: nil, serverGenerationID: nil, backend: nil,
      deviceState: nil, backendName: nil, provenance: nil, vendorID: nil,
      deviceID: nil, transportCapabilities: nil, gpuCapabilities: nil,
      diagnostic: reason))
    invalidateLiveSessions(reason: reason)
    queue.async { [weak self] in
      guard let self else { return }
      self.stopHelper { [weak self] in
        guard let self, !self.backendLifecycleAllowsConnection() else { return }
        let previous = self.snapshot
        self.setSnapshot(ExternalGPUControlSnapshot(
          state: .invalid, serverName: previous.serverName,
          controlSessionID: nil, serverGenerationID: nil, backend: nil,
          deviceState: nil, backendName: nil, provenance: nil, vendorID: nil,
          deviceID: nil, transportCapabilities: nil, gpuCapabilities: nil,
          diagnostic: reason))
      }
    }
  }

  /// Invalidates the live rendering/control generation synchronously, then
  /// closes the helper on its serial queue. Reconnect remains gated until a
  /// strictly current backend generation is announced.
  func backendLifecycleDidStop(generation: UInt64, reason: String) {
    backendLifecycleLock.lock()
    guard backendLifecycleManaged, backendLifecycleGeneration == generation,
      backendLifecycleEndedGeneration != generation
    else { backendLifecycleLock.unlock(); return }
    backendLifecycleAvailable = false
    backendLifecycleEndedGeneration = generation
    backendLifecycleLock.unlock()
    markLost(reason)
    queue.async { [weak self] in
      guard let self, !self.backendLifecycleAllowsConnection() else { return }
      self.stopHelper { [weak self] in
        guard let self, !self.backendLifecycleAllowsConnection() else { return }
        self.markLost(reason)
      }
    }
  }

  func backendLifecycleWillStop(reason: String) {
    backendLifecycleLock.lock()
    guard backendLifecycleManaged else { backendLifecycleLock.unlock(); return }
    backendLifecycleAvailable = false
    backendLifecycleEndedGeneration = backendLifecycleGeneration
    backendLifecycleLock.unlock()
    markLost(reason)
  }

  /// Reopens only the configured control client. It never starts or restarts
  /// the remote server, VM, or GPU driver.
  public func reconnect() {
    queue.async { [weak self] in
      guard let self, self.configuration != nil, self.process?.isRunning != true,
        self.backendLifecycleAllowsConnection()
      else { return }
      self.setSnapshot(Self.snapshot(state: .starting, diagnostic: nil))
      self.startHelper()
    }
  }

  private func startHelper() {
    guard backendLifecycleAllowsConnection(), let configuration, let helperURL else { return }
    guard process?.isRunning != true else { return }
    intentionalStop = false
    outputBuffer.removeAll(keepingCapacity: true)
    let process = Process()
    let callbackToken = helperCallbackGeneration.begin(
      for: process, backendGeneration: currentBackendLifecycleGeneration())
    helperCallbackToken = callbackToken
    let inputPipe = Pipe()
    let outputPipe = Pipe()
    process.executableURL = helperURL
    process.arguments = [
      "--socket", activeControlSocketPath() ?? configuration.socketPath,
      "--name", configuration.clientName,
      "--timeout-ms", "2000",
      "--poll-ms", "500",
    ]
    process.standardInput = inputPipe
    process.standardOutput = outputPipe
    process.standardError = FileHandle.nullDevice
    output = outputPipe.fileHandleForReading
    input = inputPipe.fileHandleForWriting
    output?.readabilityHandler = { [weak self] handle in
      let bytes = handle.availableData
      if bytes.isEmpty { handle.readabilityHandler = nil }
      self?.queue.async { [weak self] in
        guard let self, self.isCurrentHelper(callbackToken) else { return }
        if bytes.isEmpty { self.markLost(loc("Control helper closed its output stream.")) }
        else { self.consume(bytes, token: callbackToken) }
      }
    }
    process.terminationHandler = { [self] task in
      self.queue.async { [self] in
        if self.isCurrentHelperLaunch(callbackToken) {
          if self.intentionalStop || task.terminationStatus == 0 {
            if self.backendLifecycleAllowsConnection(generation: callbackToken.backendGeneration) {
              self.setSnapshot(Self.snapshot(state: .stopped, diagnostic: nil))
            }
            self.invalidateLiveSessions(reason: loc("External GPU control session stopped."))
          } else {
            self.markLost(loc("Control helper exited with status %1$@.", "\(task.terminationStatus)"))
          }
          self.output?.readabilityHandler = nil
          self.output = nil
          self.input = nil
          self.process = nil
          self.helperCallbackToken = nil
        }
        let completions = self.stopCompletions.removeValue(forKey: callbackToken.generation) ?? []
        completions.forEach { $0() }
        task.terminationHandler = nil
      }
    }
    do {
      try process.run()
      self.process = process
    } catch {
      output?.readabilityHandler = nil
      self.process = nil
      self.helperCallbackToken = nil
      setSnapshot(Self.snapshot(state: .lost, diagnostic: error.localizedDescription))
    }
  }

  private func isCurrentHelper(_ token: ExternalGPUHelperCallbackToken) -> Bool {
    isCurrentHelperLaunch(token)
      && backendLifecycleAllowsConnection(generation: token.backendGeneration)
  }

  private func isCurrentHelperLaunch(_ token: ExternalGPUHelperCallbackToken) -> Bool {
    guard helperCallbackGeneration.accepts(token), helperCallbackToken == token,
      let process
    else { return false }
    return ObjectIdentifier(process) == token.processIdentity
  }

  private func backendLifecycleAllowsConnection(generation: UInt64? = nil) -> Bool {
    backendLifecycleLock.lock(); defer { backendLifecycleLock.unlock() }
    guard backendLifecycleManaged else { return true }
    return backendLifecycleAvailable
      && (generation == nil || generation == backendLifecycleGeneration)
  }

  private func currentBackendLifecycleGeneration() -> UInt64? {
    backendLifecycleLock.lock(); defer { backendLifecycleLock.unlock() }
    return backendLifecycleManaged ? backendLifecycleGeneration : nil
  }

  private func activeControlSocketPath() -> String? {
    backendLifecycleLock.lock(); defer { backendLifecycleLock.unlock() }
    return backendSocketPath ?? configuration?.socketPath
  }

  private func stopHelper(completion: @escaping () -> Void = {}) {
    guard let process else {
      setSnapshot(Self.snapshot(state: .stopped, diagnostic: nil))
      invalidateLiveSessions(reason: loc("External GPU control service stopped."))
      completion()
      return
    }
    guard let callbackToken = helperCallbackToken, isCurrentHelperLaunch(callbackToken) else {
      process.terminate()
      DispatchQueue.global(qos: .utility).async {
        if process.isRunning { process.waitUntilExit() }
        completion()
      }
      return
    }
    intentionalStop = true
    stopCompletions[callbackToken.generation, default: []].append(completion)
    if process.isRunning { process.terminate() }
    else {
      output?.readabilityHandler = nil
      self.process = nil
      helperCallbackToken = nil
      input = nil
      output = nil
      setSnapshot(Self.snapshot(state: .stopped, diagnostic: nil))
      invalidateLiveSessions(reason: loc("External GPU control service stopped."))
      let completions = stopCompletions.removeValue(forKey: callbackToken.generation) ?? []
      completions.forEach { $0() }
    }
  }

  private func consume(_ bytes: Data, token: ExternalGPUHelperCallbackToken) {
    guard isCurrentHelper(token) else { return }
    outputBuffer.append(bytes)
    guard outputBuffer.count <= 64 * 1024 else {
      markLost(loc("Control helper exceeded the bounded JSON message size."))
      process?.terminate()
      return
    }
    while let newline = outputBuffer.firstIndex(of: 0x0a) {
      let line = Data(outputBuffer[..<newline])
      outputBuffer.removeSubrange(...newline)
      guard !line.isEmpty else { continue }
      do {
        let event = try JSONDecoder().decode(ExternalGPUControlHostEvent.self, from: line)
        guard isCurrentHelper(token) else { return }
        try consume(event)
      } catch {
        markLost(loc("Control helper emitted an invalid status message."))
        process?.terminate()
        return
      }
    }
  }

  private func consume(_ event: ExternalGPUControlHostEvent) throws {
    guard event.schema == 1, event.scope == "control_only" else {
      throw LauncherError.invalid(loc("Unsupported control helper event schema."))
    }
    switch event.event {
    case "connected", "status":
      guard event.protocolIdentifier == "RGPU1.0",
        let rawSession = event.sessionID, let controlSessionID = Self.parseHex(rawSession),
        let rawGeneration = event.serverGenerationID,
        let serverGenerationID = Self.parseHex(rawGeneration),
        let backend = event.backend, let deviceState = event.deviceState
      else {
        throw LauncherError.invalid(loc("Control event does not bind RGPU1.0 session and server generation."))
      }
      backendLifecycleLock.lock()
      let expectedServerGenerationID = expectedBackendServerGenerationID
      let lifecycleManaged = backendLifecycleManaged
      let lifecycleAvailable = backendLifecycleAvailable
      backendLifecycleLock.unlock()
      if lifecycleManaged {
        guard lifecycleAvailable,
          expectedServerGenerationID == nil || expectedServerGenerationID == serverGenerationID
        else {
          throw LauncherError.invalid(loc("RGPU status belongs to a stale supervisor or server generation."))
        }
      }
      let nextState: ExternalGPUControlRegistryState
      switch (backend, deviceState) {
      case (_, "lost"):
        nextState = .lost
      case ("none", "unavailable"):
        guard event.gpuCapabilities == 0 else {
          throw LauncherError.invalid(loc("The no-backend service advertised GPU capabilities."))
        }
        nextState = .transportReady
      case ("fixture", "fixture_only"):
        guard event.gpuCapabilities == 0, event.vendorID == 0xffff, event.deviceID == 0xffff else {
          throw LauncherError.invalid(loc("Fixture provenance does not match its synthetic identity."))
        }
        nextState = .fixtureOnly
      case ("driver", "ready"):
        nextState = .deviceReported
      default:
        throw LauncherError.invalid(loc("Unknown external GPU backend state."))
      }
      invalidateLeasesIfSessionChanged(
        controlSessionID: controlSessionID, serverGenerationID: serverGenerationID)
      let previous = snapshot
      if previous.state == .deviceReported
        && (nextState != .deviceReported || previous.backend != backend
          || previous.deviceState != deviceState || previous.vendorID != event.vendorID
          || previous.deviceID != event.deviceID)
      {
        invalidateLiveSessions(reason: loc("Remote GPU backend or device state changed."))
      }
      setSnapshot(ExternalGPUControlSnapshot(
        state: nextState, serverName: event.serverName ?? snapshot.serverName,
        controlSessionID: controlSessionID, serverGenerationID: serverGenerationID,
        backend: backend, deviceState: deviceState, backendName: event.backendName,
        provenance: event.provenance, vendorID: event.vendorID, deviceID: event.deviceID,
        transportCapabilities: event.transportCapabilities, gpuCapabilities: event.gpuCapabilities,
        diagnostic: event.provenance))
    case "pong", "closed", "command_error":
      return
    case "lost", "error":
      let detail = event.message ?? event.errorKind ?? loc("Control helper lost the service connection.")
      markLost(detail)
    default:
      throw LauncherError.invalid(loc("Unknown external GPU control event."))
    }
  }

  private func invalidateLeasesIfSessionChanged(
    controlSessionID: UInt64, serverGenerationID: UInt64
  ) {
    let current = snapshot
    guard let oldSession = current.controlSessionID, let oldGeneration = current.serverGenerationID,
      oldSession != controlSessionID || oldGeneration != serverGenerationID
    else { return }
    invalidateLiveSessions(reason: loc("Remote GPU server generation or control session changed."))
  }

  private func markLost(_ reason: String) {
    let previous = snapshot
    setSnapshot(ExternalGPUControlSnapshot(
      state: .lost, serverName: previous.serverName,
      controlSessionID: previous.controlSessionID, serverGenerationID: previous.serverGenerationID,
      backend: previous.backend, deviceState: previous.deviceState,
      backendName: previous.backendName, provenance: previous.provenance,
      vendorID: previous.vendorID, deviceID: previous.deviceID,
      transportCapabilities: previous.transportCapabilities,
      gpuCapabilities: previous.gpuCapabilities, diagnostic: reason))
    invalidateLiveSessions(reason: reason)
  }

  private func invalidateLiveSessions(reason: String) {
    snapshotLock.lock()
    let sessions = liveSessions.values.compactMap(\.value)
    let observations = Array(leaseObservations.values)
    liveSessions.removeAll()
    leaseObservations.removeAll()
    renderingRequests.removeAll()
    snapshotLock.unlock()
    observations.forEach { $0.cancel() }
    sessions.forEach { $0.invalidate(reason: reason) }
  }

  private func forgetRenderingSession(_ id: UUID) {
    snapshotLock.lock()
    liveSessions.removeValue(forKey: id)
    let observation = leaseObservations.removeValue(forKey: id)
    renderingRequests = renderingRequests.filter { $0.value.session?.id != id }
    snapshotLock.unlock()
    observation?.cancel()
  }

  private static func selectionKey(_ selection: ExternalGPUExecutionSelection) -> String {
    [
      selection.profileID.uuidString, selection.gameID, selection.adapterUUID,
      selection.route.rawValue, selection.presentationMode.rawValue,
    ].joined(separator: ":")
  }

  private func setSnapshot(_ value: ExternalGPUControlSnapshot) {
    snapshotLock.lock(); currentSnapshot = value; snapshotLock.unlock()
  }

  private static func snapshot(
    state: ExternalGPUControlRegistryState, diagnostic: String?
  ) -> ExternalGPUControlSnapshot {
    ExternalGPUControlSnapshot(
      state: state, serverName: nil, controlSessionID: nil,
      serverGenerationID: nil, backend: nil, deviceState: nil,
      backendName: nil, provenance: nil, vendorID: nil, deviceID: nil,
      transportCapabilities: nil, gpuCapabilities: nil, diagnostic: diagnostic)
  }

  private static func parseHex(_ text: String) -> UInt64? {
    let digits = text.hasPrefix("0x") ? String(text.dropFirst(2)) : text
    return UInt64(digits, radix: 16)
  }

  private static func validateHelperManifest(atPath path: String) throws -> URL {
    guard path.hasPrefix("/"), path != "/",
      URL(fileURLWithPath: path).standardizedFileURL.path == path
    else { throw LauncherError.invalid(loc("External GPU helper manifest path is invalid.")) }
    let manifestURL = URL(fileURLWithPath: path)
    let binDirectory = manifestURL.deletingLastPathComponent()
    let componentDirectory = binDirectory.deletingLastPathComponent()
    guard manifestURL.lastPathComponent == "component.json",
      binDirectory.lastPathComponent == "bin",
      validSHA256(componentDirectory.lastPathComponent)
    else { throw LauncherError.invalid(loc("External GPU helper component path is invalid.")) }
    try validateOwnedDirectoryChainAtPath(componentDirectory.path)
    try validateOwnedDirectoryChainAtPath(binDirectory.path)
    var manifestInfo = stat()
    guard lstat(path, &manifestInfo) == 0 else {
      throw LauncherError.invalid(loc("External GPU helper manifest is unavailable."))
    }
    try validatePrivateRegularFile(manifestInfo, maxSize: 65_536)
    let manifest = try JSONDecoder().decode(
      ExternalGPUControlHostManifest.self, from: Data(contentsOf: manifestURL, options: .mappedIfSafe))
    guard manifest.schemaVersion == 1,
      manifest.component == "ready-rgpu-control-host",
      manifest.componentDigest == componentDirectory.lastPathComponent,
      validSHA256(manifest.componentDigest),
      manifest.architecture == "arm64",
      manifest.protocolIdentifier == "RGPU1.0",
      manifest.scope == "control-only",
      manifest.hardwareClaims.physicalGPUProbed == false,
      manifest.hardwareClaims.deviceUUIDAvailable == false,
      manifest.hardwareClaims.rendererOrPresentationAvailable == false,
      manifest.binary.path == "ready-rgpu-control-host",
      manifest.binary.ownerUID == UInt32(getuid()),
      manifest.binary.mode.hasPrefix("0o"),
      let mode = Int(manifest.binary.mode.dropFirst(2), radix: 8),
      mode & 0o7000 == 0,
      mode & 0o022 == 0,
      Self.validSHA256(manifest.binary.sha256)
    else { throw LauncherError.invalid(loc("External GPU helper manifest is unsupported or unsafe.")) }
    let binary = manifestURL.deletingLastPathComponent().appendingPathComponent(manifest.binary.path)
    try validatePrivateRegularFileAtPath(binary.path, maxSize: Int.max, executable: true)
    var binaryInfo = stat()
    guard lstat(binary.path, &binaryInfo) == 0,
      Int(binaryInfo.st_mode & 0o777) == mode,
      binaryInfo.st_mode & 0o7000 == 0
    else { throw LauncherError.invalid(loc("External GPU control helper mode differs from its manifest.")) }
    let bytes = try Data(contentsOf: binary, options: .mappedIfSafe)
    let hash = SHA256.hash(data: bytes).map { String(format: "%02x", $0) }.joined()
    guard hash == manifest.binary.sha256.lowercased() else {
      throw LauncherError.invalid(loc("External GPU control helper hash does not match its component manifest."))
    }
    let architecture = try NativeBinaryProbe.inspect(binary)
    guard architecture == .arm64 || architecture == .universal else {
      throw LauncherError.invalid(loc("External GPU control helper is not an ARM64 macOS executable."))
    }
    return binary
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
    else { throw LauncherError.invalid(loc("External GPU helper files must be owned private regular files.")) }
  }

  private static func validateOwnedDirectoryChainAtPath(_ path: String) throws {
    guard path.hasPrefix("/"), URL(fileURLWithPath: path).standardizedFileURL.path == path else {
      throw LauncherError.invalid(loc("External GPU helper directory path is invalid."))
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
        info.st_mode & 0o002 == 0,
        (info.st_mode & 0o020 == 0 || info.st_uid == 0),
        !ownedComponent || (info.st_uid == getuid() && info.st_mode & 0o022 == 0)
      else { throw LauncherError.invalid(loc("External GPU helper directory chain is writable or unsafe.")) }
    }
  }

  fileprivate static func validatePrivateRegularFile(_ info: stat, maxSize: Int) throws {
    guard info.st_mode & mode_t(S_IFMT) == mode_t(S_IFREG),
      info.st_uid == getuid(), info.st_mode & 0o077 == 0,
      info.st_size > 0, info.st_size <= Int64(maxSize)
    else { throw LauncherError.invalid(loc("Service configuration must be a private regular file.")) }
  }
}
