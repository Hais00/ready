// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore
import Metal
import WebKit
import XCTest
@testable import ReadyLauncher

/// Answers for the native engine, whose own tests cover the exchange with Microsoft.
private final class XboxFixture: @unchecked Sendable {
  private let lock = NSLock()
  private var recorded = [String]()
  private var stored = [UUID: String]()
  private var restoreFailures = [String]()
  private var storageLocked = false
  private var hold: DispatchSemaphore?
  private var completed: String?
  private var service = XboxAccount.Service.available
  let page = URL(string: "https://fixture.invalid/sign-in")!

  var calls: [String] { lock.withLock { recorded } }
  func has(_ profile: UUID) -> Bool { lock.withLock { stored[profile] != nil } }
  func store(_ name: String, for profile: UUID) { lock.withLock { stored[profile] = name } }
  func failRestores(_ codes: [String]) { lock.withLock { restoreFailures = codes } }
  func lockStorage() { lock.withLock { storageLocked = true } }
  func answer(_ value: XboxAccount.Service) { lock.withLock { service = value } }
  func holdRequests() -> DispatchSemaphore { lock.withLock { let value = DispatchSemaphore(value: 0); hold = value; return value } }
  func releaseRequests() { lock.withLock { hold = nil } }

  private func record(_ call: String) { lock.withLock { recorded.append(call) } }
  private func wait(_ cancelled: XboxAccountAccess.Cancelled) throws {
    if let gate = lock.withLock({ hold }) { gate.wait() }
    if cancelled() { throw XboxFailure(code: "cancelled") }
  }
  private func account(_ name: String) -> XboxAccount {
    XboxAccount(id: "id-" + name, displayName: name, expiresIn: 3600, service: lock.withLock { service })
  }

  var access: XboxAccountAccess {
    XboxAccountAccess(
      begin: { profile in
        self.record("begin")
        return XboxSignInPage(attempt: "attempt-\(self.calls.count)", url: self.page,
                              callbackScheme: "msauth.app.ready.test", expiresIn: 600)
      },
      complete: { profile, attempt, callback, cancelled in
        self.record("complete")
        try self.wait(cancelled)
        guard let name = URLComponents(url: callback, resolvingAgainstBaseURL: false)?.queryItems?.first?.value,
              name != "rejected" else { throw XboxFailure(code: "authorization_rejected") }
        self.store(name, for: profile)
        self.lock.withLock { self.completed = attempt }
        return self.account(name)
      },
      cancel: { profile, attempt in
        self.record("cancel " + (attempt ?? "-"))
        if attempt != nil, let last = self.lock.withLock({ self.completed }), last == attempt {
          self.lock.withLock { self.stored[profile] = nil }
        }
      },
      restore: { profile, renew, cancelled in
        self.record(renew ? "renew" : "restore")
        try self.wait(cancelled)
        if let code = self.lock.withLock({ self.restoreFailures.isEmpty ? nil : self.restoreFailures.removeFirst() }) {
          if code == "session_expired" { self.lock.withLock { self.stored[profile] = nil } }
          throw XboxFailure(code: code)
        }
        guard let name = self.lock.withLock({ self.stored[profile] }) else { throw XboxFailure(code: "not_signed_in") }
        return self.account(name)
      },
      storedName: { profile in self.lock.withLock { self.stored[profile] } },
      signOut: { profile in
        self.record("sign_out")
        try self.lock.withLock {
          if self.storageLocked { throw XboxFailure(code: "credential_storage_locked") }
          self.stored[profile] = nil
        }
      })
  }
}

@MainActor final class XboxAccountTests: XCTestCase {
  private let fixture = XboxFixture()
  private let profile = UUID()
  private var events = [[String: Any]]()

  private func session(_ profile: UUID? = nil, retry: TimeInterval = 30) -> XboxClientSession {
    let session = XboxClientSession(profile: profile ?? self.profile, access: fixture.access, firstRetry: retry)
    session.onAuthentication = { [weak self] in self?.events.append($0) }
    addTeardownBlock { @MainActor in session.stop() }
    return session
  }

