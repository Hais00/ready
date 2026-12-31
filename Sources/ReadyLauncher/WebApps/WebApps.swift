// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore
import WebKit

@MainActor final class WebApps {
  let displaySharing = ReadyDisplaySharing()
  private let video = ReadyWebVideo()
  private weak var app: AppDelegate?
  private var tabs: [ReadyWebApp: WebAppTab] = [:]
  private var player: ReadyWebApp?
  private var page: WebAppPage?
  private weak var overlayTab: WebAppTab?
  private var shareDialog: UUID?
  private var consumedOverlayKey = false
  /// Set while WebKit draws the last frame of a page that is about to leave.
  private var leaving: UUID?
  private var running: [ReadyWebApp] = []
  private var profile: UUID?
  private var library: WebAppLibrary?
  private var iconLoads: [UUID: Task<Void, Never>] = [:]
  private var iconChain: Task<Void, Never>?
  private var lastAddition: ReadyWebApp?
  private var store: WKWebsiteDataStore?
  private var mediaActivity: [ReadyWebApp: Date] = [:]
  private var mediaPlaying: [ReadyWebApp: Bool] = [:]
  private var pickedSource: ReadyWebApp?
  /// Icons of the sites that play, in memory. One search per host.
  private var hostIcons: [String: (key: String, image: CGImage)] = [:]
  private var iconSearches: Set<String> = []
  private let searchIcon: @Sendable (URL) async -> WebAppIcon?
  private let startPage: @MainActor (WebAppTab) -> Void
  private let dataStore: @MainActor (UUID) -> WKWebsiteDataStore

  init(app: AppDelegate, dataStore: @escaping @MainActor (UUID) -> WKWebsiteDataStore = { WKWebsiteDataStore(forIdentifier: $0) },
       searchIcon: @escaping @Sendable (URL) async -> WebAppIcon? = { await WebAppIconSearch.fetch($0) },
       startPage: @escaping @MainActor (WebAppTab) -> Void = { $0.load() }) {
    self.app = app
    self.dataStore = dataStore
    self.searchIcon = searchIcon
    self.startPage = startPage
  }

  func activateProfile() {
    guard let app, profile != app.state.activeProfile else { return }
    reset()
    profile = app.state.activeProfile
    do {
      library = try WebAppLibrary(paths: app.paths, profile: app.state.activeProfile)
      publish()
      for item in library?.entries ?? [] { loadIcon(item, retrieve: false) }
    } catch { app.canvas?.showErrorNotice(loc("Impossibile leggere le web app del profilo.")) }
  }

  /// Show the cached picture at once, then look for a better one when the
  /// record is missing or stale. Background searches run one at a time, a
  /// few seconds after the profile opens. A new install searches at once.
  private func loadIcon(_ item: InstalledWebApp, retrieve: Bool) {
    guard let library, let profile else { return }
    let path = library.iconURL(item.id)
    let refresh = retrieve || library.iconRecord(item.id)?.needsRefresh() ?? true
    let previous = retrieve ? nil : iconChain
    iconLoads[item.id]?.cancel()
    let load = Task { [weak self] in
      let cached = await Task.detached(priority: .utility) { () -> WebAppIcon? in
        guard let values = try? path.resourceValues(forKeys: [.fileSizeKey, .isRegularFileKey]),
              values.isRegularFile == true, let size = values.fileSize, size <= WebAppIcon.fileLimit,
              let data = try? Data(contentsOf: path) else { return nil }
        return WebAppIcon.decode(data)
      }.value
      guard !Task.isCancelled, let self, self.profile == profile else { return }
      if let cached { self.show(cached, for: item, profile: profile) }
      guard refresh else { self.iconLoads[item.id] = nil; return }
      await previous?.value
      if !retrieve { try? await Task.sleep(nanoseconds: 4_000_000_000) }
      guard !Task.isCancelled, self.profile == profile, self.library?.entries.contains(item) == true else { return }
      let found = await WebAppIconSearch.fetch(item.url)
      guard !Task.isCancelled, self.profile == profile, self.library?.entries.contains(item) == true else { return }
      self.iconLoads[item.id] = nil
      // Never trade a sharp picture for a worse one after a partial outage.
      let better = found.flatMap { $0.pixels >= (cached?.pixels ?? 0) ? $0 : nil }
      do { try self.library?.storeIcon(better, for: item.id) }
      catch { return }
      if let better, better.revision != cached?.revision { self.show(better, for: item, profile: profile) }
    }
    iconLoads[item.id] = load
    if !retrieve && refresh { iconChain = load }
  }

