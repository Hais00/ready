// SPDX-License-Identifier: GPL-3.0-only
import Darwin
import CryptoKit
import Foundation
import LauncherCore
#if READY_EPIC_NATIVE_AVAILABLE
import ReadyEpicKit
#endif

/// Private JSONL IPC. A request remains active through process cleanup and callback delivery.
final class StoreClient {
  struct CredentialAccess {
    var load: (UUID, Store) -> Data?
    var save: (Data, UUID, Store) throws -> Void
    var remove: (UUID, Store) -> Void = { _, _ in }
    static func persistent(stateRoot: URL? = nil, preferences: UserDefaults = .standard) -> Self {
      Self(
        load: { CredentialVault.load(profile:$0,store:$1,stateRoot:stateRoot,preferences:preferences) },
        save: { try CredentialVault.save($0,profile:$1,store:$2,stateRoot:stateRoot,preferences:preferences) },
        remove: { CredentialVault.remove(profile:$0,store:$1,stateRoot:stateRoot,preferences:preferences) })
    }
    // Compatibility for callers compiled against the former factory name.
    static func keychain(stateRoot: URL? = nil, preferences: UserDefaults = .standard) -> Self {
      persistent(stateRoot:stateRoot,preferences:preferences)
    }
  }
  private final class RequestState {
    let id: UUID
    let callback: ([String: Any]) -> Void
    let store: Store
    let profile: UUID
    let accountEpoch: UUID
    let usesNativeEpic: Bool
    var expectedEpicAccount: String?
    var credentialFingerprint: Data?
    var cancelled = false
    var terminationRequested = false
    var process: Process?
    init(id: UUID, store: Store, profile: UUID, accountEpoch: UUID, usesNativeEpic: Bool, expectedEpicAccount: String?,
      callback: @escaping ([String: Any]) -> Void) {
      self.id = id
      self.callback = callback
      self.store = store
      self.profile = profile
      self.accountEpoch = accountEpoch
      self.usesNativeEpic = usesNativeEpic
      self.expectedEpicAccount = expectedEpicAccount
    }
  }
  private enum Failure: Error {
    case request, launch, pipe, response, incomplete, exited, tools, toolsUnavailable
    var message: String {
      switch self {
      case .request: return loc("Richiesta dello store non valida.")
      case .launch: return loc("Impossibile avviare il servizio dello store.")
      case .pipe: return loc("Comunicazione con lo store interrotta.")
      case .response: return loc("Risposta dello store non valida o troppo grande.")
      case .incomplete: return loc("Il servizio dello store è terminato senza una risposta conclusiva.")
      case .exited: return loc("Il servizio dello store è terminato con un errore.")
      case .tools: return loc("La selezione dei componenti dello store non è valida.")
      case .toolsUnavailable: return loc("I componenti dello store non sono raggiungibili. Se si trovano su un disco esterno, collegalo e riprova.")
      }
    }
  }

  let project: URL
  let runtimeRoot: URL
  private let stateRoot: URL?
  private let credentials: CredentialAccess
  private let workerQueue: DispatchQueue
  private let epicRefreshLock = NSLock()
  private var requests = [UUID: RequestState]()
  private var pendingRequests = Set<UUID>()
  private var steamEpochs = [UUID: UUID]()
  private var epicEpochs = [UUID: UUID]()
  private var steamFingerprints = [UUID: Data]()
  private var steamRevisions = [UUID: UUID]()
  private var steamRejectedFingerprints = [UUID: Data]()
  // Keep the callback barrier separate from state. Delivery can enter the
  // private vault synchronously while another vault operation inspects state.
  private let lock = NSRecursiveLock()
  private let callbackBarrier = NSRecursiveLock()
  var hasActiveRequests: Bool { withLock { !pendingRequests.isEmpty } }
  var hasActiveEpicRequests: Bool { withLock { requests.values.contains { $0.store == .epic && !$0.cancelled } } }