  private func wait(_ what: String, file: StaticString = #filePath, line: UInt = #line, until condition: () -> Bool) {
    let deadline = Date().addingTimeInterval(5)
    while !condition() && Date() < deadline { RunLoop.main.run(until: Date().addingTimeInterval(0.005)) }
    XCTAssertTrue(condition(), what, file: file, line: line)
  }

  private func settle() { RunLoop.main.run(until: Date().addingTimeInterval(0.05)) }

  private func callback(_ name: String) -> URL { URL(string: "msauth.app.ready.test://auth?code=\(name)")! }

  private func signIn(_ session: XboxClientSession, as name: String) throws {
    session.authenticate()
    wait("page") { session.signInAttempt != nil }
    session.submit(callback: callback(name), attempt: try XCTUnwrap(session.signInAttempt))
  }

  func testConnectionShowsTheAccountAndKeepsXboxSeparate() throws {
    let session = session()
    session.start()
    wait("no session") { session.state.connection == "logged_out" }
    XCTAssertEqual(session.state.reason, "")
    fixture.answer(.unavailable("not_authorized"))
    try signIn(session, as: "Aurora")
    wait("connected") { session.state.online }
    XCTAssertEqual(session.state.displayName, "Aurora")
    XCTAssertEqual(session.state.steamID, "id-Aurora")
    XCTAssertEqual(session.service, .unavailable("not_authorized"))
    XCTAssertFalse(XboxMessages.service(session.service).isEmpty)
    XCTAssertEqual(events.map { $0["type"] as? String }, ["xbox_sign_in", "result"])
    XCTAssertFalse("\(events)".contains("code=Aurora"))

    fixture.answer(.available)
    session.reconnect()
    wait("available") { session.service == .available }
    XCTAssertTrue(XboxMessages.service(session.service).isEmpty)
    var answer: [String: Any] = [:]
    session.request("library") { answer = $0 }
    XCTAssertEqual(answer["code"] as? String, "unsupported_operation")
  }

  func testCancelledAndReplacedSignInsAreIgnored() throws {
    let session = session()
    session.authenticate()
    wait("page") { session.signInAttempt != nil }
    let first = try XCTUnwrap(session.signInAttempt)
    session.cancelAuthentication()
    XCTAssertEqual(session.state.connection, "logged_out")
    session.submit(callback: callback("Late"), attempt: first)
    session.authenticate()
    wait("second page") { session.signInAttempt != nil }
    XCTAssertNotEqual(session.signInAttempt, first)
    session.submit(callback: callback("Late"), attempt: first)
    XCTAssertFalse(fixture.calls.contains("complete"))

    // Going back while Microsoft is answering.
    let gate = fixture.holdRequests()
    session.submit(callback: callback("Late"), attempt: try XCTUnwrap(session.signInAttempt))
    wait("exchange") { self.fixture.calls.contains("complete") }
    session.cancelAuthentication()
    gate.signal()
    settle()
    XCTAssertFalse(session.state.online)
    XCTAssertFalse(fixture.has(profile))

    fixture.releaseRequests()
    // Going back after the engine stored the session and before the page learned it.
    session.authenticate()
    wait("third page") { session.signInAttempt != nil }
    session.submit(callback: callback("Late"), attempt: try XCTUnwrap(session.signInAttempt))
    let deadline = Date().addingTimeInterval(5)
    while !fixture.has(profile) && Date() < deadline { usleep(500) } // The main queue does not run here.
    XCTAssertTrue(fixture.has(profile))
    session.cancelAuthentication()
    wait("undone") { !self.fixture.has(self.profile) }
    XCTAssertFalse(session.state.online)

    try signIn(session, as: "rejected")
    wait("rejected") { self.events.last?["type"] as? String == "error" }
    XCTAssertEqual(events.last?["code"] as? String, "authorization_rejected")
    XCTAssertEqual(session.state.connection, "logged_out")
  }

