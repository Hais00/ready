// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore
import WebKit

/// Ready has its own menu bar. Dispatch standard editing commands only
/// inside WebKit, including while Qt owns the on-screen pointer.
@MainActor private final class WebAppView: WKWebView {
  weak var owner: WebAppTab?

  @objc(readyChooseDisplayForOrigin:requestingOrigin:completionHandler:)
  func chooseDisplay(_ top: String, requestingOrigin: String, completionHandler: @escaping ReadyShareReply) {
    guard let request = owner?.displayRequest else { completionHandler(nil, nil); return }
    request(top, requestingOrigin, completionHandler)
  }

  override func performKeyEquivalent(with event: NSEvent) -> Bool {
    let modifiers = event.modifierFlags.intersection([.command, .control, .option, .shift])
    if modifiers == .command {
      let action: Selector?
      switch event.charactersIgnoringModifiers?.lowercased() {
      case "a": action = #selector(NSText.selectAll(_:))
      case "c": action = #selector(NSText.copy(_:))
      case "x": action = #selector(NSText.cut(_:))
      case "v": action = #selector(NSText.paste(_:))
      case "r": reload(); return true
      case "[": if canGoBack { goBack() }; return true
      case "]": if canGoForward { goForward() }; return true
      default: action = nil
      }
      if let action, NSApp.sendAction(action, to: nil, from: self) { return true }
    }
    return super.performKeyEquivalent(with: event)
  }
}

/// Only the Ready media content world can post here. Page scripts in the
/// default world cannot see this handler.
@MainActor private final class WebMediaMessages: NSObject, WKScriptMessageHandler {
  weak var tab: WebAppTab?
  func userContentController(_ userContentController: WKUserContentController, didReceive message: WKScriptMessage) {
    guard let tab, message.webView === tab.view, message.world == WebAppTab.mediaWorld,
          let data = message.body as? [String: Any] else { return }
    tab.receiveMedia(data, frame: message.frameInfo)
  }
}

/// The directional input script lives in its own content world.
@MainActor private final class WebSpatialMessages: NSObject, WKScriptMessageHandler {
  weak var tab: WebAppTab?
  func userContentController(_ userContentController: WKUserContentController, didReceive message: WKScriptMessage) {
    guard let tab, message.webView === tab.view, message.world == WebAppTab.spatialWorld,
          let data = message.body as? [String: Any] else { return }
    tab.receiveSpatial(data)
  }
}

/// The text field that has the focus in a page. Top and bottom are parts of the
/// height of the page's view, when the engine knows them.
struct WebTextField: Equatable {
  let kind: OnScreenKeyboard.Field
  let top, bottom: Double?

  init(kind: OnScreenKeyboard.Field, top: Double? = nil, bottom: Double? = nil) {
    self.kind = kind
    let known = top.map { $0.isFinite } == true && bottom.map { $0.isFinite } == true
    self.top = known ? min(1, max(0, top!)) : nil
    self.bottom = known ? min(1, max(self.top!, bottom!)) : nil
  }
}

@MainActor final class WebAppTab: NSObject, WKNavigationDelegate, WKUIDelegate {
  static let mediaWorld = WKContentWorld.world(name: "ReadyMedia")
  static let spatialWorld = WKContentWorld.world(name: "ReadyNavigation")
  let service: ReadyWebApp
  var displayRequest: ((String, String, @escaping ReadyShareReply) -> Void)?
  var displayInvalidated: (() -> Void)?
  let view: WKWebView
  private(set) var remoteVideo: ReadyRemoteVideo?
  let token = UUID().uuidString
  private(set) var playback: WebPlayback?
  private var mediaFrames = WebMediaFrames()
  private var webKitFrames: [String: WKFrameInfo] = [:]
  private let mediaChannel = WebMediaScript.channel()
  private(set) var failure: String?
  private var observations = [NSKeyValueObservation]()
  private var closed = false
  private var lastRequest: URL?
  var location: URL? {
    if failure != nil, let lastRequest { return lastRequest }
    return view.url
  }
  var pageTitle: String { view.title ?? "" }
  var canGoBack: Bool { view.canGoBack }
  var canGoForward: Bool { view.canGoForward }
  var loading: Bool { view.isLoading }
  var changed: (() -> Void)?
  var mediaChanged: (() -> Void)?
  /// The focus is at that end of the page.
  var edge: ((ControllerNavigation.Direction) -> Void)?
  private var spaceActivates = false
  private(set) var field: WebTextField? { didSet { if field != oldValue { fieldChanged?() } } }
  private var fieldFrame = ""
  var fieldChanged: (() -> Void)?
  /// When the controller last pressed something in the page.
  var pressed = -TimeInterval.infinity

