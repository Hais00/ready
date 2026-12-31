// SPDX-License-Identifier: GPL-3.0-only
import CoreFoundation
import Foundation
import LauncherCore

#if READY_STEAM_NATIVE_AVAILABLE
import ReadySteamKit
#endif

enum SteamCloudRequestIdentity {
  static func expectedAccount(_ requested: Any?, currentAccount: String, requestEpoch: UUID, currentEpoch: UUID) -> UInt64? {
    guard requestEpoch == currentEpoch, let identifier = requested as? String, identifier == currentAccount,
      let account = UInt64(identifier), account > 0 else { return nil }
    return account
  }
}

private final class NativeSteamCredentialBaseline {
  private let lock = NSLock()
  private var initialized = false
  private var value: Data?

  func initialize(_ data: Data?) {
    lock.lock()
    defer { lock.unlock() }
    if !initialized {
      initialized = true
      value = data
    }
  }

  func load() -> Data? {
    lock.lock()
    defer { lock.unlock() }
    return value
  }

  func replace(_ data: Data?) {
    lock.lock()
    value = data
    initialized = true
    lock.unlock()
  }
}

private final class NativeSteamCredentialWritePermit {
  private let lock = NSLock()
  private var value = true

  var active: Bool {
    lock.lock()
    defer { lock.unlock() }
    return value
  }

  func cancel() {
    lock.lock()
    value = false
    lock.unlock()
  }
}

#if READY_STEAM_NATIVE_AVAILABLE

@MainActor
private enum ReadySteamSharedRuntime {
  private static var runtimes = [String: ReadySteamRuntime]()

  static func runtime(dataRoot: URL) throws -> ReadySteamRuntime {
    let key = dataRoot.resolvingSymlinksInPath().path
    if let existing = runtimes[key], existing.isActive {
      return existing
    }
    let created = try ReadySteamRuntime(
      configuration: RuntimeConfiguration(
        dataRootPath: key,
        deviceFriendlyName: "Ready for macOS",
        transportMode: .direct,
        logLevel: .warn
      )
    )
    runtimes[key] = created
    return created
  }
}

/// Native C++20 ReadySteam session bridge conforming to `ReadySteamSessionHandling`
/// and `ReadyStoreSession` with zero Python or .NET process invocation.
@MainActor
final class ReadySteamClientSession: ReadySteamSessionHandling {
  typealias Event = ([String: Any]) -> Void

  // Events may outlive a cancelled QR poll. Only deliver progress to
  // the request which actually owns the native challenge.
  private final class AuthAttempt: @unchecked Sendable {
    private let lock = NSLock()
    private var nativeID: UInt64?
    func bind(_ id: UInt64) { lock.withLock { nativeID = id } }
    func matches(_ id: UInt64) -> Bool { lock.withLock { nativeID == id } }
  }

  private struct PendingRequest {
    let authentication: AuthAttempt?
    let operation: String
    let task: Task<Void, Never>
    let callback: Event
  }

  var store: Store { .steam }
  let profile: UUID
  private(set) var generation = UUID()
  private(set) var state = SteamClientState()
  var onChange: ((SteamClientState) -> Void)?
  var onAuthentication: Event?
  var onSocialEvent: Event?
  var onSocialDiagnostic: Event?

  private let stateRoot: URL
  private let credentialAccess: StoreClient.CredentialAccess
  private var nativeSession: ReadySteamKit.ReadySteamClientSession?
  private var eventTask: Task<Void, Never>?
  private var pending = [String: PendingRequest]()
  private var manualStop = true
  private var automaticRestartSuppressed = false
  private var credentialAtStart: Data?
  private var credentialBaseline = NativeSteamCredentialBaseline()
  private var credentialWrites = [String: NativeSteamCredentialWritePermit]()
  private var credentialWriteWaiters = [CheckedContinuation<Void, Never>]()
  private var credentialMintSequence: UInt64 = 0
  private var credentialSnapshot: Data?
  private var credentialSnapshotValid = false
  private var credentialReadID = UUID()
  private var authenticationID: String?
  private var endingAuthentication: Task<Void,Never>?
  private var rosterSyncDeadline: Date?
  private var pendingNotifyWorkItem: DispatchWorkItem?
  private var lastNativeEventEpoch: UInt64 = 0
  private static let accountBoundOperations: Set<String> = [
    "library", "friends", "set_presence", "set_persona_name", "add_friend", "remove_friend", "block_friend", "unblock_friend",
    "accept_friend_request", "decline_friend_request", "friend_action", "social_snapshot", "social_privacy",
    "social_presence", "chat_history", "chat_send", "rich_presence", "game_join_state", "invite_to_game", "prepare_join",
    "dismiss_invite", "achievements", "cloud_list", "cloud_download", "cloud_upload",
  ]

  init(
    profile: UUID,
    stateRoot: URL,
    credentialAccess: StoreClient.CredentialAccess
  ) {
    self.profile = profile
    self.stateRoot = stateRoot
    self.credentialAccess = credentialAccess
  }

  var serviceRunning: Bool {
    nativeSession != nil && !manualStop
  }

  /// Content operations share the online session. Credentials never enter queue records.
  var transferSession: ReadySteamKit.ReadySteamClientSession? {
    guard !manualStop, accountReadyForGame() else { return nil }
    return nativeSession
  }

  func accountReadyForGame() -> Bool {
    guard state.online, !state.steamID.isEmpty, !state.accountName.isEmpty,
      credentialSnapshotValid, let data = credentialSnapshot,
      CredentialVault.steamStatus(data) == .available,
      let value = try? JSONSerialization.jsonObject(with: data) as? [String: Any],
      let account = value["username"] as? String
    else { return false }
    return account.caseInsensitiveCompare(state.accountName) == .orderedSame
  }

  func start() {
    guard nativeSession == nil else { return }
    manualStop = false
    launch()
  }

  private func launch() {
    guard !manualStop, nativeSession == nil else { return }
    let epoch = UUID()
    generation = epoch
    lastNativeEventEpoch = 0
    credentialBaseline = NativeSteamCredentialBaseline()

    let cacheDir = stateRoot
      .appendingPathComponent("Profiles", isDirectory: true)
      .appendingPathComponent(profile.uuidString.lowercased(), isDirectory: true)
      .appendingPathComponent("Cache", isDirectory: true)
      .appendingPathComponent("SteamPICS", isDirectory: true)
    try? FileManager.default.createDirectory(
      at: cacheDir,
      withIntermediateDirectories: true,
      attributes: [.posixPermissions: 0o700]
    )

    let session: ReadySteamKit.ReadySteamClientSession
    do {
      let runtime = try ReadySteamSharedRuntime.runtime(dataRoot: stateRoot)
      let config = SessionConfiguration(
        profileUUID: profile,
        generationUUID: epoch,
        loginID: 0,
        heartbeatIntervalSec: 15,
        requestTimeoutSec: 30,
        flags: 0,
        cacheDirPath: cacheDir.path
      )
      session = try ReadySteamKit.ReadySteamClientSession(runtime: runtime, configuration: config)
    } catch {
      transition("offline", reason: "service_unavailable")
      return
    }

    nativeSession = session
    transition("connecting")

    eventTask?.cancel()
    eventTask = Task { @MainActor [weak self] in
      for await event in session.events {
        guard let self, self.generation == epoch, !Task.isCancelled else { break }
        self.handleNativeEvent(event, epoch: epoch)
      }
    }

    refreshCredentialSnapshot { [weak self] data in
      guard let self, self.generation == epoch, !self.manualStop, self.nativeSession != nil else { return }
      self.credentialAtStart = data
      guard self.authenticationID == nil,
        !self.pending.values.contains(where: { $0.operation == "authenticate" }),
        !self.automaticRestartSuppressed
      else { return }
      if CredentialVault.steamStatus(data) == .available, let data,
        let account = try? JSONSerialization.jsonObject(with: data) as? [String: Any],
        let username = account["username"] as? String, !username.isEmpty,
        let token = account["refresh_token"] as? String, !token.isEmpty
      {
        _ = self.request("connect", options: ["credentials": ["username": username, "refresh_token": token]]) { _ in }
      } else {
        _ = self.request("snapshot") { _ in }
      }
    }
  }

  func refreshCredentialSnapshot(completion: ((Data?) -> Void)? = nil) {
    let read = UUID()
    let epoch = generation
    let access = credentialAccess
    let profile = profile
    let baseline = credentialBaseline
    credentialReadID = read
    credentialSnapshotValid = false
    CredentialVault.perform({
      let data = access.load(profile, .steam)
      baseline.initialize(data)
      return data
    }) { [weak self] data in
      MainActor.assumeIsolated {
        guard let self, self.generation == epoch, self.credentialReadID == read, !self.manualStop else { return }
        self.credentialSnapshot = data
        self.credentialSnapshotValid = true
        completion?(data)
        self.notify()
      }
    }
  }

