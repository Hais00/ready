// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import Foundation
import LauncherCore

@MainActor
final class EpicClientSession: ReadyStoreSession {
  typealias Event = ([String: Any]) -> Void

  var store: Store { .epic }
  let profile: UUID
  private(set) var generation = UUID()
  private(set) var state = SteamClientState()
  var onChange: ((SteamClientState) -> Void)?
  var onAuthentication: Event?
  var onSocialEvent: (([String: Any]) -> Void)?
  var onSocialDiagnostic: Event?

  private let client: StoreClient
  private let credentialAccess: StoreClient.CredentialAccess
  private var activeRequests = [String: (id: UUID, operation: String)]()
  private var pollTimer: Timer?
  private var nativeAuthDeadline: Date?
  // A new challenge invalidates callbacks from any previously opened view.
  private(set) var browserAttempt: UUID?
  private var nativeAuthState: [String: Any]?
  private(set) var connectionCheck: EpicConnectionCheck?
  private var checkingConnection: Bool { connectionCheck != nil }

  private func cancelConnectionCheck() {
    guard let check = connectionCheck else { return }
    connectionCheck = nil
    let requests = activeRequests.filter { $0.value.operation == "epic_verify_session" }
    for (key, request) in requests {
      activeRequests.removeValue(forKey: key)
      client.cancel(request.id)
    }
    check.cancel()
  }

  private var lastFriendsRequest: String?
  let inviteService = EpicInviteService()

  func connectInvites(index: Int, createUser: Bool = false) {
    guard state.online else { return }
    inviteService.connect(account:state.steamID, interactive:true, createUser:createUser, index:index)
  }

  var checkingNativeConnection: Bool { checkingConnection }

  init(profile: UUID, client: StoreClient, credentialAccess: StoreClient.CredentialAccess? = nil) {
    self.profile = profile
    self.client = client
    self.credentialAccess = credentialAccess ?? .persistent()
    inviteService.onChange = { [weak self] in
      guard let self, self.state.online else { return }
      self.onChange?(self.state)
    }
    inviteService.onInvite = { [weak self] event in
      guard let self, self.state.online else { return }
      self.onSocialEvent?(["type":"epic_invite", "social":event])
    }
  }

  func start() {
    refreshState()
    pollTimer?.invalidate()
    pollTimer = Timer.scheduledTimer(withTimeInterval: 90, repeats: true) { [weak self] _ in
      MainActor.assumeIsolated {
        self?.refreshFriends()
      }
    }
  }

  func stop() {
    inviteService.stop()
    generation = UUID()
    cancelConnectionCheck()
    clearNativeChallenge()
    pollTimer?.invalidate()
    pollTimer = nil
    for request in activeRequests.values {
      client.cancel(request.id)
    }
    activeRequests.removeAll()
    state.connection = "offline"
    state.presence = "offline"
    state.friends.removeAll()
    onChange?(state)
  }

  func refreshState() { verifyNativeConnection() }

  private func updateFriends(_ friendsList: [[String: Any]]) {
    var seen = Set<String>()
    let previousNames = Dictionary(uniqueKeysWithValues: state.friends.map { ($0.id, $0.displayName) })
    let friends: [SteamFriendState] = friendsList.compactMap { row in
      guard let id = row["id"] as? String, !id.isEmpty, seen.insert(id).inserted,
        let relationship = row["relationship"] as? String else { return nil }
      let label = row["displayName"] as? String ?? id
      let displayName = label.isEmpty || label == id ? (previousNames[id] ?? id) : label
      let rawPresence = row["presence"] as? String ?? "unknown"
      let published = ["online", "away", "busy", "offline", "snooze", "lookingtotrade", "lookingtoplay"]
      let presence = relationship == "Friend" && published.contains(rawPresence) ? rawPresence : "unknown"
      return SteamFriendState(id: id, displayName: displayName, presence: presence, gameID: nil,
        gameName: nil, relationship: relationship, avatarHash: nil, store: .epic)
    }
    guard state.friends != friends else { return }
    state.friends = friends
    onChange?(state)
  }

  func refreshFriends(_ completion: (([String: Any]) -> Void)? = nil) {
    guard state.online, !activeRequests.values.contains(where: { $0.operation == "social_snapshot" }) else { return }
    request("social_snapshot") { event in completion?(event) }
  }

  @discardableResult
  func request(_ operation: String, options: [String: Any] = [:], event: @escaping ([String: Any]) -> Void) -> String {
    let key = UUID().uuidString
    let identity = generation
    let readsFriends = operation == "friends" || operation == "social_snapshot"
    if readsFriends { lastFriendsRequest = key }
    let reqID = client.request(operation: operation, store: .epic, profile: profile, options: options) { [weak self] ev in
      guard let self, self.activeRequests[key] != nil else { return }
      let type = ev["type"] as? String
      if ["result", "error", "auth_url"].contains(type ?? "") { self.activeRequests.removeValue(forKey: key) }
      let social = ev["social"] as? [String: Any]
      if readsFriends, self.lastFriendsRequest == key, self.generation == identity, self.state.online,
        let friendsList = (social?["friends"] ?? ev["friends"]) as? [[String: Any]] {
        self.updateFriends(friendsList)
      }
      if self.generation == identity, self.state.online,
        ["chat_message", "game_invite", "social_event"].contains(type ?? "") {
        self.onSocialEvent?(ev)
      }
      if ["add_friend", "remove_friend", "block_friend", "unblock_friend", "accept_friend_request", "decline_friend_request"].contains(operation),
        self.generation == identity, type == "result", ev["serverAcknowledged"] as? Bool == true {
        self.request("social_snapshot") { _ in }
      }
      event(ev)
    }
    activeRequests[key] = (reqID, operation)
    return key
  }