  private func show(_ icon: WebAppIcon, for item: InstalledWebApp, profile: UUID) {
    guard let app, let canvas = app.canvas, app.state.activeProfile == profile,
          library?.entries.contains(item) == true else { return }
    canvas.webAppIcons[item.id] = icon
    canvas.redraw()
    app.displayLibraryProbe?.scheduleLibraryRefresh()
  }

  func resolve(_ id: String) -> ReadyWebApp? {
    if id == ReadyWebApp.browser.rawValue { return .browser }
    return library?.entries.map(ReadyWebApp.installed).first { $0.rawValue == id }
  }

  func handleShortcut(_ event: NSEvent) -> Bool {
    page?.leaveController()
    return page?.shortcut(event) ?? false
  }

  /// Consume the matching key-up even when the first press changed which
  /// surface receives input. Holding the shortcut must only toggle once.
  func handleOverlayKey(_ event: NSEvent) -> Bool {
    guard event.keyCode == 49 else { return false }
    if event.type == .keyUp {
      defer { consumedOverlayKey = false }
      return consumedOverlayKey
    }
    guard event.type == .keyDown else { return false }
    if event.isARepeat { return consumedOverlayKey }
    consumedOverlayKey = HostedGameOverlay.isToggleShortcut(event) && toggleOverlay()
    return consumedOverlayKey
  }

  /// A game keeps its own resume destination. For a standalone web app,
  /// a second press returns from Home to the same live document.
  @discardableResult func toggleOverlay() -> Bool {
    guard let app, let canvas = app.canvas, app.state.activeProfile == profile,
          app.canNavigateInterfaceWhilePlaying, !app.maintenanceInProgress,
          !app.permissionRequestInProgress, app.controlPopover.current == nil,
          NSApp.modalWindow == nil, app.window.attachedSheet == nil else { return false }
    if case .webApp(let service) = canvas.section, let page, page.tab.service == service {
      if app.dialogs.isPresenting {
        guard let shareDialog, app.dialogs.isShowing(shareDialog) else { return true }
        app.dialogs.cancelCurrent()
        guard !app.dialogs.isPresenting else { return true }
      }
      let tab = page.tab
      leaveForHome { [weak self, weak app] in
        guard let self, let app, self.tabs[tab.service] === tab, app.canvas.section == .library else { return }
        if app.session?.running != true && !app.canvas.gameInterfaceMode { self.overlayTab = tab }
      }
      return true
    }
    guard canvas.section == .library, let tab = overlayTab,
          tabs[tab.service] === tab, app.session?.running != true, !canvas.gameInterfaceMode,
          !app.dialogs.isPresenting, !app.pages.isPresenting, app.pendingLaunch == nil else { return false }
    open(tab.service)
    return true
  }

  /// The page on screen, when the controller may use it.
  var controlledPage: WebAppPage? {
    guard let app, case .webApp(let service) = app.canvas.section, app.canNavigateInterfaceWhilePlaying,
          let page, page.tab.service == service, page.window != nil, !page.external || page.isPresented() else { return nil }
    return page
  }

  /// The page whose own text fields the controller can edit.
  var editedTab: WebAppTab? { controlledPage.flatMap { $0.toolbarFocused ? nil : $0.tab } }
  /// Text arrived from the on-screen keyboard: the monitor's copy is old.
  func pageChanged() { page?.capture.wake() }

  /// Web content is not Ready's interface: moving in it makes no sound.
  var controllerInContent: Bool { controlledPage?.toolbarFocused == false }