  private func steamStatus(_ data: Data?, profile: UUID) -> CredentialVault.SteamStatus {
    if let data, steamRejectedFingerprints[profile] == Data(SHA256.hash(data: data)) { return .expired }
    return CredentialVault.steamStatus(data)
  }
  static func isSteamAuthenticationRejection(_ value: [String: Any]) -> Bool {
    let code = value["code"] as? String ?? ""
    return ["authentication_required", "auth_required"].contains(code)
      || (code == "steam_login_failed" && ["Expired", "Revoked", "InvalidPassword", "AccessDenied",
        "AccountDisabled", "AccountLogonDenied", "AccountLockedDown", "AccountLoginDeniedNeedTwoFactor"]
        .contains(value["steamResult"] as? String ?? ""))
  }
  /// Fresh private credential inspection. Never performs Keychain I/O or waits
  /// on the vault while holding the StoreClient lock on Main.
  func inspectSteamCredential(profile: UUID, completion: @escaping (CredentialVault.SteamStatus, UUID?) -> Void) {
    let epoch = withLock { () -> UUID in
      if steamEpochs[profile] == nil { steamEpochs[profile] = UUID() };return steamEpochs[profile]!
    }
    CredentialVault.perform({ [credentials] in credentials.load(profile, .steam) }) { [weak self] data in
      guard let self else { return }
      let value: (CredentialVault.SteamStatus, UUID?) = self.withLock {
        guard self.steamEpochs[profile] == epoch else { return (.missing, nil) }
        let status = self.steamStatus(data, profile: profile)
        guard status == .available, let data else { return (status, nil) }
        let fingerprint = Data(SHA256.hash(data: data))
        if self.steamFingerprints[profile] != fingerprint {
          self.steamFingerprints[profile] = fingerprint; self.steamRevisions[profile] = UUID()
        }
        return (status, self.steamRevisions[profile])
      }
      completion(value.0, value.1)
    }
  }

  init(
    project: URL, stateRoot: URL? = nil, runtimeRoot: URL? = nil, credentialAccess: CredentialAccess? = nil,
    workerQueue: DispatchQueue = .global(qos: .userInitiated)
  ) {
    self.project = project
    self.runtimeRoot = runtimeRoot ?? project.appendingPathComponent("Runtime")
    self.stateRoot = stateRoot
    self.credentials = credentialAccess ?? .persistent(stateRoot: stateRoot)
    self.workerQueue = workerQueue
  }
  private func withLock<T>(_ body: () throws -> T) rethrows -> T {
    lock.lock()
    defer { lock.unlock() }
    return try body()
  }
  private func withCallbackBarrier<T>(_ body: () -> T) -> T {
    callbackBarrier.lock()
    defer { callbackBarrier.unlock() }
    return body()
  }
  @discardableResult
  func request(
    operation: String, store: Store, profile: UUID, options: [String: Any] = [:],
    event: @escaping ([String: Any]) -> Void
  ) -> UUID {
    let id = UUID()
    let epicCloud = store == .epic && ["epic_cloud_check", "epic_cloud_apply"].contains(operation)
    let nativeEpic = store == .epic
    let state = withLock {
      let epoch: UUID
      if store == .epic {
        epoch = epicEpochs[profile] ?? UUID()
        epicEpochs[profile] = epoch
      } else {
        epoch = steamEpochs[profile] ?? UUID()
        steamEpochs[profile] = epoch
      }
      let state = RequestState(id: id, store: store, profile: profile, accountEpoch: epoch, usesNativeEpic: nativeEpic,
        expectedEpicAccount: epicCloud ? options["account"] as? String : nil, callback: event)
      requests[id] = state
      pendingRequests.insert(id)
      return state
    }
    workerQueue.async { [self] in
      let result = nativeEpic
        ? requestNativeEpic(state, operation: operation, options: options)
        : perform(state, operation: operation, store: store, profile: profile, options: options)
      if store == .epic, ProcessInfo.processInfo.environment["READY_EPIC_VERIFY"] == "1" {
        // Only fixed operation names and booleans. Never log the payload,
        // credential, social identifiers, launch arguments or signed URLs.
        switch operation {
        case "epic_verify_session", "epic_import_windows", "launch_info", "epic_content_versions",
             "social_snapshot", "friends", "epic_cloud_check", "achievements":
          let success = result["type"] as? String == "result"
          let line = "READY_EPIC_ROUTE operation=\(operation) native=\(nativeEpic ? 1 : 0) success=\(success ? 1 : 0)\n"
          FileHandle.standardError.write(Data(line.utf8))
        default: break
        }
      }
      finish(state, store: store, profile: profile, terminal: result)
    }
    return id
  }