  func testExpiredSessionEndsAndAnOutageRecovers() {
    fixture.store("Aurora", for: profile)
    fixture.failRestores(["network_error", "service_unavailable"])
    let session = session(retry: 0.02)
    session.start()
    wait("offline") { session.state.connection == "offline" }
    XCTAssertTrue(session.hasStoredSession)
    wait("recovery") { session.state.online }
    XCTAssertEqual(fixture.calls, ["restore", "restore", "restore"])

    let generation = session.generation
    fixture.failRestores(["session_expired"])
    session.reconnect()
    wait("expired") { session.state.connection == "logged_out" }
    XCTAssertEqual(session.state.reason, "session_expired")
    XCTAssertTrue(session.state.displayName.isEmpty)
    XCTAssertFalse(session.hasStoredSession)
    XCTAssertNotEqual(session.generation, generation)

    // This copy of Ready lost its client ID. The session is still on this Mac and can be removed.
    fixture.store("Aurora", for: profile)
    fixture.failRestores(["oauth_configuration_required"])
    session.start()
    wait("found") { session.hasStoredSession }
    XCTAssertFalse(session.canReconnect)
    XCTAssertEqual(session.state.connection, "logged_out")
    session.logout()
    wait("removed") { !self.fixture.has(self.profile) }

    fixture.failRestores(["credential_storage_locked"])
    session.start()
    wait("locked") { session.state.reason == "credential_storage_locked" }
    let calls = fixture.calls.count
    RunLoop.main.run(until: Date().addingTimeInterval(0.1))
    XCTAssertEqual(fixture.calls.count, calls, "a locked keychain is not asked again and again")
  }

  func testProfilesDoNotShareSessions() throws {
    let guest = UUID()
    let home = session(), other = session(guest)
    try signIn(home, as: "Aurora")
    wait("home") { home.state.online }
    other.start()
    wait("guest") { other.state.connection == "logged_out" }
    try signIn(other, as: "Boreal")
    wait("guest account") { other.state.online }
    XCTAssertNotEqual(home.state.steamID, other.state.steamID)
    home.logout()
    wait("removed") { !self.fixture.has(self.profile) }
    XCTAssertTrue(fixture.has(guest))
    XCTAssertTrue(other.state.online)

    // An answer for the previous profile arrives after the change.
    let gate = fixture.holdRequests()
    var changes = 0
    other.reconnect()
    wait("request") { self.fixture.calls.last == "renew" }
    other.stop()
    other.onChange = { _ in changes += 1 }
    gate.signal()
    settle()
    XCTAssertEqual(changes, 0)
    XCTAssertFalse(other.state.online)
    XCTAssertTrue(fixture.has(guest), "changing profile keeps its session")
  }

  func testLogoutRemovesTheSessionBeforeANewPage() throws {
    let session = session()
    try signIn(session, as: "Aurora")
    wait("connected") { session.state.online }
    session.logout()
    XCTAssertEqual(session.state.connection, "logged_out")
    XCTAssertTrue(session.state.steamID.isEmpty)
    XCTAssertNil(session.service)
    session.authenticate()
    wait("page") { session.signInAttempt != nil }
    XCTAssertEqual(fixture.calls.suffix(2), ["sign_out", "begin"])
    XCTAssertFalse(fixture.has(profile))
    session.cancelAuthentication()

    events.removeAll()
    fixture.lockStorage()
    session.logout()
    wait("reported") { !self.events.isEmpty }
    XCTAssertEqual(events.last?["code"] as? String, "credential_storage_locked")
    XCTAssertEqual(session.state.reason, "credential_storage_locked")
  }