  /// The interface's part of the page's zoom. A zoom of the page itself
  /// stays, and both multiply the text before WebKit draws it.
  var interfaceZoom: CGFloat = 1 {
    didSet {
      guard interfaceZoom != oldValue else { return }
      view.pageZoom = (view.pageZoom / oldValue * interfaceZoom * 10_000).rounded() / 10_000
    }
  }

  init(_ service: ReadyWebApp, store: WKWebsiteDataStore) {
    self.service = service
    let config = WKWebViewConfiguration()
    config.websiteDataStore = store
    config.applicationNameForUserAgent = WebDesktopAgent.product
    config.preferences.javaScriptCanOpenWindowsAutomatically = false
    config.mediaTypesRequiringUserActionForPlayback = .video
    // WebKit skips links by default.
    config.preferences.tabFocusesLinks = true
    let media = WebMediaMessages(), spatial = WebSpatialMessages()
    config.userContentController.add(spatial, contentWorld: Self.spatialWorld, name: WebSpatialScript.handler)
    config.userContentController.add(media, contentWorld: Self.mediaWorld, name: WebMediaScript.handler)
    view = WebAppView(frame: CGRect(x: 0, y: 0, width: 1100, height: 680), configuration: config)
    super.init()
    (view as? WebAppView)?.owner = self
    media.tab = self
    spatial.tab = self
    view.navigationDelegate = self
    view.uiDelegate = self
    view.allowsBackForwardNavigationGestures = true
    view.underPageBackgroundColor = NSColor(white: 0.075, alpha: 1)
    view.appearance = NSAppearance(named: .darkAqua)
    view.setAccessibilityLabel(service.title)
    configureScript()
    if ReadyWebKit.available { remoteVideo = ReadyRemoteVideo(view: view) }
    observations = [
      view.observe(\.canGoBack) { [weak self] _, _ in self?.refresh() },
      view.observe(\.canGoForward) { [weak self] _, _ in self?.refresh() },
      view.observe(\.isLoading) { [weak self] _, _ in self?.refresh() },
      view.observe(\.title) { [weak self] _, _ in self?.refresh() },
      view.observe(\.url) { [weak self] _, _ in self?.refresh() },
    ]
  }

  private func configureScript() {
    let controller = view.configuration.userContentController
    controller.removeAllUserScripts()
    controller.addUserScript(WKUserScript(source: WebSpatialScript.isolated, injectionTime: .atDocumentStart,
                                          forMainFrameOnly: false, in: Self.spatialWorld))
    // Every frame of any site: the page-world shim only exchanges DOM
    // events with the observer, which alone can message Ready.
    controller.addUserScript(WKUserScript(source: WebMediaScript.shim(channel: mediaChannel), injectionTime: .atDocumentStart,
                                          forMainFrameOnly: false, in: .page))
    controller.addUserScript(WKUserScript(source: WebMediaScript.isolated(channel: mediaChannel), injectionTime: .atDocumentStart,
                                          forMainFrameOnly: false, in: Self.mediaWorld))
  }

  private nonisolated func refresh() {
    DispatchQueue.main.async { [weak self] in
      guard let self, !self.closed else { return }
      self.changed?()
    }
  }

  func load() {
    failure = nil
    guard service != .browser else { return }
    navigate(service.home)
  }

  func reload() {
    let failed = failure != nil
    failure = nil
    if failed, let lastRequest { navigate(lastRequest); return }
    if view.url != nil, view.reload() != nil { changed?() }
    else if let lastRequest { navigate(lastRequest) }
    else { load() }
  }

  func navigate(_ url: URL) {
    guard !closed, service.allowsNavigation(url) else { return }
    lastRequest = url
    failure = nil
    view.load(URLRequest(url: url))
  }

  func goBack() { view.goBack() }
  func goForward() { view.goForward() }

  var hasOverlay: Bool { Self.menuTracking || view.fullscreenState != .notInFullscreen }
  func closeOverlay() { press(53, 27) }