  private func isCurrent(_ state: RequestState) -> Bool {
    guard !state.cancelled else { return false }
    switch state.store {
    case .steam: return steamEpochs[state.profile] == state.accountEpoch
    case .epic: return epicEpochs[state.profile] == state.accountEpoch
    default: return true
    }
  }

  private func deliver(_ value: [String: Any], state: RequestState) {
    var safe = value
    safe.removeValue(forKey: "credentials")
    DispatchQueue.main.async { [self] in
      withCallbackBarrier {
        guard withLock({ isCurrent(state) }) else { return }
        state.callback(safe)
      }
    }
  }
  private func finish(
    _ state: RequestState, store: Store, profile: UUID,
    terminal: [String: Any]
  ) {
    CredentialVault.perform({ [self] () -> [String:Any] in
      var value = terminal
      func active() -> Bool { withLock { isCurrent(state) } }
      guard active() else { return value }
      if store == .steam, let fingerprint = withLock({ state.credentialFingerprint }) {
        let current = credentials.load(profile, .steam).map { Data(SHA256.hash(data:$0)) }
        if current != fingerprint { value = ["type":"error", "code":"credentials_changed", "message":loc("L’account Steam è cambiato durante la richiesta.")] }
      }
      if let account = withLock({ state.expectedEpicAccount }) {
        guard let current = credentials.load(profile, .epic),
          let json = (try? JSONSerialization.jsonObject(with: current)) as? [String: Any],
          (json["account_id"] as? String ?? json["accountId"] as? String) == account else {
          return state.usesNativeEpic ? Self.epicCredentialsChanged : ["type": "error", "code": "cloud_account_changed"]
        }
        if Data(SHA256.hash(data: current)) != withLock({ state.credentialFingerprint }),
          !state.usesNativeEpic || value["credentials"] != nil {
          value.removeValue(forKey: "credentials")
        }
      }
      if value["type"] as? String == "result", let refreshed = value["credentials"] as? [String:Any], !refreshed.isEmpty {
        do {
          let previous = credentials.load(profile, store)
          let bytes = try JSONSerialization.data(withJSONObject:refreshed)
          guard active() else { return value }
          try credentials.save(bytes, profile, store)
          if !active() {
            // A cancellation arriving during a blocked Keychain write cannot
            // leave its late credential behind. Restore only our own bytes.
            if credentials.load(profile,store) == bytes {
              if let previous { try credentials.save(previous,profile,store) }
              else { credentials.remove(profile,store) }
            }
          } else if store == .steam { _ = withLock { steamRejectedFingerprints.removeValue(forKey:profile) } }
        } catch { value = ["type":"error", "message":loc("Impossibile salvare l’accesso nell’archivio account.")] }
      }
      return value
    }) { [self] value in
      withCallbackBarrier {
        defer { withLock { requests.removeValue(forKey: state.id); pendingRequests.remove(state.id) } }
        let current = withLock {
          guard isCurrent(state) else { return false }
          if store == .steam, let fingerprint = state.credentialFingerprint, value["type"] as? String == "error",
            Self.isSteamAuthenticationRejection(value) {
            steamRejectedFingerprints[profile] = fingerprint
          }
          return true
        }
        guard current else { return }
        var safe=value;safe.removeValue(forKey:"credentials");state.callback(safe)
      }
    }
  }
  private func terminate(_ state: RequestState) {
    withLock {
      guard !state.terminationRequested, let process = state.process, process.isRunning else {
        return
      }
      state.terminationRequested = true
      // Signal only this still-running supervisor. It reserves the child PGID,
      // terminates descendants, and exits only after their descriptors close.
      process.terminate()
    }
  }
  private func perform(
    _ state: RequestState, operation: String, store: Store, profile: UUID, options: [String: Any],
    credentialOverride: Data? = nil
  ) -> [String: Any] {
    // Only the other stores may launch the external store adapter.
    guard store == .gog || store == .amazon else {
      return ["type":"error","code":"unsupported_operation","message":Failure.response.message]
    }
    let input = Pipe()
    let output = Pipe()
    let task = Process()
    var launched = false
    var terminal: [String: Any]?
    defer {
      if launched {
        if task.isRunning { terminate(state) }
        task.waitUntilExit()
      }
      for handle in [input.fileHandleForReading, input.fileHandleForWriting,
        output.fileHandleForReading, output.fileHandleForWriting]
      { try? handle.close() }
      withLock { state.process = nil }
    }
    guard withLock({ isCurrent(state) }) else { return [:] }
    do {
      let credentialData = credentialOverride ?? CredentialVault.serialized { credentials.load(profile, store) }
      let account = credentialData.flatMap {
        try? JSONSerialization.jsonObject(with: $0)
      } as? [String: Any] ?? [:]
      let request: [String: Any] = [
        "operation": operation, "store": store.rawValue, "profileID": profile.uuidString,
        "credentials": account, "options": options,
      ]
      guard JSONSerialization.isValidJSONObject(request) else { throw Failure.request }
      var bytes: Data
      do { bytes = try JSONSerialization.data(withJSONObject: request) }
      catch { throw Failure.request }
      bytes.append(0x0a)
      task.standardInput = input
      task.standardOutput = output
      task.standardError = FileHandle.nullDevice
      task.currentDirectoryURL = project
      var environment = ProcessInfo.processInfo.environment
      do {
        let tools = try StoreToolsLocation.resolve(stateRoot: stateRoot, runtimeRoot: runtimeRoot, environment: environment)
        let command = try StoreToolsLocation.supervisorCommand(tools: tools, project: project)
        task.executableURL = URL(fileURLWithPath: command[0])
        task.arguments = Array(command.dropFirst())
        if command[0] != "/usr/bin/env" {
          environment = environment.filter { !$0.key.hasPrefix("PYTHON") && !$0.key.hasPrefix("DOTNET_") }
          environment["PYTHONNOUSERSITE"] = "1"
        }
        environment["READY_STORE_TOOLS_ROOT"] = tools.path
      } catch StoreToolsLocation.Failure.unavailableDirectory {
        throw Failure.toolsUnavailable
      } catch { throw Failure.tools }
      environment["READY_RUNTIME_ROOT"] = runtimeRoot.path
      environment["PYTHONDONTWRITEBYTECODE"] = "1"
      if let stateRoot { environment["READY_DATA_ROOT"] = stateRoot.path }
      task.environment = environment
      // Prevent a closed request pipe from delivering process-wide SIGPIPE.
      guard fcntl(input.fileHandleForWriting.fileDescriptor, F_SETNOSIGPIPE, 1) != -1 else {
        throw Failure.pipe
      }
      let started = try withLock { () throws -> Bool in
        guard isCurrent(state) else { return false }
        state.process = task
        do { try task.run() } catch { throw Failure.launch }
        return true
      }
      guard started else { return [:] }
      launched = true
      try? input.fileHandleForReading.close()
      try? output.fileHandleForWriting.close()
      do {
        try input.fileHandleForWriting.write(contentsOf: bytes)
        try input.fileHandleForWriting.close()
      } catch { throw Failure.pipe }
      var pending = Data()
      func consume(_ line: Data) throws {
        guard !withLock({ state.cancelled }) else { return }
        guard let value = (try? JSONSerialization.jsonObject(with: line)) as? [String: Any],
          let type = value["type"] as? String
        else { return }
        guard terminal == nil else { throw Failure.response }
        if ["result", "auth_url", "error"].contains(type) { terminal = value }
        else if ["progress", "qr"].contains(type) { deliver(value, state: state) }
      }
      var storage=[UInt8](repeating:0,count:4096)
      while true {
        let count=Darwin.read(output.fileHandleForReading.fileDescriptor,&storage,storage.count)
        if count<0&&errno==EINTR{continue}
        if count<0{throw Failure.pipe}
        if count==0{break}
        pending.append(contentsOf:storage.prefix(count))
        guard pending.count < 32_000_000 else { throw Failure.response }
        while let newline = pending.firstIndex(of: 0x0a) {
          try consume(Data(pending[..<newline]))
          pending.removeSubrange(...newline)
        }
      }
      if !pending.isEmpty { try consume(pending) }
      task.waitUntilExit()
      if terminal?["type"] as? String != "error",
        task.terminationReason != .exit || task.terminationStatus != 0
      { terminal = nil; throw Failure.exited }
      guard let terminal else { throw Failure.incomplete }
      return terminal
    } catch {
      return ["type": "error", "message": (error as? Failure ?? .pipe).message]
    }
  }