  func testClientConfigurationOfABuildAndOfAPerson() throws {
    let suite = "ready.tests.xbox." + UUID().uuidString
    let preferences = try XCTUnwrap(UserDefaults(suiteName: suite))
    defer { preferences.removePersistentDomain(forName: suite) }
    let bundle: [String: Any] = ["CFBundleIdentifier": "app.example.ready", "ReadyXboxClientID": "build"]
    let empty = XboxClientConfiguration(environment: [:], preferences: preferences, information: [:])
    XCTAssertEqual(empty.clientID, "")
    XCTAssertEqual(empty.redirectURI, "msauth.app.ready.launcher://auth")
    let build = XboxClientConfiguration(environment: [:], preferences: preferences, information: bundle)
    XCTAssertEqual(build.clientID, "build")
    XCTAssertEqual(build.redirectURI, "msauth.app.example.ready://auth")
    preferences.set(" person ", forKey: "ready.xbox.clientID")
    preferences.set("msauth.app.person://auth", forKey: "ready.xbox.redirectURI")
    let person = XboxClientConfiguration(environment: [:], preferences: preferences, information: bundle)
    XCTAssertEqual(person.clientID, "person")
    XCTAssertEqual(person.redirectURI, "msauth.app.person://auth")
    let shell = XboxClientConfiguration(environment: ["READY_XBOX_CLIENT_ID": "shell"], preferences: preferences, information: bundle)
    XCTAssertEqual(shell.clientID, "shell")
    XCTAssertEqual(shell.redirectURI, "msauth.app.example.ready://auth", "a redirect belongs to its own client")
  }

  func testNativeEngineUsesOneKeychainServicePerDataFolder() throws {
    let root = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
    XCTAssertNotEqual(XboxAccountAccess.keychainService(root: root),
                      XboxAccountAccess.keychainService(root: root.appendingPathComponent("other")))
    XCTAssertFalse(XboxAccountAccess.keychainService(root: root).contains(root.lastPathComponent))
    try XCTSkipUnless(XboxAccountAccess.isNativeAvailable, "ReadyXbox is not built")
    func code(_ body: () throws -> Void) -> String? {
      do { try body(); return nil } catch { return (error as? XboxFailure)?.code }
    }
    func access(_ information: [String: Any]) -> XboxAccountAccess {
      .native(root: root, configuration: .init(environment: [:], preferences: UserDefaults(suiteName: root.lastPathComponent)!,
                                              information: information))
    }
    let unconfigured = access([:])
    XCTAssertEqual(code { _ = try unconfigured.begin(profile) }, "oauth_configuration_required")
    XCTAssertNoThrow(try unconfigured.signOut(profile))
    let configured = access(["ReadyXboxClientID": "11111111-2222-3333-4444-555555555555"])
    let page = try configured.begin(profile)
    XCTAssertEqual(page.url.host, "login.microsoftonline.com")
    XCTAssertEqual(page.callbackScheme, "msauth.app.ready.launcher")
    XCTAssertEqual(code { _ = try configured.restore(profile, false) { false } }, "not_signed_in")
  }

  func testEmbeddedPageReturnsOnlyTheRegisteredRedirect() throws {
    _ = NSApplication.shared
    func result(_ script: String) throws -> MicrosoftLoginResult? {
      let page = XboxSignInPage(attempt: "a", url: try XCTUnwrap(URL(string: "https://login.microsoftonline.com/")),
                                callbackScheme: "msauth.app.ready.test", expiresIn: 600)
      var answer: MicrosoftLoginResult?
      let login = MicrosoftBrowserLogin(page: page) { answer = $0 }
      defer { login.stop() }
      XCTAssertFalse(login.view.configuration.websiteDataStore.isPersistent)
      login.view.loadHTMLString("<title>Fixture</title><script>\(script)</script>", baseURL: URL(string: "https://fixture.invalid/"))
      let deadline = Date().addingTimeInterval(script.contains("msauth.app.ready.test:") ? 10 : 1.5)
      while answer == nil && Date() < deadline { RunLoop.main.run(until: Date().addingTimeInterval(0.01)) }
      return answer
    }
    XCTAssertEqual(try result("location.href = 'msauth.app.ready.test://auth?code=c&state=s'"),
                   .callback(try XCTUnwrap(URL(string: "msauth.app.ready.test://auth?code=c&state=s"))))
    XCTAssertNil(try result("location.href = 'msauth.app.other://auth?code=c'"))
    XCTAssertNil(try result("""
      const frame = document.createElement('iframe')
      frame.src = 'msauth.app.ready' + '.test://auth?code=c'
      document.documentElement.append(frame)
      """))
  }