  @discardableResult
  func request(_ operation: String, options: [String: Any] = [:], event: @escaping Event) -> String {
    if operation != "offline" && operation != "logout" && operation != "cancel" {
      start()
    }
    let id = UUID().uuidString
    guard let session = nativeSession else {
      event(["type": "error", "code": "service_unavailable"])
      return id
    }
    let epoch = generation
    let sessionEpoch = lastNativeEventEpoch
    let disconnects = operation == "set_presence" && options["presence"] as? String == "offline"
    let accountBound = Self.accountBoundOperations.contains(operation) && !disconnects
    // The QR poll and password flow share one native connection. A cancel
    // signals the worker, but its completion arrives after it has disconnected.
    let predecessor = operation == "authenticate" ? endingAuthentication : nil
    if operation == "authenticate" { endingAuthentication = nil }
    let task = Task { @MainActor [weak self] in
      if let predecessor { await predecessor.value }
      guard let self, self.generation == epoch, !Task.isCancelled else { return }
      let stale: [String: Any] = ["type": "error", "code": operation.hasPrefix("cloud_") ? "cloud_session_changed" : "disconnected"]
      let outcome = accountBound && self.lastNativeEventEpoch != sessionEpoch ? stale : await self.performOperation(
        id: id,
        operation: operation,
        options: options,
        session: session,
        epoch: epoch,
        streamingCallback: event
      )
      guard self.generation == epoch else { return }
      guard let entry = self.pending.removeValue(forKey: id) else { return }
      if self.authenticationID == id {
        self.authenticationID = nil
      }
      entry.callback(accountBound && self.lastNativeEventEpoch != sessionEpoch ? stale : outcome)
    }
    pending[id] = PendingRequest(authentication:operation == "authenticate" ? AuthAttempt() : nil,
                                 operation: operation, task: task, callback: event)
    return id
  }

  @discardableResult
  func authenticate(method: String = "qr", username: String = "", password: String = "") -> String {
    manualStop = false
    automaticRestartSuppressed = false
    cancelAuthentication()
    let id = request(
      "authenticate",
      options: ["method": method, "username": username, "password": password]
    ) { [weak self] event in
      self?.onAuthentication?(event)
    }
    authenticationID = id
    return id
  }

  func cancelAuthentication() {
    if let id = authenticationID {
      authenticationID = nil
      cancel(id)
    }
  }

  func submitGuard(challengeID: String, code: String) {
    let attempt = authenticationID
    _ = request("guard_code", options: ["challengeID": challengeID, "code": code]) { [weak self] event in
      guard let self, self.authenticationID == attempt else { return }
      self.onAuthentication?(event)
    }
  }

  func setPresence(_ presence: String) {
    _ = request("set_presence", options: ["presence": presence]) { _ in }
  }

  func reconnect() {
    manualStop = false
    automaticRestartSuppressed = false
    guard nativeSession != nil else {
      launch()
      return
    }
    let epoch = generation
    refreshCredentialSnapshot { [weak self] data in
      guard let self, self.generation == epoch, !self.manualStop,
        !self.automaticRestartSuppressed, self.authenticationID == nil
      else { return }
      if CredentialVault.steamStatus(data) == .available, let data,
        let account = try? JSONSerialization.jsonObject(with: data) as? [String: Any],
        let username = account["username"] as? String, !username.isEmpty,
        let token = account["refresh_token"] as? String, !token.isEmpty
      {
        self.credentialAtStart = data
        _ = self.request("connect", options: ["credentials": ["username": username, "refresh_token": token]]) { _ in }
      } else {
        _ = self.request("reconnect") { _ in }
      }
    }
  }

  func goOffline() {
    automaticRestartSuppressed = true
    _ = request("offline") { _ in }
  }

  func logout() {
    manualStop = true
    automaticRestartSuppressed = true
    credentialWrites.values.forEach { $0.cancel() }
    credentialWrites.removeAll()
    finishCredentialWriteWaiters()
    let access = credentialAccess
    let profile = profile
    CredentialVault.perform({ access.remove(profile, .steam) }) { _ in }
    credentialAtStart = nil
    credentialSnapshot = nil
    credentialSnapshotValid = false
    credentialReadID = UUID()

    let epoch = generation
    if let session = nativeSession {
      Task { @MainActor [weak self] in
        _ = try? await session.logout(forgetCredentials: true)
        await session.shutdown()
        guard let self, self.generation == epoch else { return }
        self.stop()
        self.state.connection = "logged_out"
        self.notify()
      }
    }
    state = SteamClientState()
    state.connection = "logged_out"
    notify()
  }

  func cancel(_ id: String) {
    credentialWrites.removeValue(forKey: id)?.cancel()
    if credentialWrites.isEmpty {
      finishCredentialWriteWaiters()
    }
    if let entry = pending.removeValue(forKey: id) {
      if entry.authentication != nil { endingAuthentication = entry.task }
      entry.task.cancel()
    }
    if authenticationID == id {
      authenticationID = nil
    }
  }

  func stop() {
    manualStop = true
    generation = UUID()
    eventTask?.cancel()
    eventTask = nil
    for entry in pending.values {
      entry.task.cancel()
    }
    pending.removeAll()
    credentialAtStart = nil
    authenticationID = nil
    endingAuthentication = nil
    credentialWrites.values.forEach { $0.cancel() }
    credentialWrites.removeAll()
    finishCredentialWriteWaiters()
    credentialSnapshot = nil
    credentialSnapshotValid = false
    credentialReadID = UUID()

    let closingSession = nativeSession
    nativeSession = nil
    if let closingSession {
      Task {
        await closingSession.shutdown()
      }
    }
    state = SteamClientState()
    notify()
  }

  // MARK: - Event Handling