  private static var epicCredentialsChanged: [String: Any] {
    ["type": "error", "code": "credentials_changed", "message": loc("L’accesso Epic Games è cambiato durante la richiesta.")]
  }

  private func requestNativeEpic(
    _ state: RequestState, operation: String, options: [String: Any]
  ) -> [String: Any] {
    func error(_ code: String, _ message: String) -> [String: Any] {
      ["type": "error", "code": code, "message": message]
    }
    #if READY_EPIC_NATIVE_AVAILABLE
    guard withLock({ isCurrent(state) }) else { return [:] }
    let unavailableSocial = ["chat_send", "chat_history", "set_presence", "set_persona_name", "social_privacy", "invite_to_game"]
    guard !unavailableSocial.contains(operation) else {
      return error("unsupported_operation", loc("Questa funzione social di Epic Games non è disponibile in Ready."))
    }
    let stateDirectory = (stateRoot ?? LauncherPaths().root).standardizedFileURL.resolvingSymlinksInPath()
    var nativeOptions = options
    nativeOptions["profileID"] = state.profile.uuidString.lowercased()
    nativeOptions["stateRoot"] = stateDirectory.path
    nativeOptions["dataRoot"] = stateDirectory.path
    do {
      let client = try ReadyEpicClient()
      let oauthConfiguration = ReadyEpicOAuthVault.load()
      let cancelled: @Sendable () -> Bool = { [self] in withLock { !isCurrent(state) } }
      if ["epic_auth_begin", "epic_auth_poll", "epic_auth_complete", "authenticate"].contains(operation) {
        return try performNativeEpic(client, operation: operation, credentials: nil, options: nativeOptions,
          configuration: oauthConfiguration, cancelled: cancelled)
      }
      let downloadOperation = ReadyEpicDownloadRuntime.operations.contains(operation)
      let offlineOperation = ["download_list", "download_status", "download_control", "download_resolve_launch"].contains(operation)
      if downloadOperation && offlineOperation {
        return try performNativeEpicDownload(client, state: state, operation: operation, dataRoot: stateDirectory,
          credentials: nil, options: nativeOptions, cancelled: cancelled)
      }
      let account = try nativeEpicCredentials(state, client: client, options: nativeOptions,
        configuration: oauthConfiguration, cancelled: cancelled, forceRefresh: operation == "refresh")
      if operation == "refresh" { return ["type": "result", "serverAcknowledged": true] }
      withLock {
        state.expectedEpicAccount = account.id
        state.credentialFingerprint = Data(SHA256.hash(data: account.data))
      }
      if operation == "launch_info" {
        nativeOptions = try ReadyEpicLaunchPreflight.options(nativeOptions, stateRoot: stateDirectory,
          profile: state.profile, account: account.id)
      }
      guard !cancelled(), CredentialVault.serialized({ credentials.load(state.profile, .epic) }) == account.data else {
        return Self.epicCredentialsChanged
      }
      if downloadOperation {
        return try performNativeEpicDownload(client, state: state, operation: operation, dataRoot: stateDirectory,
          credentials: account.data, options: nativeOptions, cancelled: cancelled)
      }
      return try performNativeEpic(client, operation: operation, credentials: account.data, options: nativeOptions,
        configuration: nil, cancelled: cancelled)
    } catch let failure as NativeEpicFailure {
      return error(failure.code, failure.message)
    } catch let failure as ReadyEpicDownloadRuntime.Failure {
      return error(failure.code, locError(failure))
    } catch let failure as ReadyEpicError {
      return error(failure.code, Self.nativeEpicMessage(code: failure.code))
    } catch let failure as LauncherError {
      return error("invalid_launch_metadata", locError(failure))
    } catch {
      return ["type": "error", "message": Failure.response.message]
    }
    #else
    return error("unsupported_operation", loc("ReadyEpic non è incluso in questa build."))
    #endif
  }