  func controller(_ action: ControllerNavigation.Action) -> Bool {
    guard let page = controlledPage else { return false }
    let moving: Bool
    if case .move = action { moving = page.toolbarFocused } else { moving = false }
    let used = page.controller(action)
    // The Mac's own route already played it.
    if used && moving && page.external { ReadyInterfaceSounds.play(.movement) }
    return used
  }

  /// One step back: the toolbar, an open list or full-screen element, the
  /// page's history, then Home.
  func controllerBack() {
    if controlledPage?.controllerBack() != true { leaveForHome() }
  }

  /// A trigger reaches the toolbar of a page that uses every arrow itself.
  func controllerToolbar(_ show: Bool) {
    guard let page = controlledPage, page.toolbarFocused != show else { return }
    ReadyInterfaceSounds.play(.movement)
    if show { page.focusToolbar() } else { page.focusPage() }
  }

  func share() {
    guard let app, let page, page.tab.service == .browser, profile == app.state.activeProfile,
          !app.dialogs.isPresenting, !page.tab.loading, page.tab.failure == nil, let current = page.currentURL,
          let url = BrowserAddress.launchURL(current) else { return }
    guard let library else { page.showNotice(loc("Impossibile leggere le web app del profilo.")); return }
    if let existing = library.lookup(url).map(ReadyWebApp.installed) {
      shareDialog = app.dialogs.present(title: existing.title, message: loc("Questa web app è già nella libreria."),
        content: nil, actions: [.init(loc("Apri"), role: .primary), .init(loc("Annulla"), role: .cancel)]) {
          [weak self, weak page] index in
          self?.shareDialog = nil
          guard let self, self.page === page, index == 0 else { return }
          self.open(existing)
        }
      return
    }
    let name = NSTextField(frame: NSRect(x: 0, y: 0, width: 430, height: 32))
    name.identifier = .init("web.install.name")
    name.setAccessibilityLabel(loc("Nome della web app"))
    let title = page.currentTitle
    name.stringValue = InstalledWebApp.title(title.contains("://") ? "" : title, for: url)
    name.placeholderString = url.host
    let targetProfile = app.state.activeProfile
    shareDialog = app.dialogs.present(title: loc("Aggiungi alla libreria"), message: url.host ?? "", content: name,
      actions: [.init(loc("Aggiungi"), role: .primary), .init(loc("Annulla"), role: .cancel)]) {
        [weak self, weak page] index in
        self?.shareDialog = nil
        guard let self, let page, self.page === page,
              self.profile == targetProfile, self.app?.state.activeProfile == targetProfile else { return }
        defer { self.updateRoute() }
        guard index == 0 else { return }
        do {
          guard let saved = try self.library?.install(url, name: name.stringValue) else { return }
          self.lastAddition = .installed(saved)
          self.loadIcon(saved, retrieve: true)
          self.publish()
          page.showNotice(loc("“%1$@” è nella libreria.", saved.name))
        } catch { page.showNotice(loc("Impossibile salvare la web app.")) }
      }
    page.updateRoute()
  }

  func confirmRemoval(_ item: InstalledWebApp) {
    guard let app, profile == app.state.activeProfile, app.canvas.section == .library,
          library?.entries.contains(item) == true, !app.dialogs.isPresenting else { return }
    let targetProfile = app.state.activeProfile
    app.dialogs.present(title: loc("Rimuovi dalla libreria"),
      message: loc("Vuoi rimuovere “%1$@”? I dati del sito resteranno nel profilo.", item.name),
      content: nil, actions: [.init(loc("Rimuovi"), role: .destructive), .init(loc("Annulla"), role: .cancel)]) {
        [weak self, weak app] index in
        guard index == 0, let self, let app, self.profile == targetProfile, app.state.activeProfile == targetProfile else { return }
        do {
          try self.library?.remove(id: item.id)
          self.iconLoads.removeValue(forKey: item.id)?.cancel()
          app.canvas.webAppIcons.removeValue(forKey: item.id)
          self.close(.installed(item))
          if self.lastAddition == .installed(item) { self.lastAddition = nil }
          self.publish()
          app.canvas.selectLibraryItem(ReadyWebApp.browser.dockID, sound: false)
        } catch { app.canvas.showErrorNotice(loc("Impossibile rimuovere la web app.")) }
      }
  }