  private func handleNativeEvent(_ event: ReadySteamEvent, epoch: UUID) {
    guard generation == epoch, event.sessionEpoch >= lastNativeEventEpoch else { return }
    lastNativeEventEpoch = event.sessionEpoch
    let previousFriendCount = state.friends.count
    let previousConnection = state.connection

    switch event {
    case .stateChanged(let s):
      let connection = Self.connectionString(s.state)
      let becameOnline = connection == "online" && state.connection != "online"
      if becameOnline {
        rosterSyncDeadline = Date().addingTimeInterval(25)
      } else if connection != "online" {
        rosterSyncDeadline = nil
      }
      state.steamResult = Self.eresultName(s.steamEResult)
      state.connectionResultContext = Self.resultContextString(s.resultContext)
      state.retryAfter = s.retryAfterSec > 0 ? s.retryAfterSec : nil
      transition(connection, reason: s.reason)
      if ["authorization_required", "logged_out"].contains(connection)
        || ["logged_in_elsewhere", "session_replaced", "remote_logout", "revoked", "expired"].contains(s.reason)
      {
        automaticRestartSuppressed = true
      }
      if becameOnline {
        _ = request("snapshot") { _ in }
      }
      if s.invalidateCredentials {
        let access = credentialAccess
        let profile = profile
        let baseline = credentialBaseline
        credentialAtStart = nil
        credentialSnapshot = nil
        credentialSnapshotValid = false
        credentialReadID = UUID()
        CredentialVault.perform({
          if access.load(profile, .steam) == baseline.load() {
            access.remove(profile, .steam)
            baseline.replace(nil)
          }
        }) { _ in }
      } else if connection == "online" {
        refreshCredentialSnapshot()
      }
      if previousConnection != state.connection {
        onSocialDiagnostic?([
          "event": "state",
          "friendCount": state.friends.count,
          "previousFriendCount": previousFriendCount,
          "connection": state.connection,
        ])
      }

    case .qrChallenge(let q):
      guard !manualStop, let parsed = URL(string: q.url), parsed.scheme == "https", q.url.utf8.count <= 8192 else {
        return
      }
      let payload: [String: Any] = ["type": "qr", "url": q.url]
      deliverAuthProgress(payload,requestID:q.requestID)

    case .guardChallenge(let g):
      guard !manualStop else { return }
      if g.qrScanned {
        deliverAuthProgress(["type":"qr_scanned"],requestID:g.requestID)
        return
      }
      func name(_ method: GuardMethod) -> String {
        switch method {
        case .deviceCode: return "device_code"
        case .emailCode: return "email"
        case .deviceConfirmation: return "device_confirmation"
        }
      }
      let payload: [String: Any] = [
        "type": "guard",
        "method": name(g.method),
        "methods": g.offeredMethods.map(name),
        "challengeID": g.challengeID,
        "instructions": g.instructions,
        "previousIncorrect": g.previousIncorrect,
      ]
      deliverAuthProgress(payload,requestID:g.requestID)

    case .credentialsMinted(let c):
      guard !manualStop,
        !c.username.isEmpty, c.username.utf8.count <= 128,
        !c.refreshToken.isEmpty, c.refreshToken.utf8.count <= 16384,
        let bytes = try? JSONSerialization.data(withJSONObject: ["username": c.username, "refresh_token": c.refreshToken])
      else { return }
      let writeKey = authenticationID ?? "mint-\(c.requestID)"
      let access = credentialAccess
      let profile = profile
      let baseline = credentialBaseline
      let permit = NativeSteamCredentialWritePermit()
      credentialWrites[writeKey] = permit
      CredentialVault.perform({ () -> Result<Bool, Error> in
        Result {
          let expected = baseline.load()
          guard permit.active, access.load(profile, .steam) == expected else { return false }
          try access.save(bytes, profile, .steam)
          guard permit.active else {
            if access.load(profile, .steam) == bytes {
              if let expected { try access.save(expected, profile, .steam) } else { access.remove(profile, .steam) }
            }
            return false
          }
          baseline.replace(bytes)
          return true
        }
      }) { [weak self] result in
        MainActor.assumeIsolated {
          guard let self, self.generation == epoch, !self.manualStop else { return }
          if self.credentialWrites[writeKey] === permit {
            self.credentialWrites.removeValue(forKey: writeKey)
          }
          defer {
            self.credentialMintSequence &+= 1
            if self.credentialWrites.isEmpty {
              self.finishCredentialWriteWaiters()
            }
          }
          guard permit.active else { return }
          switch result {
          case .success(true):
            self.credentialAtStart = bytes
            self.credentialSnapshot = bytes
            self.credentialSnapshotValid = true
            self.state.warning = ""
          case .success(false):
            self.credentialSnapshotValid = false
            self.state.warning = loc("L’account salvato è cambiato durante l’accesso.")
          case .failure:
            self.state.warning = loc("Accesso attivo solo in memoria: impossibile salvare nell’archivio account.")
          }
          self.notify()
        }
      }

    case .personaUpdated(let p):
      applyAccountInfo(p.account)
      refreshCredentialSnapshot()
      notifyDebounced(delay: 0.15)

    case .friendsUpdated(let f):
      updateFriends(f.friends, incremental: f.incremental)
      if previousFriendCount != state.friends.count {
        onSocialDiagnostic?([
          "event": "friends",
          "friendCount": state.friends.count,
          "previousFriendCount": previousFriendCount,
          "connection": state.connection,
        ])
      }
      notifyDebounced(delay: 0.15)

    case .playingSessionChanged(let ps):
      applyPlayingSession(ps.playingSession)
      notify()

    case .chatMessage(let cm):
      onSocialEvent?(["type": "chat_message", "social": Self.chatMessageDict(cm.message)])

    case .chatTyping(let ct):
      onSocialEvent?(["type": "chat_typing", "social": ["friendID": String(ct.friendSteamID)]])

    case .gameInvite(let gi):
      if let dict = Self.inviteDict(gi.invite) {
        onSocialEvent?(["type": "game_invite", "social": dict])
      }

    case .richPresenceUpdated(let rp):
      onSocialEvent?([
        "type": "rich_presence",
        "social": [
          "friendID": String(rp.entry.friendSteamID),
          "appID": rp.entry.appID,
          "values": rp.entry.values,
        ],
      ])

    case .heartbeat:
      break
    }
  }

  private func finishCredentialWriteWaiters() {
    guard !credentialWriteWaiters.isEmpty else { return }
    let waiters = credentialWriteWaiters
    credentialWriteWaiters.removeAll()
    for waiter in waiters {
      waiter.resume()
    }
  }

  private func awaitPendingCredentialWrites(waitForMintAfter baselineMint: UInt64?) async {
    let deadline = Date().addingTimeInterval(5.0)
    while !Task.isCancelled && !manualStop {
      let hasActiveWrites = !credentialWrites.isEmpty
      let needsMint = baselineMint.map { credentialMintSequence <= $0 } ?? false
      if !hasActiveWrites && !needsMint {
        return
      }
      if Date() >= deadline {
        return
      }
      await withCheckedContinuation { (continuation: CheckedContinuation<Void, Never>) in
        credentialWriteWaiters.append(continuation)
        Task { @MainActor [weak self] in
          try? await Task.sleep(nanoseconds: 100_000_000)
          self?.finishCredentialWriteWaiters()
        }
      }
    }
  }

  private func deliverAuthProgress(_ payload: [String: Any], requestID: UInt64) {
    pending.values.first(where: { $0.authentication?.matches(requestID) == true })?.callback(payload)
  }

  // MARK: - Operations