  #if READY_EPIC_NATIVE_AVAILABLE
  private struct NativeEpicFailure: Error {
    let code: String
    let message: String
  }

  private static func nativeEpicMessage(code: String) -> String {
    switch code {
    case "authentication_required": return loc("Accedi con il tuo account Epic Games.")
    case "account_changed", "credentials_changed", "cloud_account_changed": return loc("L’accesso Epic Games è cambiato durante la richiesta.")
    case "authorization_pending": return loc("Attendo la conferma sul dispositivo.")
    case "auth_expired", "device_code_expired": return loc("Il codice Epic Games è scaduto. Premi Riconnetti per generarne un altro.")
    case "rate_limited": return loc("Epic Games ha limitato le richieste. Riprova tra poco.")
    case "permission_denied": return loc("Epic Games ha rifiutato l’operazione per questo account.")
    case "unsupported_operation": return loc("Questa operazione non è disponibile con ReadyEpic C++.")
    case "oauth_configuration_required", "oauth_unavailable": return loc("L’accesso nativo Epic Games non è disponibile in questa installazione.")
    case "network_error": return loc("Il servizio Epic Games non ha risposto.")
    case "cancelled": return loc("Richiesta annullata.")
    case "invalid_request": return loc("La richiesta a Epic Games non è valida.")
    default: return loc("Epic Games non ha completato la richiesta.")
    }
  }