  func owns(_ tab: WebAppTab) -> Bool {
    guard let app, profile == app.state.activeProfile else { return false }
    return tabs[tab.service] === tab
  }

  func canRequestDisplay(_ tab: WebAppTab) -> Bool {
    guard owns(tab), let page, page.tab === tab, tab.view.window != nil,
          !tab.loading, tab.failure == nil, !NSApp.isHidden else { return false }
    return page.external ? page.isPresented() : app?.canvas?.section == .webApp(tab.service)
  }

  private func makeTab(_ service: ReadyWebApp, profile: UUID) -> WebAppTab {
    let session = store ?? dataStore(profile)
    store = session
    let tab = WebAppTab(service, store: session)
    if let remote = tab.remoteVideo { video.observe(remote) }
    tab.displayInvalidated = { [weak self, weak tab] in
      if let tab { self?.displaySharing.invalidate(tab) }
    }
    tab.displayRequest = { [weak self, weak tab] top, frame, reply in
      guard let self, let app = self.app, let tab, self.canRequestDisplay(tab) else { reply(nil, nil); return }
      self.displaySharing.request(app: app, tab: tab, top: top, frame: frame,
                                  candidates: self.running.compactMap { self.tabs[$0] }, reply: reply)
    }
    tab.fieldChanged = { [weak self, weak tab] in
      if let tab { self?.app?.keyboard.fieldChanged(tab) }
    }
    tab.changed = { [weak self, weak tab] in
      guard let self, let tab, self.page?.tab === tab else { return }
      self.page?.updateRoute()
      self.page?.capture.wake()
      self.publish()
    }
    tab.mediaChanged = { [weak self, weak tab] in
      guard let self, let tab, self.tabs[service] === tab else { return }
      let playing = tab.playback?.playing == true
      if playing && self.mediaPlaying[service] != true { self.mediaActivity[service] = Date() }
      if tab.playback == nil { self.mediaActivity[service] = nil }
      self.mediaPlaying[service] = playing
      self.choosePlayer()
      self.publish()
    }
    tabs[service] = tab
    return tab
  }

  /// Sessions in the order the apps were last opened.
  private var sessions: [WebPlayback] { running.compactMap { tabs[$0]?.playback } }

  private func choosePlayer() {
    if let picked = pickedSource, tabs[picked]?.playback == nil { pickedSource = nil }
    let candidates = sessions.map {
      WebMediaSelection.Candidate(id: $0.service, playing: $0.playing, activity: mediaActivity[$0.service] ?? .distantPast)
    }
    player = WebMediaSelection.choose(candidates, current: player, picked: pickedSource)
  }

  /// The picker selects which session the header controls.
  func selectMediaSource(_ id: String) {
    guard let service = resolve(id), tabs[service]?.playback != nil else { return }
    pickedSource = service
    mediaActivity[service] = Date()
    choosePlayer()
    publish()
  }

  func seekMedia(to seconds: Double) {
    guard let player, let tab = tabs[player] else { return }
    tab.seek(to: seconds)
  }

  /// The icon shown for a session: the saved site's own picture, or the one
  /// the playing site publishes. Each address is searched once per session,
  /// like an installation: no cookies and no disk copy of browsing history.
  private func siteIconKey(_ playback: WebPlayback, canvas: MetalCanvas) -> String? {
    if let id = playback.service.saved?.id, let icon = canvas.webAppIcons[id], icon.pixels >= 32 {
      let key = "site-" + icon.revision
      if canvas.siteIcons[key] == nil { canvas.siteIcons[key] = icon.trimmed() }
      return key
    }
    let page = playback.service == .browser ? tabs[.browser]?.location : playback.service.home
    guard let page, let host = page.host?.lowercased(), let site = URL(string: "/", relativeTo: page)?.absoluteURL,
          BrowserAddress.allowed(site) else { return nil }
    if let known = hostIcons[host] {
      if canvas.siteIcons[known.key] == nil { canvas.siteIcons[known.key] = known.image }
      return known.key
    }
    guard !iconSearches.contains(host), let profile else { return nil }
    if iconSearches.count >= 64 { iconSearches.removeAll() }
    iconSearches.insert(host)
    let searchIcon = self.searchIcon
    Task { [weak self] in
      guard let found = await searchIcon(site), found.pixels >= 32 else { return }
      let image = found.trimmed()
      guard let self, self.profile == profile else { return }
      if self.hostIcons.count >= 32 { self.hostIcons.removeAll() }
      self.hostIcons[host] = ("site-" + found.revision, image)
      self.publish()
    }
    return nil
  }