  private func performOperation(
    id: String,
    operation: String,
    options: [String: Any],
    session: ReadySteamKit.ReadySteamClientSession,
    epoch: UUID,
    streamingCallback: @escaping Event
  ) async -> [String: Any] {
    do {
      switch operation {
      case "snapshot":
        let snap = try await session.snapshot()
        guard generation == epoch else { return ["type": "error", "code": "cancelled"] }
        let connection = Self.connectionString(snap.connectionState)
        state.steamResult = Self.eresultName(snap.lastSteamEResult)
        state.connectionResultContext = Self.resultContextString(snap.resultContext)
        state.retryAfter = snap.retryAfterSec > 0 ? snap.retryAfterSec : nil
        transition(connection, reason: snap.reason)
        if let account = snap.account {
          applyAccountInfo(account)
        }
        if !snap.friends.isEmpty {
          updateFriends(snap.friends, incremental: false)
        }
        if let playing = snap.playingSession {
          applyPlayingSession(playing)
        }
        notify()
        var res: [String: Any] = [
          "type": "result",
          "state": connection,
          "reason": snap.reason,
          "friends": snap.friends.map(Self.friendDict),
        ]
        if let account = snap.account {
          res["account"] = Self.accountDict(account)
        }
        if let playing = snap.playingSession {
          res["playingSession"] = [
            "playingBlocked": playing.playingBlocked,
            "playingAppID": playing.playingAppID,
          ]
        }
        return res

      case "connect":
        let creds = (options["credentials"] as? [String: Any]) ?? options
        guard let username = creds["username"] as? String, !username.isEmpty,
          let token = creds["refresh_token"] as? String, !token.isEmpty
        else {
          return ["type": "error", "code": "invalid_request"]
        }
        let loginID = (options["loginID"] as? NSNumber)?.uint32Value ?? 0
        let connectResult = try await session.connect(username: username, refreshToken: token, loginID: loginID)
        guard generation == epoch else { return ["type": "error", "code": "cancelled"] }
        if let account = connectResult.account {
          applyAccountInfo(account)
          refreshCredentialSnapshot()
        }
        return [
          "type": "result",
          "account": connectResult.account.map(Self.accountDict) as Any,
          "alreadyOnline": connectResult.alreadyOnline,
        ]

      case "reconnect":
        let connectResult = try await session.reconnect()
        guard generation == epoch else { return ["type": "error", "code": "cancelled"] }
        if let account = connectResult.account {
          applyAccountInfo(account)
          refreshCredentialSnapshot()
        }
        return [
          "type": "result",
          "account": connectResult.account.map(Self.accountDict) as Any,
          "alreadyOnline": connectResult.alreadyOnline,
        ]

      case "authenticate":
        guard let attempt = pending[id]?.authentication else { return ["type":"error","code":"cancelled"] }
        let method = (options["method"] as? String ?? "qr").lowercased()
        let mintBaseline: UInt64? = (state.connection == "online") ? nil : credentialMintSequence
        let accountInfo: AccountInfo?
        if method == "password" {
          let creds = (options["credentials"] as? [String: Any]) ?? options
          guard let username = creds["username"] as? String, !username.isEmpty,
            let password = creds["password"] as? String, !password.isEmpty
          else {
            return ["type": "error", "code": "invalid_request"]
          }
          accountInfo = try await session.beginCredentialsAuth(
            username: username,
            password: password,
            deviceFriendlyName: "Ready for macOS",
            persistentSession: true,
            onStarted: { attempt.bind($0) }
          )
        } else if method == "qr" {
          accountInfo = try await session.beginQRAuth(
            deviceFriendlyName: "Ready for macOS",
            persistentSession: true,
            onStarted: { attempt.bind($0) }
          )
        } else {
          return ["type": "error", "code": "invalid_request"]
        }
        guard generation == epoch else { return ["type": "error", "code": "cancelled"] }
        await awaitPendingCredentialWrites(waitForMintAfter: mintBaseline)
        guard generation == epoch else { return ["type": "error", "code": "cancelled"] }
        if let accountInfo {
          applyAccountInfo(accountInfo)
          refreshCredentialSnapshot()
        }
        return [
          "type": "result",
          "account": accountInfo.map(Self.accountDict) as Any,
          "accountConnected": true,
        ]

      case "select_guard_method":
        guard let challenge = options["challengeID"] as? String, !challenge.isEmpty,
              let name = options["method"] as? String else { return ["type":"error","code":"invalid_request"] }
        let method: GuardMethod
        switch name {
        case "device_code": method = .deviceCode
        case "email": method = .emailCode
        case "device_confirmation": method = .deviceConfirmation
        default: return ["type":"error","code":"invalid_request"]
        }
        try await session.selectGuardMethod(challengeID:challenge,method:method)
        return ["type":"result"]

      case "guard_code":
        guard let challengeID = options["challengeID"] as? String, !challengeID.isEmpty,
          let code = options["code"] as? String, !code.isEmpty
        else {
          return ["type": "error", "code": "invalid_request"]
        }
        try await session.submitGuardCode(challengeID: challengeID, code: code)
        return ["type": "result"]

      case "offline":
        try await session.goOffline()
        return ["type": "result"]

      case "logout":
        let forget = (options["forgetCredentials"] as? Bool) ?? false
        try await session.logout(forgetCredentials: forget)
        return ["type": "result", "invalidateCredentials": forget]

      case "cancel":
        if let targetID = options["requestID"] as? String {
          cancel(targetID)
        }
        return ["type": "result"]

      case "library":
        let paged = (options["paged"] as? Bool) ?? false
        let language = (options["language"] as? String).flatMap { $0.isEmpty ? nil : $0 } ?? "english"
        if paged {
          var pageIndex = 0
          var totalEmitted = 0
          var membershipComplete = true
          for try await page in session.libraryPages(
            includeFreeSub: true,
            includePlayedFreeGames: true,
            pageSize: 50,
            language: language
          ) {
            guard generation == epoch, !Task.isCancelled else {
              return ["type": "error", "code": "cancelled"]
            }
            membershipComplete = membershipComplete && page.licenseMembershipComplete
            let games = page.games.map(Self.libraryGameDict)
            totalEmitted += games.count
            streamingCallback([
              "type": "library_page",
              "pageIndex": pageIndex,
              "games": games,
            ])
            pageIndex += 1
          }
          guard pageIndex > 0 else { return ["type": "error", "code": "invalid_library_response"] }
          return [
            "type": "result",
            "gameCount": totalEmitted,
            "pageCount": pageIndex,
            "licenseMembershipComplete": membershipComplete,
          ]
        } else {
          let snap = try await session.fetchLibrary(
            paged: false,
            includeFreeSub: true,
            includePlayedFreeGames: true,
            pageSize: 250,
            language: language
          )
          return [
            "type": "result",
            "games": snap.games.map(Self.libraryGameDict),
            "licenseMembershipComplete": snap.licenseMembershipComplete,
          ]
        }

      case "catalog_metadata", "catalog_details":
        guard let appID = Self.parseAppID(options["gameID"]) else {
          return ["type": "error", "code": "invalid_game_id"]
        }
        let refresh = (options["refresh"] as? Bool) ?? false
        let language = options["language"] as? String
        let details = try await session.fetchCatalogDetails(
          appID: appID,
          bypassCache: refresh,
          language: language
        )
        return [
          "type": "result",
          "appID": details.appID,
          "metadata": Self.catalogDetailsDict(details),
          "clientCacheBypassed": details.clientCacheBypassed,
        ]

      case "authorize_game":
        guard let appID = Self.parseAppID(options["gameID"]) else {
          return ["type": "error", "code": "invalid_game_id"]
        }
        let auth = try await session.authorizeGame(appID: appID)
        if auth.authorized && auth.ownershipTicketReceived {
          return [
            "type": "result",
            "appID": auth.appID,
            "steamID": String(auth.steamID),
            "authorized": auth.authorized,
            "ownershipTicketReceived": auth.ownershipTicketReceived,
            "backendSessionReady": auth.backendSessionReady,
          ]
        }
        return [
          "type": "error",
          "code": auth.authorized ? "ownership_invalid_response" : "not_authorized",
          "steamResult": Self.eresultName(auth.steamEResult) ?? "Unknown",
          "ownershipAppMatched": auth.appMatched,
          "ownershipTicketNonEmpty": auth.ownershipTicketReceived,
        ]

      case "install_size_overview", "install_size_plan":
        guard let appID = Self.parseAppID(options["gameID"]),
          let platformStr = options["platform"] as? String,
          let platform = Self.parsePlatform(platformStr)
        else {
          return ["type": "error", "code": "invalid_request"]
        }
        let req = InstallPlanRequest(
          appID: appID,
          platform: platform,
          branch: options["branch"] as? String ?? "public",
          language: options["language"] as? String ?? "english",
          architecture: options["architecture"] as? String ?? "64"
        )
        let owner = transferAccount
        let plan = operation == "install_size_overview"
          ? try await session.getInstallSizeOverview(req)
          : try await session.buildInstallPlan(req, verifyDepotKeys: true)
        guard generation == epoch, owner == transferAccount else {
          return ["type": "error", "code": "credentials_changed"]
        }
        var result = Self.installPlanDict(plan)
        if operation == "install_size_plan" {
          guard let owner else { return ["type": "error", "code": "authentication_required"] }
          result["accountDigest"] = owner.digest
        }
        return ["type": "result", "appID": plan.appID, "plan": result]

      case "friends":
        let offset = (options["offset"] as? NSNumber)?.uint32Value ?? 0
        let limit = (options["limit"] as? NSNumber)?.uint32Value ?? 0
        let snap = try await session.fetchFriends(offset: offset, limit: limit)
        if offset == 0 && limit == 0 {
          updateFriends(snap.friends, incremental: false)
          notifyDebounced(delay: 0.15)
        }
        return [
          "type": "result",
          "friends": snap.friends.map(Self.friendDict),
          "total": snap.totalCount,
          "offset": snap.offset,
          "nextOffset": snap.hasMore ? NSNumber(value: snap.nextOffset) : NSNull(),
        ]

      case "set_presence":
        guard let raw = options["presence"] as? String,
          let persona = Self.parsePersonaState(raw)
        else {
          return ["type": "error", "code": "invalid_request"]
        }
        if persona == .offline {
          try await session.goOffline()
          return ["type": "result"]
        }
        try await session.setPresence(persona)
        return ["type": "result", "requestSent": true, "serverAcknowledged": false]

      case "set_activity":
        return ["type": "error", "code": state.online ? "activity_managed_by_sdk" : "not_online"]

      case "set_persona_name":
        let rawName = (options["displayName"] as? String) ?? (options["name"] as? String) ?? ""
        let trimmed = rawName.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmed.isEmpty else { return ["type": "error", "code": "invalid_request"] }
        let res = try await session.setPersonaName(trimmed)
        return [
          "type": "result",
          "serverAcknowledged": res.serverAcknowledged,
          "pending": res.pending,
          "status": res.status,
        ]

      case "add_friend", "remove_friend", "block_friend", "unblock_friend",
           "accept_friend_request", "decline_friend_request", "friend_action":
        let actionName = operation == "friend_action"
          ? (options["action"] as? String ?? "")
          : operation
        guard let action = Self.parseFriendAction(actionName),
          let peerID = Self.parseSteamID(options["steamID"] ?? options["friendID"])
        else {
          return ["type": "error", "code": "invalid_request"]
        }
        let res = try await session.friendAction(action, targetSteamID: peerID)
        return [
          "type": "result",
          "serverAcknowledged": res.serverAcknowledged,
          "requestSent": res.requestSent,
          "pending": res.pending,
          "status": res.status,
        ]

      case "social_snapshot":
        let snap = try await session.snapshot()
        let invites = snap.invites.compactMap(Self.inviteDict)
        return ["type": "result", "social": ["invites": invites]]

      case "social_privacy":
        let privacy = try await session.getPrivacy()
        return [
          "type": "result",
          "profilePrivacy": Self.privacyString(privacy.profilePrivacy),
          "profilePrivacyKnown": privacy.profilePrivacyKnown,
          "gameDetailsPrivacy": Self.privacyString(privacy.gameDetailsPrivacy),
          "gameDetailsPrivacyKnown": privacy.gameDetailsPrivacyKnown,
          "playtimePrivacy": Self.privacyString(privacy.playtimePrivacy),
          "playtimePrivacyKnown": privacy.playtimePrivacyKnown,
        ]

      case "social_presence":
        let details = try await session.getPresence()
        return [
          "type": "result",
          "privateDataAvailable": details.privateDataAvailable,
          "personaState": details.personaState.rawValue,
          "personaStateFlags": details.personaStateFlags,
          "gameID": details.gameID == 0 ? NSNull() : String(details.gameID),
          "gameIsPrivate": details.gameIsPrivate,
          "gameNamePresent": details.gameNamePresent,
          "richPresencePresent": details.richPresencePresent,
          "gameOSType": details.gameOSType,
        ]

      case "chat_history":
        guard let peerID = Self.parseSteamID(options["steamID"] ?? options["friendID"]) else {
          return ["type": "error", "code": "invalid_request"]
        }
        let history = try await session.chatHistory(peerSteamID: peerID)
        return [
          "type": "result",
          "steamID": String(history.peerSteamID),
          "messages": history.messages.map(Self.chatMessageDict),
          "hasMore": history.hasMore,
        ]

      case "chat_send":
        guard let peerID = Self.parseSteamID(options["steamID"] ?? options["friendID"]),
          let text = options["message"] as? String ?? options["text"] as? String,
          !text.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty
        else {
          return ["type": "error", "code": "invalid_request"]
        }
        let messageID = (options["messageID"] as? String) ?? UUID().uuidString
        let sent = try await session.chatSend(peerSteamID: peerID, messageUUID: messageID, text: text)
        return [
          "type": "result",
          "message": Self.chatMessageDict(sent.message),
          "messageID": sent.clientMessageID,
          "serverAcknowledged": sent.serverAcknowledged,
          "recipientRead": sent.recipientRead,
        ]

      case "rich_presence":
        guard let peerID = Self.parseSteamID(options["steamID"] ?? options["friendID"]) else {
          return ["type": "error", "code": "invalid_request"]
        }
        try await session.requestRichPresence(peerSteamID: peerID)
        return ["type": "result", "requestSent": true, "responsePending": true]

      case "game_join_state":
        guard let appID = Self.parseAppID(options["gameID"]) else {
          return ["type": "error", "code": "invalid_request"]
        }
        let joinState = try await session.getGameJoinState(appID: appID)
        return [
          "type": "result",
          "appID": joinState.appID,
          "joinAvailable": joinState.joinAvailable,
          "responsePending": joinState.responsePending,
        ]

      case "invite_to_game":
        guard let peerID = Self.parseSteamID(options["steamID"] ?? options["friendID"]),
          let appID = Self.parseAppID(options["gameID"])
        else {
          return ["type": "error", "code": "invalid_request"]
        }
        try await session.inviteToGame(peerSteamID: peerID, appID: appID)
        return ["type": "result", "requestSent": true, "serverAcknowledged": false, "recipientAccepted": false]

      case "prepare_join":
        guard let inviteID = options["inviteID"] as? String, !inviteID.isEmpty else {
          return ["type": "error", "code": "invalid_request"]
        }
        let join = try await session.prepareJoin(inviteID: inviteID)
        guard let invite = Self.inviteDict(join.invite) else {
          return ["type": "error", "code": "invite_game_unknown"]
        }
        return [
          "type": "result",
          "invite": invite,
          "requiresExplicitLaunch": join.requiresExplicitLaunch,
          "deliveredToRunningGame": join.deliveredToRunningGame,
        ]

      case "dismiss_invite":
        guard let inviteID = options["inviteID"] as? String, !inviteID.isEmpty else {
          return ["type": "error", "code": "invalid_request"]
        }
        try await session.dismissInvite(inviteID: inviteID)
        return ["type": "result", "dismissed": true, "inviteID": inviteID]

      case "achievements":
        guard let appID = Self.parseAppID(options["gameID"]) else {
          return ["type": "error", "code": "invalid_request"]
        }
        let offset = (options["offset"] as? NSNumber)?.uint32Value ?? 0
        let limit = (options["limit"] as? NSNumber)?.uint32Value ?? 100
        let refresh = (options["refresh"] as? Bool) ?? false
        let language = options["language"] as? String
        let page = try await session.fetchAchievements(
          appID: appID,
          offset: offset,
          limit: limit,
          refresh: refresh,
          language: language
        )
        return [
          "type": "result",
          "appID": page.appID,
          "gameID": String(page.appID),
          "language": page.language,
          "schemaHash": page.schemaHash,
          "schemaVersion": Int(page.schemaVersion),
          "schemaMatchesState": page.schemaMatchesState,
          "total": Int(page.total),
          "unlocked": Int(page.unlocked),
          "personalStateComplete": page.personalStateComplete,
          "achievements": page.achievements.map(Self.achievementDict),
          "offset": Int(page.offset),
          "hasMore": page.hasMore,
          "source": "steam_player_um",
          "readOnly": page.readOnly,
        ]

      case "cloud_list":
        let cloudOpts = (options["options"] as? [String: Any]) ?? options
        guard let expectedAccount = SteamCloudRequestIdentity.expectedAccount(cloudOpts["steamID"],
          currentAccount: state.steamID, requestEpoch: epoch, currentEpoch: generation) else {
          return ["type": "error", "code": "cloud_account_changed"]
        }
        guard let appID = Self.parseAppID(cloudOpts["gameID"]) else {
          return ["type": "error", "code": "invalid_request"]
        }
        let offset = (cloudOpts["offset"] as? NSNumber)?.uint32Value ?? 0
        let list = try await session.cloudList(appID: appID, offset: offset, expectedAccount: expectedAccount)
        let rows: [[String: Any]] = list.files.map { file in
          [
            "name": file.name,
            "size": NSNumber(value: file.sizeBytes),
            "modified": Double(file.modifiedUnix),
            "sha": file.sha1Hex,
          ]
        }
        var payload: [String: Any] = [
          "offset": list.offset,
          "files": rows,
        ]
        if list.hasMore {
          payload["nextOffset"] = list.nextOffset
        }
        return ["type": "result", "cloud": payload]

      case "cloud_download":
        let cloudOpts = (options["options"] as? [String: Any]) ?? options
        guard let expectedAccount = SteamCloudRequestIdentity.expectedAccount(cloudOpts["steamID"],
          currentAccount: state.steamID, requestEpoch: epoch, currentEpoch: generation) else {
          return ["type": "error", "code": "cloud_account_changed"]
        }
        guard let appID = Self.parseAppID(cloudOpts["gameID"]),
          let name = cloudOpts["name"] as? String, !name.isEmpty,
          let sha = cloudOpts["sha"] as? String, !sha.isEmpty,
          let destination = cloudOpts["destination"] as? String, !destination.isEmpty
        else {
          return ["type": "error", "code": "invalid_request"]
        }
        let offset = (cloudOpts["offset"] as? NSNumber)?.uint32Value ?? 0
        let transfer = try await session.cloudDownload(
          appID: appID,
          offset: offset,
          name: name,
          expectedSHA1Hex: sha,
          destinationPath: destination,
          expectedAccount: expectedAccount
        )
        return [
          "type": "result",
          "cloud": [
            "status": transfer.status.isEmpty ? "downloaded" : transfer.status,
            "bytesTransferred": transfer.bytesTransferred,
            "newSHA1Hex": transfer.newSHA1Hex,
          ],
        ]

      case "cloud_upload":
        let cloudOpts = (options["options"] as? [String: Any]) ?? options
        guard let expectedAccount = SteamCloudRequestIdentity.expectedAccount(cloudOpts["steamID"],
          currentAccount: state.steamID, requestEpoch: epoch, currentEpoch: generation) else {
          return ["type": "error", "code": "cloud_account_changed"]
        }
        guard let appID = Self.parseAppID(cloudOpts["gameID"]),
          let name = cloudOpts["name"] as? String, !name.isEmpty,
          let source = cloudOpts["source"] as? String, !source.isEmpty,
          let backup = cloudOpts["backup"] as? String, !backup.isEmpty
        else {
          return ["type": "error", "code": "invalid_request"]
        }
        let sha = (cloudOpts["sha"] as? String) ?? ""
        let offset = (cloudOpts["offset"] as? NSNumber)?.uint32Value ?? 0
        let transfer = try await session.cloudUpload(
          appID: appID,
          offset: offset,
          name: name,
          expectedRemoteSHA1Hex: sha,
          sourcePath: source,
          backupPath: backup,
          expectedAccount: expectedAccount
        )
        let status = transfer.identicalNoop ? "identical" : (transfer.status.isEmpty ? "uploaded" : transfer.status)
        return [
          "type": "result",
          "cloud": [
            "status": status,
            "bytesTransferred": transfer.bytesTransferred,
            "newSHA1Hex": transfer.newSHA1Hex,
          ],
        ]

      default:
        return ["type": "error", "code": "unsupported_operation"]
      }
    } catch let error as ReadySteamError {
      return Self.errorDict(error, operation: operation)
    } catch {
      return ["type": "error", "code": "steam_error"]
    }
  }