  private func performNativeEpic(_ client: ReadyEpicClient, operation: String, credentials: Data?,
    options: [String: Any], configuration: Data?, cancelled: @escaping @Sendable () -> Bool,
    progress: (@Sendable (UInt64, UInt64, UInt64) -> Void)? = nil
  ) throws -> [String: Any] {
    let bytes = try JSONSerialization.data(withJSONObject: options)
    let result = try client.request(operation, credentials: credentials, options: bytes,
      oauthConfiguration: configuration, cancelled: cancelled, progress: progress)
    guard let value = try JSONSerialization.jsonObject(with: result) as? [String: Any],
      value["type"] as? String == "result" else { throw Failure.response }
    return value
  }

  private func performNativeEpicDownload(_ client: ReadyEpicClient, state: RequestState, operation: String,
    dataRoot: URL, credentials: Data?, options: [String: Any], cancelled: @escaping @Sendable () -> Bool
  ) throws -> [String: Any] {
    try ReadyEpicDownloadRuntime.request(operation: operation, dataRoot: dataRoot, profile: state.profile,
      credentials: credentials, options: options, canceled: cancelled,
      requestNative: { [self] command, arguments, emitProgress, jobCancelled in
        var nativeOptions = arguments
        nativeOptions["dataRoot"] = dataRoot.path
        nativeOptions["profileID"] = state.profile.uuidString.lowercased()
        let progress: (@Sendable (UInt64, UInt64, UInt64) -> Void)? = emitProgress.map { emit in
          { @Sendable written, total, network in
            // UINT64_MAX: READY_EPIC_PROGRESS_VERIFYING, installed files checked before an update.
            if network == UInt64.max { emit(["verifyCompleted": written, "verifyTotal": total]); return }
            // UINT64_MAX - 1: READY_EPIC_PROGRESS_PLANNED_TRANSFER, the bytes the install will really download.
            if network == UInt64.max - 1 { emit(["downloadTotal": total]); return }
            emit(["bytesCompleted": written, "bytesTotal": total, "networkBytesReceived": network])
          }
        }
        return try performNativeEpic(client, operation: command, credentials: credentials, options: nativeOptions,
          configuration: nil, cancelled: { cancelled() || jobCancelled?() == true }, progress: progress)
      }, emit: { [self] event in deliver(event, state: state) })
  }

