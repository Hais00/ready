// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore
import WebKit

@objc private protocol ReadyCaptureControl {
  @objc(readyStopDisplayCapture) optional func stopReadyCapture()
  @objc(readyDisplayCaptureActive) optional func isReadyCaptureActive() -> Bool
}

typealias ReadyShareReply = (WKWebView?, NSWindow?) -> Void

/// A display grant belongs to one top-level document in one profile. Its
/// source can be an individual tab or an isolated mirror owned by Ready.
/// The web page never receives an inventory of apps or window identifiers.
@MainActor final class ReadyDisplaySharing: NSObject {
  enum Source {
    case screen
    case game(ReadyShareSurface.Source)
    case tab(WebAppTab, String)

    var title: String {
      switch self {
      case .screen: return loc("Schermo Ready")
      case .game: return loc("Solo il gioco in corso")
      case .tab(let tab, let host): return String(tab.service.title.prefix(44)) + " · " + host
      }
    }
  }

  private weak var app: AppDelegate?
  private weak var requester: WebAppTab?
  private weak var selected: WebAppTab?
  private var grant: UUID?
  private var sheet: UUID?
  private var reply: ReadyShareReply?
  private var surface: ReadyShareSurface?
  private var monitor: Task<Void, Never>?
  private var status: NSStatusItem?
  private var badge: NSButton?
  private(set) var sharing = false

  static func origin(_ url: URL?) -> String? {
    guard let url, let scheme = url.scheme?.lowercased(), let host = url.host?.lowercased(),
          !host.isEmpty, url.user == nil, url.password == nil, scheme == "https" ||
          (scheme == "http" && ["localhost", "127.0.0.1", "[::1]"].contains(host)) else { return nil }
    let port = url.port.flatMap { $0 == (scheme == "https" ? 443 : 80) ? nil : ":\($0)" } ?? ""
    return scheme + "://" + host + port
  }

  func request(app: AppDelegate, tab: WebAppTab, top: String, frame: String,
               candidates: [WebAppTab], reply: @escaping ReadyShareReply) {
    guard grant == nil, !app.dialogs.isPresenting, app.window != nil,
          !app.maintenanceInProgress, !app.permissionRequestInProgress,
          let topSite = Self.origin(URL(string: top)), topSite == Self.origin(tab.view.url),
          let frameSite = Self.origin(URL(string: frame)),
          candidates.contains(where: { $0 === tab }) else { reply(nil, nil); return }
    let id = UUID()
    self.app = app
    requester = tab
    self.reply = reply
    grant = id
    let requesterName = frameSite == topSite ? topSite : topSite + " → " + frameSite
    let sources: [Source] = candidates.compactMap { candidate in
      guard !candidate.loading, let site = Self.origin(candidate.view.url) else { return nil }
      return .tab(candidate, site)
    }
    Task { @MainActor [weak self, weak app] in
      guard let app else { self?.cancel(id); return }
      let game = await ReadyShareSurface.gameSource(app: app)
      guard let self, self.grant == id else { return }
      let options: [Source] = [.screen] + (game.map { [.game($0)] } ?? []) + sources
      self.choose(id, requesterName, options, start: 0)
    }
    monitor = Task { @MainActor [weak self] in
      // Expire before the engine's own pending selection expires.
      let expires = ProcessInfo.processInfo.systemUptime + 75
      var seen = false
      var starting = 0
      while !Task.isCancelled {
        try? await Task.sleep(nanoseconds: 300_000_000)
        guard !Task.isCancelled, let self, self.grant == id else { return }
        guard let app = self.app, let tab = self.requester else { self.cancel(id); return }
        if let sheet = self.sheet, !app.dialogs.isShowing(sheet) { self.cancel(id); return }
        if !self.sharing {
          if ProcessInfo.processInfo.systemUptime >= expires { self.cancel(id); return }
          continue
        }
        if (tab.view as AnyObject).isReadyCaptureActive?() == true { seen = true }
        else {
          starting += 1
          if seen || starting >= 50 { self.cancel(id); return }
        }
        self.placeBadge(app)
      }
    }
  }