  // MARK: - State Projection Helpers

  private func applyAccountInfo(_ account: AccountInfo) {
    let incomingID = account.steamID == 0 ? "" : String(account.steamID)
    if !incomingID.isEmpty, !state.steamID.isEmpty, incomingID != state.steamID {
      state.friends.removeAll()
      state.playingBlockedByOtherClient = nil
      state.otherClientPlayingAppID = nil
    }
    state.accountName = String(account.accountName.prefix(128))
    state.displayName = String(account.displayName.prefix(256))
    if !incomingID.isEmpty {
      state.steamID = incomingID
    }
    state.presence = Self.personaString(account.personaState)
  }

  private func applyPlayingSession(_ playing: PlayingSession) {
    guard state.online else {
      state.playingBlockedByOtherClient = nil
      state.otherClientPlayingAppID = nil
      return
    }
    state.playingBlockedByOtherClient = playing.playingBlocked
    state.otherClientPlayingAppID = playing.playingAppID == 0 ? nil : playing.playingAppID
  }

  private func updateFriends(_ friends: [FriendInfo], incremental: Bool) {
    let parsed: [SteamFriendState] = friends.prefix(20000).compactMap { friend in
      guard friend.steamID != 0 else { return nil }
      let id = String(friend.steamID)
      let gameName = friend.gameName.isEmpty ? nil : String(friend.gameName.prefix(256))
      let gameID = friend.gameAppID == 0 ? nil : String(friend.gameAppID)
      let hash = friend.avatarHash.lowercased()
      let validAvatar: String? = (hash.utf8.count == 40
        && hash.utf8.allSatisfy { (48...57).contains($0) || (97...102).contains($0) }
        && hash.contains(where: { $0 != "0" })) ? hash : nil
      return SteamFriendState(
        id: id,
        displayName: String(friend.displayName.prefix(256)),
        presence: Self.personaString(friend.personaState),
        gameID: gameID,
        gameName: gameName,
        relationship: Self.relationshipString(friend.relationship),
        avatarHash: validAvatar,
        store: .steam
      )
    }

    if incremental {
      var byID = Dictionary(uniqueKeysWithValues: state.friends.map { ($0.id, $0) })
      for item in parsed {
        if item.relationship == "None" {
          byID.removeValue(forKey: item.id)
        } else {
          byID[item.id] = item
        }
      }
      state.friends = Array(byID.values)
      return
    }

    guard !parsed.isEmpty || state.friends.isEmpty else { return }
    let existing = Dictionary(uniqueKeysWithValues: state.friends.map { ($0.id, $0) })
    let inRosterSync = (rosterSyncDeadline != nil && Date() < rosterSyncDeadline!)
    state.friends = parsed.map { incoming in
      guard let prev = existing[incoming.id] else { return incoming }
      let resolvedName = (incoming.displayName.isEmpty || incoming.displayName == incoming.id)
        ? (prev.displayName.isEmpty ? incoming.displayName : prev.displayName)
        : incoming.displayName
      let resolvedAvatar = incoming.avatarHash ?? prev.avatarHash
      var resolvedPresence = incoming.presence
      var resolvedGameID = incoming.gameID
      var resolvedGameName = incoming.gameName
      if inRosterSync && incoming.presence == "offline" && prev.presence != "offline" {
        resolvedPresence = prev.presence
        resolvedGameID = prev.gameID
        resolvedGameName = prev.gameName
      }
      return SteamFriendState(
        id: incoming.id,
        displayName: resolvedName,
        presence: resolvedPresence,
        gameID: resolvedGameID,
        gameName: resolvedGameName,
        relationship: incoming.relationship,
        avatarHash: resolvedAvatar,
        store: .steam
      )
    }
  }