  /// The controller moves the focus with the keys a keyboard would send, so
  /// the page can use them itself and a press counts as the user's gesture.
  func arrow(_ direction: ControllerNavigation.Direction) {
    switch direction {
    case .left: press(123, NSLeftArrowFunctionKey)
    case .right: press(124, NSRightArrowFunctionKey)
    case .down: press(125, NSDownArrowFunctionKey)
    case .up: press(126, NSUpArrowFunctionKey)
    }
  }
  func activate() {
    pressed = ProcessInfo.processInfo.systemUptime
    if spaceActivates { press(49, 32) }
    else { press(36, 13) }
  }

  /// The on-screen keyboard, as the keys of a real one.
  func keyboard(_ command: OnScreenKeyboard.Command) {
    switch command {
    case .insert(let text): for scalar in text.unicodeScalars { press(scalar == " " ? 49 : 0, Int(scalar.value)) }
    case .deleteBackward: press(51, NSDeleteCharacter)
    case .left: arrow(.left)
    case .right: arrow(.right)
    case .enter: press(36, 13)
    case .close: break
    }
  }

  private func press(_ code: UInt16, _ character: Int) {
    guard !closed, let window = view.window, let scalar = UnicodeScalar(character) else { return }
    let flags: NSEvent.ModifierFlags = code >= 123 ? [.numericPad, .function] : []
    for type in [NSEvent.EventType.keyDown, .keyUp] {
      guard let event = NSEvent.keyEvent(with: type, location: .zero, modifierFlags: flags,
        timestamp: ProcessInfo.processInfo.systemUptime, windowNumber: window.windowNumber, context: nil,
        characters: String(scalar), charactersIgnoringModifiers: String(scalar), isARepeat: false, keyCode: code) else { return }
      if Self.menuTracking { NSApp.postEvent(event, atStart: false) } // an open list reads the application's own queue
      else if type == .keyDown { view.keyDown(with: event) }
      else { view.keyUp(with: event) }
    }
  }
  private static var menuTracking: Bool { RunLoop.current.currentMode == .eventTracking }

  fileprivate func receiveSpatial(_ data: [String: Any]) {
    guard !closed else { return }
    if let space = data["space"] as? Bool { spaceActivates = space }
    if let frame = data["frame"] as? String, let value = data["field"] {
      if let value = value as? [String: Any], let kind = (value["kind"] as? String).flatMap(OnScreenKeyboard.Field.init) {
        fieldFrame = frame
        field = WebTextField(kind: kind, top: value["top"] as? Double, bottom: value["bottom"] as? Double)
      } else if frame == fieldFrame { field = nil }
    }
    if let name = data["edge"] as? String, let direction = ControllerNavigation.Direction(name: name) { edge?(direction) }
    // The focus leaves a frame. The main frame knows what is around it.
    if let name = data["leave"] as? String, ControllerNavigation.Direction(name: name) != nil {
      view.callAsyncJavaScript("globalThis.\(WebSpatialScript.move)?.(direction)", arguments: ["direction": name],
                               in: nil, in: Self.spatialWorld, completionHandler: nil)
    }
  }

  func close() {
    guard !closed else { return }
    closed = true
    remoteVideo?.close()
    displayInvalidated?()
    displayInvalidated = nil
    displayRequest = nil
    observations.removeAll()
    view.navigationDelegate = nil
    view.uiDelegate = nil
    view.configuration.userContentController.removeScriptMessageHandler(forName: WebMediaScript.handler,
                                                                        contentWorld: Self.mediaWorld)
    view.configuration.userContentController.removeScriptMessageHandler(forName: WebSpatialScript.handler,
                                                                        contentWorld: Self.spatialWorld)
    mediaFrames.removeAll()
    webKitFrames.removeAll()
    playback = nil
    view.stopLoading()
    view.pauseAllMediaPlayback(completionHandler: nil)
    view.removeFromSuperview()
    changed = nil
    mediaChanged = nil
    edge = nil
    fieldChanged = nil
  }

  func media(_ action: WebMediaAction) {
    guard playback?.can(action) == true else { return }
    command(action.rawValue, nil)
  }

  func seek(to seconds: Double) {
    guard let playback, playback.seekable, seconds.isFinite else { return }
    command("seek", min(max(0, seconds), playback.duration))
  }