  func cancel(_ id: String) {
    if let request = activeRequests.removeValue(forKey: id) {
      client.cancel(request.id)
      if request.operation == "epic_verify_session" { cancelConnectionCheck() }
    }
  }

  func cancelAuthentication() {
    clearNativeChallenge()
    let interrupted = activeRequests.keys.filter {
      guard let operation = activeRequests[$0]?.operation else { return false }
      return operation == "authenticate" || operation.hasPrefix("epic_auth_")
    }
    for id in interrupted { cancel(id) }
    if !checkingConnection && !state.online {
      inviteService.stop()
      state.connection = "logged_out"
      onChange?(state)
    }
  }

  func logout() {
    inviteService.stop()
    clearNativeChallenge()
    client.invalidateEpicAccount(profile: profile, removeStored: true)
    activeRequests.removeAll()
    cancelConnectionCheck()
    generation = UUID()
    state = SteamClientState()
    state.connection = "logged_out"
    onChange?(state)
  }

  func reconnect() {
    cancelConnectionCheck()
    generation = UUID()
    refreshState()
  }

  func goOffline() {
    inviteService.stop()
    cancelConnectionCheck()
    state.connection = "offline"
    state.presence = "offline"
    onChange?(state)
  }

  func authenticate() {
    guard !checkingConnection, !activeRequests.values.contains(where: {
      $0.operation == "authenticate" || $0.operation.hasPrefix("epic_auth_")
    }) else { return }
    clearNativeChallenge()
    inviteService.stop()
    state.connection = "authenticating"
    onChange?(state)
    request("epic_auth_begin", options: ["mode": "browser"]) { [weak self] event in
      guard let self else { return }
      if event["type"] as? String == "error" {
        self.completeAuthentication(event)
        return
      }
      guard event["type"] as? String == "result", let challenge = event["authState"] as? [String: Any],
            challenge["mode"] as? String == "browser",
            let owner = challenge["profileID"] as? String, UUID(uuidString: owner) == self.profile,
            let url = event["url"] as? String, EpicBrowserRequest(url) != nil,
            let expiry = event["expiresIn"] as? Int, (5...1800).contains(expiry) else {
        self.completeAuthentication(["type": "error", "code": "invalid_response"])
        return
      }
      self.nativeAuthState = challenge
      self.nativeAuthDeadline = Date().addingTimeInterval(TimeInterval(expiry))
      self.browserAttempt = UUID()
      self.onAuthentication?(["type": "epic_browser_authorization", "url": url, "expiresIn": expiry])
    }
  }

  func submitBrowserAuthorization(_ code: String, attempt: UUID) {
    guard browserAttempt == attempt, let challenge = nativeAuthState,
          !activeRequests.values.contains(where: { $0.operation == "epic_auth_complete" }) else { return }
    guard let deadline = nativeAuthDeadline, Date() < deadline else {
      completeAuthentication(["type": "error", "code": "auth_expired"])
      return
    }
    browserAttempt = nil
    request("epic_auth_complete", options: ["authState": challenge, "code": code]) { [weak self] event in
      self?.completeAuthentication(event)
    }
  }

  private func clearNativeChallenge() {
    nativeAuthState = nil
    nativeAuthDeadline = nil
    browserAttempt = nil
  }

  private func completeAuthentication(_ event: [String: Any]) {
    switch event["type"] as? String {
    case "result":
      clearNativeChallenge()
      verifyNativeConnection { [weak self] verified in
        self?.onAuthentication?(verified)
      }
      return
    case "error":
      clearNativeChallenge()
      inviteService.stop()
      state.connection = "logged_out"
      onChange?(state)
      onAuthentication?(event)
    default:
      break
    }
  }

  private func verifyNativeConnection(completion: (([String: Any]) -> Void)? = nil) {
    guard !checkingConnection else { return }
    let check = EpicConnectionCheck(previousAccount: state.steamID)
    connectionCheck = check
    inviteService.stop()
    state.connection = "connecting"
    state.presence = "unknown"
    onChange?(state)
    guard connectionCheck === check else { return }
    request("epic_verify_session") { [weak self] event in
      guard let self, self.connectionCheck === check,
        let type = event["type"] as? String, ["result", "error", "auth_url"].contains(type) else { return }
      self.connectionCheck = nil
      if event["type"] as? String == "result", let account = event["accountID"] as? String, !account.isEmpty {
        if self.state.steamID != account {
          self.generation = UUID()
          self.state.friends.removeAll()
        }
        let displayName = (event["displayName"] as? String).flatMap { $0.isEmpty ? nil : $0 }
        self.state.accountName = displayName ?? loc("Account Epic Games")
        self.state.displayName = self.state.accountName
        self.state.steamID = account
        self.state.connection = "online"
        self.inviteService.connect(account:account, interactive:false)
      } else {
        if !self.state.steamID.isEmpty { self.generation = UUID() }
        self.state = SteamClientState()
        self.state.connection = "logged_out"
      }
      let account = self.state.steamID
      let generation = self.generation
      self.onChange?(self.state)
      completion?(event)
      check.finish(account: account, generation: generation)
    }
  }
}