  private func transition(_ connection: String, reason: String = "") {
    state.connection = connection
    state.reason = reason
    if !state.online {
      state.playingBlockedByOtherClient = nil
      state.otherClientPlayingAppID = nil
    }
    notify()
  }

  private func notifyDebounced(delay: Double = 0.15) {
    pendingNotifyWorkItem?.cancel()
    let work = DispatchWorkItem { [weak self] in
      self?.notify()
    }
    pendingNotifyWorkItem = work
    DispatchQueue.main.asyncAfter(deadline: .now() + delay, execute: work)
  }

  private func notify() {
    pendingNotifyWorkItem?.cancel()
    pendingNotifyWorkItem = nil
    onChange?(state)
  }

  // MARK: - Dictionary & Enum Mapping

  private static func connectionString(_ state: ConnectionState) -> String {
    switch state {
    case .offline: return "offline"
    case .connecting: return "connecting"
    case .authenticating: return "authenticating"
    case .online: return "online"
    case .reconnecting: return "reconnecting"
    case .authorizationRequired: return "authorization_required"
    case .loggedOut: return "logged_out"
    }
  }

  private static func resultContextString(_ ctx: ConnectionResultContext) -> String? {
    switch ctx {
    case .none: return nil
    case .loggedOff: return "logged_off"
    case .logonResponse: return "logon_response"
    case .transportCleanup: return "transport_cleanup"
    case .transportConnect: return "transport_connect"
    case .logonStart: return "logon_start"
    }
  }

  private static func personaString(_ state: PersonaState) -> String {
    switch state {
    case .offline: return "offline"
    case .online: return "online"
    case .busy: return "busy"
    case .away: return "away"
    case .snooze: return "snooze"
    case .lookingToTrade: return "lookingtotrade"
    case .lookingToPlay: return "lookingtoplay"
    case .invisible: return "invisible"
    }
  }

  private static func parsePersonaState(_ raw: String) -> PersonaState? {
    switch raw.lowercased() {
    case "offline": return .offline
    case "online": return .online
    case "busy": return .busy
    case "away": return .away
    case "snooze": return .snooze
    case "lookingtotrade": return .lookingToTrade
    case "lookingtoplay": return .lookingToPlay
    case "invisible": return .invisible
    default: return nil
    }
  }

  private static func relationshipString(_ rel: FriendRelationship) -> String {
    switch rel {
    case .none: return "None"
    case .blocked: return "Blocked"
    case .requestRecipient: return "RequestRecipient"
    case .friend: return "Friend"
    case .requestInitiator: return "RequestInitiator"
    case .ignored: return "Ignored"
    case .ignoredFriend: return "IgnoredFriend"
    case .suggestedFriend: return "SuggestedFriend"
    }
  }

  private static func parseFriendAction(_ raw: String) -> FriendAction? {
    switch raw {
    case "add_friend", "add": return .add
    case "remove_friend", "remove": return .remove
    case "block_friend", "block": return .block
    case "unblock_friend", "unblock": return .unblock
    case "accept_friend_request", "accept_request", "accept": return .acceptRequest
    case "decline_friend_request", "decline_request", "decline": return .declineRequest
    default: return nil
    }
  }

  private static func privacyString(_ level: PrivacyLevel) -> String {
    switch level {
    case .unknown: return "unknown"
    case .public: return "public"
    case .friendsOnly: return "friends"
    case .private: return "private"
    }
  }

  private static func parseAppID(_ raw: Any?) -> UInt32? {
    if let n = raw as? NSNumber, CFGetTypeID(n) != CFBooleanGetTypeID(),
      let val = UInt32(n.stringValue), val > 0
    { return val }
    if let s = raw as? String, let val = UInt32(s), val > 0 { return val }
    return nil
  }

  private static func parseSteamID(_ raw: Any?) -> UInt64? {
    if let s = raw as? String, let id = UInt64(s),
      id >> 56 == 1, (id >> 52) & 15 == 1, (id >> 32) & 0xfffff == 1, id & 0xffffffff != 0
    { return id }
    if let n = raw as? NSNumber, CFGetTypeID(n) != CFBooleanGetTypeID(),
      let id = UInt64(n.stringValue),
      id >> 56 == 1, (id >> 52) & 15 == 1, (id >> 32) & 0xfffff == 1, id & 0xffffffff != 0
    { return id }
    return nil
  }

  private static func parsePlatform(_ raw: String) -> Platform? {
    switch raw {
    case "windows": return .windows
    case "macOS", "macos": return .macos
    case "linux": return .linux
    default: return nil
    }
  }

  private static func platformString(_ platform: Platform) -> String {
    switch platform {
    case .windows: return "windows"
    case .macos: return "macOS"
    case .linux: return "linux"
    case .unknown: return "unknown"
    }
  }

  private static func libraryKindString(_ kind: LibraryItemKind) -> String {
    switch kind {
    case .unknown: return "unknown"
    case .game: return "game"
    case .demo: return "demo"
    case .application: return "application"
    case .dlc: return "dlc"
    case .tool: return "tool"
    case .runtime: return "runtime"
    case .support: return "support"
    }
  }

  private static func accountDict(_ account: AccountInfo) -> [String: Any] {
    [
      "steamID": account.steamID == 0 ? "" : String(account.steamID),
      "accountName": account.accountName,
      "displayName": account.displayName,
      "presence": personaString(account.personaState),
    ]
  }