  /// Commands go to the frame that reported the current session, in the
  /// engine and world that reported it.
  private func command(_ name: String, _ argument: Double?) {
    guard !closed, let frame = mediaFrames.current?.frame else { return }
    if let info = webKitFrames[frame] {
      view.callAsyncJavaScript("return globalThis.\(WebMediaScript.command)?.(name, argument)",
                               arguments: ["name": name, "argument": argument.map { $0 as Any } ?? NSNull()],
                               in: info, in: Self.mediaWorld, completionHandler: nil)
    }
  }

  fileprivate func receiveMedia(_ data: [String: Any], frame: WKFrameInfo) {
    guard !closed, let report = WebMediaReport.parse(data) else { return }
    webKitFrames[report.frame] = report.active ? frame : nil
    update(report)
  }

  private func update(_ report: WebMediaReport) {
    mediaFrames.update(report)
    refreshPlayback()
  }

  private func resetMedia() {
    remoteVideo?.reset()
    mediaFrames.removeAll()
    webKitFrames.removeAll()
    refreshPlayback()
  }

  /// The name shown under the title: the saved app, the service or the site.
  var mediaSource: String {
    if service == .browser, let host = location?.host?.lowercased() {
      return host.hasPrefix("www.") ? String(host.dropFirst(4)) : host
    }
    return service.title
  }

  private func refreshPlayback() {
    let next = mediaFrames.current.map { report -> WebPlayback in
      let title = report.title.isEmpty ? (pageTitle.isEmpty ? service.title : String(pageTitle.prefix(200))) : report.title
      var value = WebPlayback(service: service, title: title, artist: report.artist, playing: report.playing,
                              previous: report.previous, next: report.next)
      value.source = mediaSource
      value.album = report.album
      value.seekable = report.seekable
      value.position = report.position
      value.duration = report.duration
      value.rate = report.rate
      value.stamp = report.received.timeIntervalSince1970
      value.video = report.video
      return value
    }
    guard next != playback else { return }
    playback = next
    mediaChanged?()
  }

  func webView(_ webView: WKWebView, decidePolicyFor navigationAction: WKNavigationAction,
               decisionHandler: @escaping (WKNavigationActionPolicy) -> Void) {
    guard let url = navigationAction.request.url else { decisionHandler(.cancel); return }
    if navigationAction.targetFrame?.isMainFrame == false {
      // Login challenges and the player's own subframes stay in WebKit.
      let permitted = ["https", "about", "blob", "data"].contains(url.scheme) || BrowserAddress.allowed(url)
      decisionHandler(permitted ? .allow : .cancel)
    } else if service.allowsNavigation(url) {
      if navigationAction.targetFrame?.isMainFrame == true, BrowserAddress.allowed(url) {
        lastRequest = url
      }
      decisionHandler(.allow)
    } else {
      decisionHandler(.cancel)
    }
  }

  func webView(_ webView: WKWebView, createWebViewWith configuration: WKWebViewConfiguration,
               for navigationAction: WKNavigationAction, windowFeatures: WKWindowFeatures) -> WKWebView? {
    if navigationAction.targetFrame == nil, let url = navigationAction.request.url, service.allowsNavigation(url) {
      webView.load(navigationAction.request)
    }
    return nil
  }

  func webView(_ webView: WKWebView, didStartProvisionalNavigation navigation: WKNavigation!) {
    displayInvalidated?()
    failure = nil
    changed?()
  }

  func webView(_ webView: WKWebView, didCommit navigation: WKNavigation!) {
    resetMedia()
    spaceActivates = false
    changed?()
  }

  func webView(_ webView: WKWebView, didFinish navigation: WKNavigation!) { changed?() }

  func webView(_ webView: WKWebView, didFail navigation: WKNavigation!, withError error: Error) {
    failed(error)
  }
  func webView(_ webView: WKWebView, didFailProvisionalNavigation navigation: WKNavigation!, withError error: Error) {
    failed(error)
  }
  func webViewWebContentProcessDidTerminate(_ webView: WKWebView) {
    displayInvalidated?()
    resetMedia()
    failed(nil)
  }

  private func failed(_ error: Error?) {
    if let error = error as NSError?, error.domain == NSURLErrorDomain && error.code == NSURLErrorCancelled { return }
    failure = loc("Impossibile caricare la pagina. Controlla l’indirizzo o la connessione.")
    changed?()
  }
}