  private func nativeEpicCredentials(_ state: RequestState, client: ReadyEpicClient, options: [String: Any],
    configuration: Data?, cancelled: @escaping @Sendable () -> Bool, forceRefresh: Bool
  ) throws -> (data: Data, id: String) {
    // Avoid racing one-time refresh tokens between native operations. The existing
    // private credentials queue still handles final compare-and-replace with the classic bridge.
    epicRefreshLock.lock()
    defer { epicRefreshLock.unlock() }
    guard !cancelled() else { throw NativeEpicFailure(code: "cancelled", message: loc("Richiesta annullata.")) }
    guard let stored = CredentialVault.serialized({ credentials.load(state.profile, .epic) }),
      let document = (try? JSONSerialization.jsonObject(with: stored)) as? [String: Any],
      let account = epicAccount(in: document), !account.isEmpty else {
      throw NativeEpicFailure(code: "authentication_required", message: Self.nativeEpicMessage(code: "authentication_required"))
    }
    let expected = options["expectedAccount"] as? String ?? options["account"] as? String
    if let expected, expected != account {
      throw NativeEpicFailure(code: "account_changed", message: Self.nativeEpicMessage(code: "account_changed"))
    }
    let expiry = document["expires_at_epoch"] as? Double ?? .infinity
    guard forceRefresh || expiry <= Date().timeIntervalSince1970 + 60 else { return (stored, account) }
    guard let token = document["refresh_token"] as? String, !token.isEmpty else {
      throw NativeEpicFailure(code: "authentication_required", message: Self.nativeEpicMessage(code: "authentication_required"))
    }
    let refreshed = try performNativeEpic(client, operation:"refresh", credentials:stored, options:options,
      configuration:configuration, cancelled:cancelled)
    guard let document = refreshed["credentials"] as? [String: Any], epicAccount(in: document) == account,
      let updated = try? JSONSerialization.data(withJSONObject: document) else {
      throw NativeEpicFailure(code: "credentials_changed", message: Self.nativeEpicMessage(code: "credentials_changed"))
    }
    let saved = try CredentialVault.serialized {
      guard credentials.load(state.profile, .epic) == stored, !cancelled() else { return false }
      try credentials.save(updated, state.profile, .epic)
      guard !cancelled() else {
        if credentials.load(state.profile, .epic) == updated { try credentials.save(stored, state.profile, .epic) }
        return false
      }
      return true
    }
    guard saved else {
      throw NativeEpicFailure(code: "credentials_changed", message: Self.nativeEpicMessage(code: "credentials_changed"))
    }
    return (updated, account)
  }
  #endif

  private func epicAccount(in document: [String: Any]) -> String? {
    document["account_id"] as? String ?? document["accountId"] as? String
  }

  func cancel(_ id: UUID) {
    withCallbackBarrier {
      withLock {
        guard let state = requests[id] else { return }
        state.cancelled = true
        terminate(state)
      }
    }
  }
  func cancelAll() {
    withCallbackBarrier {
      withLock {
        for state in requests.values {
          state.cancelled = true
          terminate(state)
        }
      }
    }
  }
  func invalidateEpicAccount(profile: UUID, removeStored: Bool = false) {
    withCallbackBarrier {
      withLock {
        epicEpochs[profile] = UUID()
        for state in requests.values where state.store == .epic && state.profile == profile {
          state.cancelled = true
          terminate(state)
        }
      }
    }
    if removeStored {
      CredentialVault.perform({ [credentials] in credentials.remove(profile, .epic) }) { _ in }
    }
  }
  /// Account switches/logout invalidate queued callbacks and credential saves,
  /// including auth results which have already left the worker process.
  func invalidateSteamAccount(profile: UUID, removeStored: Bool = false) {
    withCallbackBarrier {
      withLock {
        steamEpochs[profile] = UUID()
        steamFingerprints.removeValue(forKey: profile)
        steamRevisions.removeValue(forKey: profile)
        for state in requests.values where state.store == .steam && state.profile == profile {
          state.cancelled = true
          terminate(state)
        }
        if removeStored { steamRejectedFingerprints.removeValue(forKey: profile) }
      }
    }
    if removeStored { CredentialVault.perform({ [credentials] in credentials.remove(profile, .steam) }) { _ in } }
  }
}