  private static func friendDict(_ friend: FriendInfo) -> [String: Any] {
    var dict: [String: Any] = [
      "steamID": String(friend.steamID),
      "displayName": friend.displayName,
      "presence": personaString(friend.personaState),
      "relationship": relationshipString(friend.relationship),
    ]
    if friend.gameAppID != 0 {
      dict["gameID"] = String(friend.gameAppID)
    }
    if !friend.gameName.isEmpty {
      dict["gameName"] = friend.gameName
    }
    if !friend.avatarHash.isEmpty {
      dict["avatarHash"] = friend.avatarHash
    }
    return dict
  }

  private static func chatMessageDict(_ msg: ChatMessage) -> [String: Any] {
    let stateStr: String
    switch msg.state {
    case .serverConfirmed: stateStr = "server_confirmed"
    case .sending: stateStr = "sending"
    case .unconfirmed: stateStr = "unconfirmed"
    case .failed: stateStr = "failed"
    }
    return [
      "id": msg.messageID,
      "friendID": String(msg.friendSteamID),
      "senderID": String(msg.senderSteamID),
      "text": msg.text,
      "timestamp": msg.timestampUnix,
      "ordinal": msg.ordinal,
      "outgoing": msg.outgoing,
      "state": stateStr,
    ]
  }

  private static func inviteDict(_ invite: GameInvite) -> [String: Any]? {
    guard UUID(uuidString: invite.inviteID) != nil else { return nil }
    let kindStr = invite.kind == .lobby ? "lobby" : "game"
    var dict: [String: Any] = [
      "id": invite.inviteID,
      "receivedAt": invite.receivedAtUnix,
      "kind": kindStr,
    ]
    if invite.friendSteamID != 0 {
      dict["friendID"] = String(invite.friendSteamID)
    }
    if invite.appID != 0 {
      dict["appID"] = invite.appID
    }
    if invite.kind == .lobby {
      guard invite.lobbyID != 0 else { return nil }
      dict["lobbyID"] = String(invite.lobbyID)
    } else {
      guard !invite.connectString.isEmpty else { return nil }
      dict["connectString"] = invite.connectString
    }
    return dict
  }

  private static func launchEntryDict(_ entry: LaunchEntry) -> [String: Any] {
    [
      "executable": entry.executable as Any? ?? NSNull(),
      "arguments": entry.arguments as Any? ?? NSNull(),
      "workingdir": entry.workingDir as Any? ?? NSNull(),
      "type": entry.launchType as Any? ?? NSNull(),
      "description": entry.description as Any? ?? NSNull(),
      "oslist": entry.osList as Any? ?? NSNull(),
      "osarch": entry.osArch as Any? ?? NSNull(),
    ]
  }

  static func installPlanDict(_ plan: InstallPlan) -> [String: Any] {
    let depots: [[String: Any]] = plan.depots.map {
      [
        "depotID": $0.depotID,
        "sourceAppID": $0.sourceAppID,
        "manifestID": $0.manifestID,
        "downloadBytes": $0.downloadBytes,
        "installedBytes": $0.installedBytes,
      ]
    }
    return [
      // Timestamp the calculation, never the later queue admission or resume.
      "calculatedAt": ISO8601DateFormatter().string(from: Date()),
      "appID": plan.appID,
      "launch": plan.launchEntries.map(launchEntryDict),
      "launchMetadataSource": plan.launchMetadataAvailable ? "steam_pics" : NSNull(),
      "platform": platformString(plan.platform),
      "branch": plan.branch,
      "language": plan.language,
      "architecture": plan.architecture,
      "downloadBytes": plan.downloadBytes as Any? ?? NSNull(),
      "installedBytes": plan.installedBytes as Any? ?? NSNull(),
      "requiredBytes": plan.requiredBytes as Any? ?? NSNull(),
      "peakDiskBytes": NSNull(),
      "verified": plan.verified,
      "source": "steam_pics",
      "basis": "selected_depot_payload_totals",
      "status": plan.status,
      "reason": plan.reason,
      "selectedDepotCount": depots.count,
      "selectedDepots": depots,
      "fingerprint": plan.fingerprintSHA256,
      "assumptions": [
        "Compressed depot payload, not wire bytes or resume delta",
        "Sum of uncompressed depot payload; overlaps and filesystem overhead are not measured",
        "Cache/staging/peak disk usage is not known",
      ],
    ]
  }

  private static func platformsArray(_ mask: PlatformMask) -> [String] {
    var result = [String]()
    if mask.contains(.windows) { result.append("windows") }
    if mask.contains(.macos) { result.append("macOS") }
    return result
  }

  private static func libraryGameDict(_ item: LibraryItem) -> [String: Any] {
    let platforms = platformsArray(item.platformsMask)
    let kind = libraryKindString(item.libraryKind)
    let fallbackCapsule = "https://cdn.akamai.steamstatic.com/steam/apps/\(item.appID)/library_600x900.jpg"
    let fallbackBanner = "https://cdn.akamai.steamstatic.com/steam/apps/\(item.appID)/header.jpg"
    var platformSizes = [String: Any]()
    if let win = item.windowsSizeOverview {
      platformSizes["windows"] = installPlanDict(win)
    }
    if let mac = item.macosSizeOverview {
      platformSizes["macOS"] = installPlanDict(mac)
    }
    var metadata: [String: Any] = [
      "platformSizes": platformSizes,
      "launch": item.launchEntries.map(launchEntryDict),
      "storeURL": item.storeURL ?? "https://store.steampowered.com/app/\(item.appID)/",
      "iconURL": item.iconURL as Any? ?? NSNull(),
      "capsuleURL": item.capsuleURL ?? fallbackCapsule,
      "heroURL": item.heroURL ?? (item.iconURL as Any? ?? NSNull()),
      "bannerURL": item.bannerURL ?? fallbackBanner,
      "artworkFallbacksUnverified": item.artworkFallbacksUnverified,
      "developers": item.developers,
      "publishers": item.publishers,
      "genres": [String](),
      "downloadableVariants": platforms,
      "metadataComplete": false,
      "libraryKind": kind,
      "libraryClassificationSource": item.classificationSource ?? "pics",
      "libraryMembershipSource": item.membershipSource ?? (item.ownedGameListed ? "cm_player" : "package_license"),
      "licensePackageMember": item.licensePackageMember,
      "licenseMembershipComplete": item.licenseMembershipComplete,
      "ownedGameListAvailable": item.ownedGameListAvailable,
      "ownedGameListed": item.ownedGameListAvailable ? item.ownedGameListed : NSNull(),
      "contentInfoUnavailable": item.contentInfoUnavailable,
      "descriptionUnavailable": item.descriptionUnavailable,
      "steamPlaytimeMinutes": item.playtimeMinutes,
    ]
    if item.lastPlayedUnix >= 1_041_379_200 {
      metadata["steamLastPlayedUnix"] = item.lastPlayedUnix
    }
    if let releaseDate = item.releaseDate, !releaseDate.isEmpty {
      metadata["releaseDate"] = releaseDate
    }
    if let title = item.title, !title.isEmpty {
      metadata["title"] = title
    }
    if let description = item.description, !description.isEmpty {
      metadata["description"] = description
      metadata["descriptionUnavailable"] = false
      metadata["descriptionSource"] = "pics"
    }
    if let shortDescription = item.shortDescription, !shortDescription.isEmpty {
      metadata["shortDescription"] = shortDescription
    }
    if let contentType = item.contentType, !contentType.isEmpty {
      metadata["contentType"] = contentType
    }

    let resolvedTitle: String
    if let title = item.title, !title.isEmpty {
      resolvedTitle = title
    } else if kind == "game" {
      resolvedTitle = "Gioco Steam · informazioni non disponibili"
    } else {
      resolvedTitle = "Contenuto Steam · informazioni non disponibili"
    }

    let variants: [[String: Any]] = platforms.map { platform in
      [
        "id": platform,
        "platform": platform,
        "architecture": "unknown",
        "installed": false,
        "arguments": [String](),
        "verification": "Steam platform metadata; inspect local binary to confirm architecture",
      ]
    }

    return [
      "id": "steam:\(item.appID)",
      "store": "steam",
      "storeID": String(item.appID),
      "title": resolvedTitle,
      "artworkURL": item.capsuleURL ?? item.iconURL ?? fallbackCapsule,
      "variants": variants,
      "engine": "automatic",
      "saveRules": [[String: Any]](),
      "metadata": metadata,
    ]
  }