  func open(_ service: ReadyWebApp) {
    guard let app, !app.gameCloseActive, app.canNavigateInterfaceWhilePlaying,
          !app.maintenanceInProgress, !app.dialogs.isPresenting, !app.permissionRequestInProgress else { return }
    activateProfile()
    updateVideoRoute()
    if let saved = service.saved, library?.entries.contains(saved) != true { return }
    overlayTab = nil
    app.controlPopover.close()
    WebAppPage.interruptHomeReveal(app.canvas)
    if let page, page.tab.service == service, page.window != nil {
      publish()
      page.focusPage(address: service == .browser)
      return
    }
    app.beginPage(.webApp(service))
    let existing = tabs[service]
    let tab = existing ?? makeTab(service, profile: app.state.activeProfile)
    running.removeAll { $0 == service }
    running.insert(service, at: 0)
    let pane = WebAppPage(tab: tab)
    page = pane
    selectCapture(pane)
    pane.isExternal = { [weak app] in app?.displayLibraryProbe?.rendersLibraryOnMonitor == true }
    pane.isPresented = { [weak app, weak pane] in
      guard let app, let pane, app.canvas.section == .webApp(service),
            app.pages.isDisplayingContent(pane), app.displayLibraryProbe?.webVisible == true,
            !app.gameCloseActive, !app.dialogs.isPresenting, !NSApp.isHidden else { return false }
      return true
    }
    pane.send = { [weak app] name in app?.displayLibraryProbe?.webFrame(name) }
    pane.onAction = { [weak self] in self?.perform($0) }
    pane.onShare = { [weak self] in self?.share() }
    pane.onChange = { [weak self] in self?.publish() }
    pane.onDetach = { [weak self, weak pane] in
      guard let self, self.page === pane else { return }
      self.page = nil
      self.publish()
    }
    app.pages.present(title: "", message: "", content: pane, actions: []) { _ in }
    app.pages.layoutCurrentNow()
    if existing == nil { startPage(tab) }
    pane.updateRoute()
    pane.animateEntrance()
    publish()
    if !pane.external && app.window.isVisible { app.ensureReadyLaunchFullscreen() }
    app.displayLibraryProbe?.showWebApp()
    pane.focusPage(address: service == .browser && pane.currentURL == nil)
    app.canvas.refresh()
  }

  private func selectCapture(_ page: WebAppPage) {
    let probe = app?.displayLibraryProbe
    let inventory = probe?.outputInventory
    page.capture.select(socket: probe?.webGPUService?.socket, display: inventory?.activeColor ?? .native,
                        resident: video.resident, mode: inventory?.mode)
  }

  private func updateVideoRoute() {
    let probe = app?.displayLibraryProbe
    video.select(probe?.webGPUService, display: probe?.outputInventory?.activeColor ?? .native)
  }

  func updateRoute() {
    updateVideoRoute()
    if let page { selectCapture(page) }
    guard let page, let app, app.canvas.section == .webApp(page.tab.service) else { return }
    if app.displayLibraryProbe?.rendersLibraryOnMonitor == true, app.displayLibraryProbe?.showingWebApp != true {
      app.displayLibraryProbe?.showWebApp()
    }
    page.updateRoute()
    publish()
  }