  /// Opens the browser for a moment. READY_SIGN_IN_FIXTURE is a local address that redirects to
  /// msauth.app.ready.test://auth?code=c&state=s, as Microsoft's page does.
  func testSystemWindowReturnsTheRedirect() throws {
    guard let address = ProcessInfo.processInfo.environment["READY_SIGN_IN_FIXTURE"].flatMap(URL.init(string:)) else {
      throw XCTSkip("Needs a local page and the person's browser")
    }
    NSApplication.shared.setActivationPolicy(.accessory)
    let window = NSWindow(contentRect: CGRect(x: 0, y: 0, width: 300, height: 200), styleMask: .titled, backing: .buffered, defer: false)
    window.isReleasedWhenClosed = false
    window.makeKeyAndOrderFront(nil)
    defer { window.close() }
    var answer: MicrosoftLoginResult?
    let login = MicrosoftSystemLogin(page: XboxSignInPage(attempt: "a", url: address, callbackScheme: "msauth.app.ready.test",
                                                          expiresIn: 600), window: window) { answer = $0 }
    login.start()
    let deadline = Date().addingTimeInterval(25)
    while answer == nil && Date() < deadline { RunLoop.main.run(until: Date().addingTimeInterval(0.02)) }
    login.stop()
    XCTAssertEqual(answer, .callback(try XCTUnwrap(URL(string: "msauth.app.ready.test://auth?code=c&state=s"))))
  }

  private func makeApp() throws -> (AppDelegate, ReadyWindow, MetalCanvas) {
    _ = NSApplication.shared
    guard let device = MTLCreateSystemDefaultDevice() else { throw XCTSkip("No Metal") }
    let root = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
    let app = AppDelegate(project: root, paths: LauncherPaths(root: root))
    let frame = CGRect(x: 0, y: 0, width: 1240, height: 760)
    let window = ReadyWindow(contentRect: frame, styleMask: .borderless, backing: .buffered, defer: false)
    window.isReleasedWhenClosed = false
    app.window = window
    let canvas = MetalCanvas(frame: frame, device: device, artworkCache: ArtworkCache(directory: nil, networkEnabled: false))
    canvas.setupActive = true
    app.canvas = canvas
    window.contentView = canvas
    return (app, window, canvas)
  }

  func testAccountPageFollowsTheSession() throws {
    let (app, window, canvas) = try makeApp()
    let view = ReadySetupView(canvas: canvas, initial: .init(step: .signIn))
    canvas.addSubview(view)
    view.begin()
    defer { view.stop(); canvas.releaseGraphics(); window.contentView = nil; window.close() }
    let session = session(app.state.activeProfile)
    app.xboxNetwork = session
    let popup = StoreAccountPopup(store: .xbox, appDelegate: app)
    app.activeAccountPopup = popup
    session.onChange = { popup.update(state: $0) }
    session.onAuthentication = { if $0["type"] as? String == "error" { popup.handleAuthEvent($0) } }
    popup.presentInline(in: view, ownsHost: false)
    popup.dismissWhenConnected = false
    func actions() -> [ReadySetupScreen.Action] { settle(); return view.targets.map(\.action) }

    popup.handleAuthEvent(["type": "error", "code": "oauth_configuration_required"])
    XCTAssertEqual(popup.loginMessage, XboxMessages.failure("oauth_configuration_required"))
    XCTAssertEqual(actions(), [.back, .next])
    XCTAssertEqual(popup.submitTitle, loc("Accedi"))

    popup.inlineAction(.next)
    XCTAssertTrue(popup.submitting)
    XCTAssertEqual(actions(), [.back], "only going back while Microsoft's page is open")
    fixture.answer(.unavailable("no_xbox_account"))
    wait("page") { session.signInAttempt != nil }
    session.submit(callback: callback("Aurora"), attempt: try XCTUnwrap(session.signInAttempt))
    wait("connected") { popup.signedIn }
    XCTAssertEqual(popup.loginName, "Aurora")
    XCTAssertEqual(popup.loginMessage, XboxMessages.service(.unavailable("no_xbox_account")))
    XCTAssertEqual(app.onboardingAccountName(.xbox), "Aurora")
    XCTAssertEqual(actions(), [.reconnect, .offline, .signOut, .back], "there is no library to synchronize yet")

    popup.inlineAction(.signOut)
    XCTAssertFalse(popup.signedIn)
    XCTAssertNil(app.onboardingAccountName(.xbox))
    XCTAssertEqual(actions(), [.back, .next])
    settle()
    XCTAssertEqual(fixture.calls.last, "sign_out", "a sign-out does not open the browser again")
    popup.inlineAction(.back)
    XCTAssertNil(view.account)
  }