  private static func catalogDetailsDict(_ details: CatalogDetails) -> [String: Any] {
    let platforms = platformsArray(details.platformsMask)
    var dict: [String: Any] = [
      "shortDescription": details.shortDescription ?? "",
      "description": details.description ?? details.shortDescription ?? "",
      "developers": details.developers,
      "publishers": details.publishers,
      "genres": details.genres,
      "categories": details.categories,
      "releaseDate": details.releaseDate ?? "",
      "storeURL": details.storeURL ?? "https://store.steampowered.com/app/\(details.appID)/",
      "downloadableVariants": platforms,
      "metadataComplete": details.metadataComplete,
      "libraryKind": libraryKindString(details.libraryKind),
      "libraryClassificationSource": "public_store",
      "contentInfoUnavailable": details.contentInfoUnavailable,
      "descriptionUnavailable": details.descriptionUnavailable,
      "achievementsCount": details.achievementsCount,
    ]
    if let languages = details.supportedLanguages, !languages.isEmpty {
      dict["supportedLanguages"] = languages
    }
    if let title = details.title, !title.isEmpty {
      dict["title"] = title
    }
    if let contentType = details.contentType, !contentType.isEmpty {
      dict["contentType"] = contentType
    }
    if let description = details.description, !description.isEmpty {
      dict["descriptionSource"] = "public_store"
    }
    if let banner = details.bannerURL { dict["bannerURL"] = banner }
    if let hero = details.heroURL { dict["heroURL"] = hero }
    if let capsule = details.capsuleURL { dict["capsuleURL"] = capsule }
    if let icon = details.iconURL { dict["iconURL"] = icon }
    var requirements = [String: Any]()
    if details.windowsMinStorageBytes > 0 {
      requirements["windows"] = [
        "requiredBytes": details.windowsMinStorageBytes,
        "source": "steam_store_minimum_requirement",
        "label": "Requisito minimo dichiarato, non dimensione del download",
        "verified": false,
      ]
    }
    if details.macosMinStorageBytes > 0 {
      requirements["macOS"] = [
        "requiredBytes": details.macosMinStorageBytes,
        "source": "steam_store_minimum_requirement",
        "label": "Requisito minimo dichiarato, non dimensione del download",
        "verified": false,
      ]
    }
    if !requirements.isEmpty {
      dict["platformRequirements"] = requirements
    }
    return dict
  }

  private static func achievementDict(_ item: AchievementItem) -> [String: Any] {
    [
      "key": item.key,
      "internalName": item.internalName,
      "name": item.name,
      "description": item.description,
      "hidden": item.hidden,
      "stateKnown": item.stateKnown,
      "unlocked": item.unlocked,
      "unlockedAt": item.unlockedAtUnix as Any? ?? NSNull(),
      "progress": item.progress as Any? ?? NSNull(),
      "icon": item.iconURL as Any? ?? NSNull(),
      "lockedIcon": item.lockedIconURL as Any? ?? NSNull(),
    ]
  }

  private static func errorDict(_ error: ReadySteamError, operation: String) -> [String: Any] {
    let code: String
    switch error.code {
    case .cancelled: code = "cancelled"
    case .timeout: code = "timeout"
    case .network: code = "network_error"
    case .disconnected: code = error.detailCode == "cloud_session_changed" ? error.detailCode : "disconnected"
    case .notOnline: code = "not_online"
    case .rateLimited: code = "rate_limited"
    case .authRequired: code = "authentication_required"
    case .authFailed, .invalidGuardCode, .credentialsRejected, .remoteKick: code = "steam_login_failed"
    case .accountMismatch where operation.hasPrefix("cloud_"): code = "cloud_account_changed"
    case .notAuthorized: code = "not_authorized"
    case .busy: code = "busy"
    case .invalidArg: code = "invalid_request"
    case .notAFriend: code = "not_a_friend"
    case .requestNoLongerPending: code = "request_no_longer_pending"
    case .inviteExpired: code = "invite_expired"
    case .gameJoinNotPublished: code = "game_join_not_published"
    case .achievementSchemaChanged: code = "achievement_schema_changed"
    case .chatSendRejected: code = "chat_send_rejected"
    case .cloudConflict, .cloudVersionChanged: code = "cloud_version_changed"
    case .cloudIntegrity: code = "cloud_integrity"
    case .cloudTooLarge: code = "cloud_file_too_large"
    case .notFound:
      code = (operation == "catalog_metadata" || operation == "catalog_details") ? "metadata_not_found" : "steam_error"
    case .notImplemented: code = "unsupported_operation"
    default: code = error.detailCode.isEmpty ? "steam_error" : error.detailCode
    }

    var dict: [String: Any] = ["type": "error", "code": code]
    if let steamResult = eresultName(error.steamEResult) {
      dict["steamResult"] = steamResult
    }
    switch error.failureReason {
    case .umResult: dict["reasonEnum"] = "um_result"
    case .umJobFailed: dict["reasonEnum"] = "um_job_failed"
    case .umTimeout: dict["reasonEnum"] = "um_timeout"
    case .umJobCancelled: dict["reasonEnum"] = "um_job_cancelled"
    case .none, .unknown: break
    }
    if error.retryAfterSec > 0 {
      dict["retryAfterSeconds"] = error.retryAfterSec
    }
    return dict
  }

  private static func eresultName(_ eresult: UInt32) -> String? {
    guard eresult != 0 else { return nil }
    switch eresult {
    case 1: return "OK"
    case 2: return "Fail"
    case 3: return "NoConnection"
    case 5: return "InvalidPassword"
    case 6: return "LoggedInElsewhere"
    case 7: return "InvalidProtocolVer"
    case 8: return "InvalidParam"
    case 15: return "AccessDenied"
    case 16: return "Timeout"
    case 18: return "AccountNotFound"
    case 19: return "InvalidSteamID"
    case 20: return "ServiceUnavailable"
    case 21: return "NotLoggedOn"
    case 22: return "Pending"
    case 25: return "InsufficientPrivilege"
    case 27: return "Expired"
    case 29: return "Revoked"
    case 34: return "ServiceReadOnly"
    case 41: return "AccountDisabled"
    case 42: return "ServiceReadOnly"
    case 44: return "TryAnotherCM"
    case 47: return "AccountLockedDown"
    case 50: return "AlreadyLoggedInElsewhere"
    case 63: return "AccountLogonDenied"
    case 65: return "InvalidLoginAuthCode"
    case 66: return "AccountLogonDeniedNoMail"
    case 71: return "ExpiredLoginAuthCode"
    case 74: return "AccountLogonDeniedVerifiedEmailRequired"
    case 79: return "LimitExceeded"
    case 84: return "RateLimitExceeded"
    case 85: return "AccountLoginDeniedNeedTwoFactor"
    case 87: return "AccountLoginDeniedThrottle"
    case 88: return "TwoFactorCodeMismatch"
    case 101: return "LogonSessionReplaced"
    case 102: return "ConnectFailed"
    case 103: return "HandshakeFailed"
    case 104: return "IOFailure"
    case 105: return "RemoteDisconnect"
    default: return "Unknown"
    }
  }
}

#else

/// Unavailable stub when `ReadySteam.framework` was not built into the target.
@MainActor
final class ReadySteamClientSession: ReadySteamSessionHandling {
  var store: Store { .steam }
  let profile: UUID
  private(set) var generation = UUID()
  private(set) var state = SteamClientState()
  var onChange: ((SteamClientState) -> Void)?
  var onAuthentication: (([String: Any]) -> Void)?
  var onSocialEvent: (([String: Any]) -> Void)?
  var onSocialDiagnostic: (([String: Any]) -> Void)?
  var serviceRunning: Bool { false }

  init(profile: UUID, stateRoot: URL, credentialAccess: StoreClient.CredentialAccess) {
    self.profile = profile
  }

  func accountReadyForGame() -> Bool { false }
  func start() {
    state.connection = "offline"
    state.reason = "service_unavailable"
    onChange?(state)
  }
  func stop() { state = SteamClientState(); onChange?(state) }
  func reconnect() { start() }
  func goOffline() { state.connection = "offline"; onChange?(state) }
  func logout() { state = SteamClientState(); state.connection = "logged_out"; onChange?(state) }
  @discardableResult func authenticate(method: String = "qr", username: String = "", password: String = "") -> String {
    onAuthentication?(["type": "error", "code": "service_unavailable"])
    return UUID().uuidString
  }
  func cancelAuthentication() {}
  func submitGuard(challengeID: String, code: String) {
    onAuthentication?(["type": "error", "code": "service_unavailable"])
  }
  func setPresence(_ presence: String) {}
  func refreshCredentialSnapshot(completion: ((Data?) -> Void)? = nil) { completion?(nil) }
  @discardableResult func request(_ operation: String, options: [String: Any] = [:], event: @escaping ([String: Any]) -> Void) -> String {
    event(["type": "error", "code": "service_unavailable"])
    return UUID().uuidString
  }
  func cancel(_ id: String) {}
}

#endif