  func perform(_ action: WebAppAction) {
    guard let app, app.canNavigateInterfaceWhilePlaying, let page,
          page.model.can(action), app.canvas.section == .webApp(page.tab.service) else { return }
    let tab = page.tab
    switch action {
    case .home: leaveForHome(); return
    case .back: ReadyInterfaceSounds.play(.back); page.goBack()
    case .forward: page.goForward()
    case .reload: page.retry()
    case .browser:
      guard tab.service.saved != nil else { return }
      let url = page.currentURL ?? tab.service.home
      open(.browser)
      if self.page?.tab.service == .browser { self.page?.navigate(url) }
      return
    case .close: close(tab.service); return
    }
    page.capture.wake()
    page.focusPage()
  }

  /// The user's way back: Home shows the page's last frame, blurred. Drawing
  /// it takes WebKit a few milliseconds, with a limit for a busy page. Any
  /// other navigation in the meantime wins.
  func leaveForHome(then: (@MainActor () -> Void)? = nil) {
    guard let app, app.canNavigateInterfaceWhilePlaying, case .webApp(let service) = app.canvas.section,
          let page, page.tab.service == service else { return }
    guard leaving == nil else { return }
    if page.external {
      let outgoing = page.model
      page.copyExternalBackdrop { [weak self, weak app] picture in
        guard let self, let picture, let app, self.running.contains(service) else { return }
        app.canvas.webBackdrops[service] = picture.blurred
        app.displayLibraryProbe?.scheduleLibraryRefresh()
      }
      // The client keeps its mapping of the surface for the transition.
      if outgoing.surface != nil { app.canvas.outgoingWebPage = outgoing }
      returnToHome()
      then?()
      DispatchQueue.main.asyncAfter(deadline: .now() + MetalCanvas.webTransition + 0.3) { [weak app] in
        guard let app, app.canvas?.outgoingWebPage == outgoing else { return }
        app.canvas.outgoingWebPage = nil
        app.displayLibraryProbe?.scheduleLibraryRefresh()
      }
      return
    }
    guard page.canCaptureBackdrop else { returnToHome(); then?(); return }
    let request = UUID()
    leaving = request
    let finish: @MainActor (WebBackdrop?) -> Void = { [weak self, weak page] picture in
      guard let self else { return }
      guard self.leaving == request else {
        // Too late for the transition, still in time for the backdrop.
        if let picture, let canvas = self.app?.canvas, canvas.section != .webApp(service), self.running.contains(service) {
          canvas.webBackdrops[service] = picture.blurred
        }
        return
      }
      self.leaving = nil
      guard let page, self.page === page, self.app?.canvas.section == .webApp(service) else { return }
      self.returnToHome(picture: picture)
      then?()
    }
    page.captureBackdrop(completion: finish)
    DispatchQueue.main.asyncAfter(deadline: .now() + 0.18) { finish(nil) }
  }

  /// Detach the presentation synchronously before another producer takes its
  /// place. The tab and its media session survive a trip to Home.
  func returnToHome(picture: WebBackdrop? = nil) {
    guard let app, app.canNavigateInterfaceWhilePlaying, case .webApp(let service) = app.canvas.section else { return }
    ReadyInterfaceSounds.play(.back)
    let local = page?.external == false && !app.canvas.externalLibraryActive
    dismissForGameHandoff()
    // Select the returning app before the landing path decides whether to
    // attach a running game's controls. This also covers a menu-bar launch.
    app.canvas.showHome(webApp: service == .browser ? lastAddition ?? service : service)
    lastAddition = nil
    app.navigateToLibrary(preservingSelection: true)
    app.displayLibraryProbe?.showLibrary()
    _ = app.window.makeFirstResponder(app.canvas)
    if local {
      app.canvas.returnFromWeb(service, picture: picture)
      if picture == nil { WebAppPage.revealHome(app.canvas) }
    }
    publish()
  }

  func interruptForGameHandoff() {
    page?.interruptEntrance()
    if let canvas = app?.canvas { WebAppPage.interruptHomeReveal(canvas) }
  }

  /// A ready game changes foreground ownership directly. Unlike the Home
  /// command, detaching this producer does not navigate or start a reveal.
  func dismissForGameHandoff() {
    overlayTab = nil
    leaving = nil
    if let shareDialog { app?.dialogs.dismiss(shareDialog); self.shareDialog = nil }
    interruptForGameHandoff()
    let current = page
    page = nil
    current?.stop()
    publish()
  }