  func testAnOutageDoesNotAskForANewSignIn() throws {
    let (app, window, canvas) = try makeApp()
    let view = ReadySetupView(canvas: canvas, initial: .init(step: .signIn))
    canvas.addSubview(view)
    view.begin()
    defer { view.stop(); canvas.releaseGraphics(); window.contentView = nil; window.close() }
    fixture.store("Aurora", for: app.state.activeProfile)
    fixture.failRestores(["network_error", "network_error"])
    let session = session(app.state.activeProfile)
    app.xboxNetwork = session
    session.start()
    wait("offline") { session.canReconnect }
    let popup = StoreAccountPopup(store: .xbox, appDelegate: app)
    app.activeAccountPopup = popup
    session.onChange = { popup.update(state: $0) }
    session.onAuthentication = { popup.handleAuthEvent($0) }
    popup.presentInline(in: view, ownsHost: false)
    popup.dismissWhenConnected = false
    session.reconnect()
    popup.beginAuthenticationIfNeeded(state: session.state)
    XCTAssertTrue(popup.onlyBack)
    wait("still offline") { session.canReconnect }
    settle()
    XCTAssertFalse(fixture.calls.contains("begin"), "the browser opened over a valid session")
    XCTAssertEqual(popup.loginMessage, XboxMessages.failure("network_error"))
    XCTAssertEqual(popup.submitTitle, loc("Riconnetti"))
    XCTAssertEqual(view.targets.map(\.action), [.signOut, .back, .next])
    popup.inlineAction(.next)
    wait("connected") { popup.signedIn }
    XCTAssertEqual(popup.loginName, "Aurora")

    fixture.failRestores(["session_expired"])
    popup.inlineAction(.reconnect)
    wait("expired") { !popup.signedIn && !popup.onlyBack }
    XCTAssertEqual(popup.loginMessage, XboxMessages.failure("session_expired"))
    XCTAssertEqual(popup.submitTitle, loc("Accedi"))
    XCTAssertFalse(fixture.calls.contains("begin"))
  }

  func testLibraryOnTheMonitorShowsThePageItself() throws {
    let (app, window, canvas) = try makeApp()
    let view = ReadySetupView(canvas: canvas, initial: .init(step: .signIn))
    canvas.addSubview(view)
    view.begin()
    defer { view.stop(); canvas.releaseGraphics(); window.contentView = nil; window.close() }
    let session = session(app.state.activeProfile)
    app.xboxNetwork = session
    let popup = StoreAccountPopup(store: .xbox, appDelegate: app)
    popup.signsInOnMonitor = { true }
    app.activeAccountPopup = popup
    session.onChange = { popup.update(state: $0) }
    session.onAuthentication = { popup.handleAuthEvent($0) }
    popup.presentInline(in: view, ownsHost: false)
    popup.dismissWhenConnected = false
    popup.requestAuthentication()
    wait("page") { popup.loginBrowser != nil }
    let browser = try XCTUnwrap(popup.loginBrowser)
    browser.stopLoading() // The address does not exist, and its failure would close the page.
    settle()
    XCTAssertTrue(browser.isDescendant(of: view))
    XCTAssertEqual(browser.frame.size, view.browserRect.size)
    XCTAssertEqual(popup.loginHostName, fixture.page.host)
    // Going back closes the page and its attempt.
    popup.requestAuthentication()
    session.cancelAuthentication()
    popup.requestAuthentication()
    wait("new page") { popup.loginBrowser != nil && popup.loginBrowser !== browser }
    XCTAssertNil(browser.superview)
    popup.loginBrowser?.stopLoading()
    popup.loginBrowser?.loadHTMLString("<script>location.href = 'msauth.app.ready.test://auth?code=Aurora'</script>",
                                       baseURL: URL(string: "https://fixture.invalid/"))
    wait("connected") { popup.signedIn }
    XCTAssertNil(popup.loginBrowser)
    XCTAssertEqual(popup.loginName, "Aurora")
  }