  private func choose(_ id: UUID, _ origin: String, _ sources: [Source], start: Int) {
    guard let app, let requester, app.webApps.canRequestDisplay(requester),
          !app.dialogs.isPresenting, grant == id else { cancel(id); return }
    let page = Array(sources.dropFirst(start).prefix(3))
    var actions = page.map { ReadyDialogAction($0.title) }
    if sources.count > 3 { actions.append(.init(loc("Altre sorgenti…"))) }
    actions.append(.init(loc("Annulla"), role: .cancel))
    let info = loc("Schermo Ready include libreria, app e giochi. Scegli una singola app per mostrare solo quella. Audio escluso.")
    sheet = app.dialogs.present(title: loc("Condividi con %1$@", origin), message: info,
                                content: nil, actions: actions) { [weak self] index in
      guard let self, self.grant == id else { return }
      self.sheet = nil
      guard index >= 0 && index < actions.count - 1 else { self.stop(); return }
      if index == page.count {
        let next = start + page.count
        self.choose(id, origin, sources, start: next < sources.count ? next : 0)
        return
      }
      self.confirm(id, origin, page[index])
    }
  }

  private func confirm(_ id: UUID, _ origin: String, _ source: Source) {
    guard let app, grant == id else { cancel(id); return }
    sheet = app.dialogs.present(title: loc("Condividi con %1$@", origin),
      message: loc("Vuoi condividere “%1$@” senza audio?", source.title), content: nil,
      actions: [.init(loc("Condividi")), .init(loc("Annulla"), role: .cancel)]) { [weak self] index in
      guard let self, self.grant == id else { return }
      self.sheet = nil
      guard index == 0 else { self.stop(); return }
      Task { @MainActor [weak self] in await self?.begin(id, source: source, origin: origin) }
    }
  }

  private func begin(_ id: UUID, source: Source, origin: String) async {
    guard grant == id, let app, let requester, app.webApps.canRequestDisplay(requester) else { cancel(id); return }
    var window: NSWindow?
    switch source {
    case .tab(let tab, let site):
      guard app.webApps.owns(tab), !tab.loading, site == Self.origin(tab.view.url) else { stop(); return }
      selected = tab
    case .screen, .game:
      let input: ReadyShareSurface.Source
      if case .game(let game) = source { input = game } else { input = .ready }
      let feed = ReadyShareSurface(app: app, source: input)
      surface = feed
      feed.onStop = { [weak self] in self?.cancel(id) }
      do { window = try await feed.start() }
      catch { cancel(id); return }
    }
    guard grant == id, app.webApps.canRequestDisplay(requester), !app.dialogs.isPresenting,
          let answer = reply else { cancel(id); return }
    reply = nil
    sharing = true
    let status = NSStatusBar.system.statusItem(withLength: NSStatusItem.variableLength)
    self.status = status
    status.button?.title = loc("Interrompi condivisione")
    status.button?.toolTip = origin + " · " + source.title
    status.button?.target = self
    status.button?.action = #selector(stop)
    placeBadge(app)
    app.displayLibraryProbe?.scheduleLibraryRefresh()
    answer(selected?.view, window)
  }

  private func placeBadge(_ app: AppDelegate) {
    guard let host = app.window?.contentView, app.displayLibraryProbe?.rendersLibraryOnMonitor != true else {
      badge?.removeFromSuperview()
      return
    }
    if badge?.superview === host { return }
    badge?.removeFromSuperview()
    let button = NSButton(title: loc("Interrompi condivisione"), target: self, action: #selector(stop))
    button.bezelStyle = .rounded
    button.bezelColor = .systemRed
    button.sizeToFit()
    button.frame.origin = NSPoint(x: max(0, host.bounds.midX - button.frame.width / 2),
                                  y: host.isFlipped ? host.bounds.maxY - button.frame.height - 12 : 12)
    button.autoresizingMask = [.minXMargin, .maxXMargin, host.isFlipped ? .minYMargin : .maxYMargin]
    host.addSubview(button, positioned: .above, relativeTo: nil)
    badge = button
  }

  func invalidate(_ tab: WebAppTab) {
    if requester === tab || selected === tab { stop() }
  }

  private func cancel(_ id: UUID) {
    if grant == id { stop() }
  }

  @objc func stop() {
    guard grant != nil else { return }
    grant = nil
    monitor?.cancel()
    monitor = nil
    if let sheet { app?.dialogs.dismiss(sheet) }
    sheet = nil
    let answer = reply
    reply = nil
    let tab = requester
    requester = nil
    selected = nil
    if sharing, let tab { (tab.view as AnyObject).stopReadyCapture?() }
    sharing = false
    surface?.stop()
    surface = nil
    if let status { NSStatusBar.system.removeStatusItem(status) }
    status = nil
    badge?.removeFromSuperview()
    badge = nil
    app?.displayLibraryProbe?.scheduleLibraryRefresh()
    answer?(nil, nil)
  }
}