  func close(_ service: ReadyWebApp) {
    guard let app, app.state.activeProfile == profile, let tab = tabs[service] else { return }
    if app.canvas.section == .webApp(service) { returnToHome() }
    if overlayTab === tab { overlayTab = nil }
    tabs[service] = nil
    if tabs.isEmpty { video.select(nil) }
    running.removeAll { $0 == service }
    tab.close()
    mediaActivity[service] = nil
    mediaPlaying[service] = nil
    choosePlayer()
    publish()
  }

  func media(_ action: WebMediaAction) {
    guard let player, let tab = tabs[player] else { return }
    tab.media(action)
    page?.capture.wake()
  }

  func useMemory(for surface: String) {
    page?.capture.useMemory(for: surface)
  }

  func displayInput(_ value: String) {
    guard let page, page.external, page.isPresented() else { return }
    let parts = value.split(separator: ",")
    guard parts.count >= 2, parts[0] == page.tab.token else { return }
    if parts[1] == "size", parts.count == 6 {
      let size = parts[2...].compactMap { Double($0) }
      guard size.count == 4 else { return }
      page.setExternalSize(width: size[0], height: size[1], pixels: CGSize(width: size[2], height: size[3]))
    } else {
      page.pointer(parts)
    }
  }

  func consumeKey(_ event: NSEvent) -> Bool {
    handleOverlayKey(event)
  }

  /// The original event stays in AppKit, including text composition and
  /// keyboard shortcuts. The display process only handles pointer geometry.
  func useNativeKeyboard(_ event: NSEvent) -> Bool {
    guard let page, page.external, page.isPresented(), let window = page.window,
          app?.controlPopover.current == nil else { return false }
    if page.editingAddress {
      DispatchQueue.main.async { [weak page] in page?.refreshBar() }
      return true
    }
    guard !page.tab.view.isHidden else { return false }
    if window.firstResponder !== page.tab.view,
       (window.firstResponder as? NSView)?.isDescendant(of: page.tab.view) != true {
      window.makeFirstResponder(page.tab.view)
    }
    page.capture.wake()
    return true
  }

  func reset() {
    displaySharing.stop()
    video.select(nil)
    if let shareDialog { app?.dialogs.dismiss(shareDialog); self.shareDialog = nil }
    overlayTab = nil
    consumedOverlayKey = false
    page?.stop()
    page = nil
    for tab in tabs.values {
      tab.close()
    }
    tabs.removeAll()
    running.removeAll()
    store = nil
    for load in iconLoads.values { load.cancel() }
    iconLoads.removeAll()
    iconChain = nil
    app?.canvas?.webAppIcons.removeAll()
    library = nil
    lastAddition = nil
    profile = nil
    player = nil
    pickedSource = nil
    mediaActivity.removeAll()
    mediaPlaying.removeAll()
    hostIcons.removeAll()
    iconSearches.removeAll()
    app?.canvas?.siteIcons.removeAll()
    publish()
  }

  private func publish() {
    guard let app, let canvas = app.canvas else { return }
    let all = sessions.map { session -> WebPlayback in
      var value = session
      value.icon = siteIconKey(session, canvas: canvas)
      return value
    }
    let playback = all.first { $0.service == player }
    let sources = all.count > 1 ? all.map {
      WebMediaSource(id: $0.service.rawValue, title: $0.title, source: $0.source, icon: $0.icon, symbol: $0.symbol, playing: $0.playing)
    } : []
    // Keep only the pictures that a session still shows.
    let shown = Set(all.compactMap(\.icon))
    for app in canvas.webBackdrops.keys where !running.contains(app) { canvas.webBackdrops[app] = nil }
    for key in canvas.siteIcons.keys where !shown.contains(key) {
      canvas.siteIcons[key] = nil
    }
    var chrome = WebAppChrome(installed: library?.entries ?? [], playback: playback,
                              page: page?.window == nil ? nil : page?.model, running: running)
    chrome.sources = sources
    guard canvas.webApps != chrome else { return }
    canvas.webApps = chrome
    app.displayLibraryProbe?.scheduleLibraryRefresh()
  }
}