  func testSettingsAndExternalDisplayListTheAccount() throws {
    let (app, window, canvas) = try makeApp()
    defer { canvas.releaseGraphics(); window.contentView = nil; window.close() }
    let session = session(app.state.activeProfile)
    app.xboxNetwork = session
    let settings = AccountSettingsView(appDelegate: app)
    XCTAssertEqual(settings.displayContent.stores.map(\.id), ["steam", "epic", "xbox", "gog", "amazon"])
    XCTAssertEqual(settings.displayContent.stores[2].button, loc("Accedi"))
    try signIn(session, as: "Aurora")
    wait("connected") { session.state.online }
    settings.updateCards()
    let card = settings.displayContent.stores[2]
    XCTAssertTrue(card.online)
    XCTAssertEqual(card.status, "● Aurora")
    let projected = String(decoding: try JSONEncoder().encode(settings.displayContent), as: UTF8.self)
    XCTAssertFalse(projected.contains("id-Aurora") || projected.contains("attempt-"))
    for width in [500.0, 700.0] {
      settings.setFrameSize(NSSize(width: width, height: 276))
      settings.layoutSubtreeIfNeeded()
      let cards = settings.subviews.compactMap { $0 as? StoreAccountCardView }
      XCTAssertEqual(cards.count, 5)
      for (index, card) in cards.enumerated() {
        XCTAssertTrue(settings.bounds.contains(card.frame))
        XCTAssertFalse(cards.dropFirst(index + 1).contains { $0.frame.intersects(card.frame) })
      }
    }
    XCTAssertNotNil(PlatformLogos.icon(for: .xbox))
    XCTAssertFalse(PlatformLogos.icon(for: .xbox) === PlatformLogos.epicIcon)
  }

  func testOnboardingOffersXboxWithoutRequiringIt() throws {
    let (_, window, canvas) = try makeApp()
    let view = ReadySetupView(canvas: canvas, initial: .init(step: .accounts, rows: [.account(.steam), .account(.epic), .account(.xbox)]))
    canvas.addSubview(view)
    view.begin()
    defer { view.stop(); canvas.releaseGraphics(); window.contentView = nil; window.close() }
    for compact in [false, true] {
      view.route(scale: compact ? 2 : nil, viewport: compact ? InterfaceScale.minimumPage : nil)
      settle()
      XCTAssertEqual(view.targets.map(\.action), [.account(.steam), .account(.epic), .account(.xbox), .back, .next])
      XCTAssertEqual(view.targets.last?.enabled, true, "no account is required to continue")
      let page = CGRect(origin: .zero, size: compact ? InterfaceScale.minimumPage : ReadySetupView.extent)
      for (index, target) in view.targets.enumerated() {
        XCTAssertTrue(page.contains(target.rect))
        XCTAssertFalse(view.targets.dropFirst(index + 1).contains { $0.rect.intersects(target.rect) })
      }
      XCTAssertEqual(view.targets[1].rect.midX, page.midX, accuracy: 0.5)
      if let output = ProcessInfo.processInfo.environment["READY_SETUP_PREVIEWS"] {
        let sheet = try XCTUnwrap(view.layer?.sublayers?.first { $0.zPosition == 3 }?.contents)
        try NSBitmapImageRep(cgImage: sheet as! CGImage).representation(using: .png, properties: [:])?
          .write(to: URL(fileURLWithPath: output).appendingPathComponent("xbox-accounts\(compact ? "-compact" : "").png"))
      }
    }
    XCTAssertEqual(ReadySetupScreen.Row.account(.xbox, displayName: "Aurora").value, "Aurora")
  }
}
