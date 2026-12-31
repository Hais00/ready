// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import ImageIO
import LauncherCore
import Metal
import QuartzCore

private final class CanvasRendererBuildTicket {
  private let lock=NSLock();private var cancelled=false
  var active:Bool{lock.lock();defer{lock.unlock()};return !cancelled}
  func cancel(){lock.lock();cancelled=true;lock.unlock()}
}

enum CanvasSection: Equatable, Sendable {
  case library, game, settings, steamAccount, downloads, profiles, utility, importing
  case webApp(ReadyWebApp)
}

enum CanvasAction {
  case game(String)
  case libraryTab(LibraryTab)
  case libraryItem(String)
  case libraryLetter(String)
  case primaryGame(String)
  /// The open choice of a library: a place by its identity, or its end.
  case installPlace(String)
  case installHere, installBack
  case cancelGameLaunch(String)
  case closeWebApp(ReadyWebApp)
  case removeWebApp(InstalledWebApp)
  case gameOptions(String)
  case webApp(ReadyWebApp)
  case webControl(WebAppAction)
  case media(WebMediaAction)
  /// A fraction of the current track.
  case mediaSeek(Double)
  case mediaSource(String)
  case mediaSources
  case resumeGame(String)
  case store(Store?)
  case profiles, importGame, settings, search, fullscreen, refresh, steamAccount, downloads, audioControls, bluetoothControls, wifiControls, record
}
struct CanvasHit {
  let id: String
  let rect: CGRect
  let action: CanvasAction
  static func place(_ id: String) -> String? { id.hasPrefix("install.") ? String(id.dropFirst(8)) : nil }
}

final class MetalCanvas: NSView, InterfaceRoot {
  let device: MTLDevice
  private var visibilityObserver: NSObjectProtocol?
  private var headerClock: Timer?
  private var backgroundLayer:CAGradientLayer?
  // One fixed tint belongs to the shader, below the artwork and all content.
  // Switching destinations never removes it or animates its opacity.
  static let backdropOpacity: CGFloat = 0.54
  private let backdropShade = CALayer()
  private var shellRenderer:CanvasShellRenderer?
  private let returnRendererBuilder:(MTLDevice)throws->CanvasShellRenderer
  private var rendererBuild:CanvasRendererBuildTicket?,graphicsGeneration=UUID()
  private var chromePreview:CALayer?
  private var returnViewportCompletion:(()->Void)?
  private var launchChromeMotion:CanvasOverlayMotion?,launchChromeToken=UUID(),launchChromePending=false
  private var launchChromeSavedZ:CGFloat=100,launchChromePreviewZ:CGFloat=100,launchChromeSuppressed=false,launchChromeEndpointPending=false
  private var launchInputBlocked:Bool{launchChromePending || launchChromeMotion != nil || launchChromeSuppressed}
  private var overlayMotion:CanvasOverlayMotion?,priorOverlayMotion:CanvasOverlayMotion?,overlayMotionGeneration=UUID()
  private var localMotion: CanvasOverlayMotion?
  private let captions = ReadyHeaderCaptions()
  let sectionPresentation = ReadySectionPresentation()
  private var sectionDestination: LibrarySectionBlend {
    if section == .settings { return .preferences }
    if headerTab == .social { return .friends }
    return .home
  }
  private var usesCaptionLayers: Bool {
    offscreenShellTarget == nil && (section == .library || hasPageToolbar || localMotion?.to == 0)
  }
  var animatesSections: Bool {
    !suspended && !externalLibraryActive && !launchInputBlocked && offscreenShellTarget == nil &&
      window?.isVisible == true && !NSWorkspace.shared.accessibilityDisplayShouldReduceMotion
  }
  private var overlayPreparedCompletion:(()->Void)?,overlayMotionCompletion:(()->Void)?
  var graphicsRestoreSnapshot:(suspended:Bool,rendererReady:Bool,cpuChromeVisible:Bool){(suspended,shellRenderer != nil,chromePreview?.contents != nil)}
  private var displayLink:CADisplayLink?,linkTarget:CanvasDisplayLinkTarget?
  private var renderDirty=false,drawingChrome=false
  private var lastChromeKey="",cachedShellHits=[CanvasHit]()
  private var cachedProfileGames:[Game]?,cachedVisibleGames:[Game]?
  private var catalogRevision=UUID(),preparedCatalog:UUID?,lastViewportCatalog:UUID?
  private var lastViewportIDs = [String]()
  private var lastViewportModels=[Game]()
  var gameplayViewportGames:[Game]{lastViewportModels.isEmpty ? Array(visibleGames.prefix(12)):lastViewportModels}
  private var artworkObserver:NSObjectProtocol?
  private var shellHover=CAShapeLayer(),shellFocus=CAShapeLayer()
  private let tabUnderline = TabUnderline()
  private var cachedTabs: LibraryTabs?
  var headerTabs: LibraryTabs {
    if let cachedTabs, cachedTabs.width == bounds.width { return cachedTabs }
    let layout = LibraryTabs(width:bounds.width)
    cachedTabs = layout
    return layout
  }
  private(set) var renderTicks = 0, chromeRasters = 0
  private let offscreenShellTarget:MTLTexture?
  private var canvasLayer: CAMetalLayer?
  private let art:ArtworkCache
  var artworkCache:ArtworkCache{art}
  var theme: ReadyTheme = .violet {
    didSet {
      colorBackdrop.theme = theme
      if theme != oldValue { redraw(); onHubChange?() }
    }
  }
  var setupActive = false {
    didSet { art.startupActive = setupActive }
  }
  var state = LibraryState.initial() {
    didSet {
      cachedItems = nil
      cachedProfileGames = nil
      cachedVisibleGames = nil
      if oldValue.activeProfile != state.activeProfile {
        lastViewportModels.removeAll()
        libraryCursor = nil
        firstOpenItem = nil
        launchFailures.removeAll()
        libraryTab = .home
        query = ""
        filter = nil
      }
      catalogRevision = UUID()
      installChoice?.validate()
    }
  }
  /// Closes the controls of the header, with their animation if there is time for it.
  var onDismissControls: ((_ animated: Bool) -> Void)?
  var section: CanvasSection = .library {
    didSet {
      guard oldValue != section else { return }
      mediaPickerOpen = false
      changeWebPresentation(from:oldValue, to:section)
      onDismissControls?(true)
      // Drop stale game targets immediately, including a mouse press started
      // before a page change. Keep navigation focus when it still applies.
      pageTitle=nil
      if [.library,.settings,.steamAccount].contains(section) &&
        [.library,.settings,.steamAccount].contains(oldValue) {
        hits = cachedShellHits.filter { LibraryTabs.controls.contains($0.id) && !(section == .settings && isTab($0.id)) }
      } else { hits.removeAll() }
      hoverID = nil; pressedID = nil
      if let id = focusID, !id.hasPrefix("nav.") && !id.hasPrefix("toolbar.") { focusID = nil }
      window?.invalidateCursorRects(for: self)
      installChoice?.validate()
      redraw()
    }
  }
  var filter: Store? { didSet { if oldValue != filter { invalidateCatalogFilter() } } }
  var query = "" { didSet { if oldValue != query { invalidateCatalogFilter() } } }
  private func invalidateCatalogFilter() {
    cachedItems = nil
    cachedVisibleGames = nil
    cachedProfileGames = nil
    libraryCursor = nil
    lastViewportCatalog = nil
    installChoice?.validate()
  }
  var selected = 0 {
    didSet {
      guard selected != oldValue, section == .library, visibleGames.indices.contains(selected) else { return }
      let game = visibleGames[selected]
      libraryCursor = libraryItems.first { $0.gameIndex == selected }?.id
      focusID = navigating ? libraryCursor : nil
      installChoice?.validate()
      if !externalLibraryActive { art.prefetch(game: game) }
      redraw()
    }
  }
  var sessionHasLocalPicture = true
  var gameInterfaceMode=false{didSet{if oldValue != gameInterfaceMode{updateBackgroundLayer();lastChromeKey="";redraw()}}}
  var currentGameName:String?
  var currentGameID:String?
  var message = ""{didSet{if oldValue != message{messageIsError=false}}}
  var messageIsError=false
  var pageTitle:String?
  var runningGames=[ReadyShellRunningGame](){didSet{if oldValue != runningGames{invalidateItems();onHubChange?()}}}
  func showErrorNotice(_ value:String){message=value;messageIsError = !value.isEmpty}
  func showStatus(_ value:String){message=value;messageIsError=false}
  var shellSnapshot:ReadyLegacyBridgeSnapshot{ReadyLegacyBridgeSnapshot.make(section:shellDestination,header:section == .game ? currentGameName:pageTitle,runningGames:runningGames,error:messageIsError ? message:nil)}
  private var shellDestination:ReadyShellDestination{switch section{case .library,.utility,.importing,.webApp:return .library;case .game:return .game;case .steamAccount:return .friends;case .downloads:return .downloads;case .settings:return .settings;case .profiles:return .profiles}}
  var activeDockID: String {
    switch section {
    case .library, .utility: return libraryTab.id
    case .importing: return "nav.import"
    case .webApp(let service): return service.dockID
    case .steamAccount: return "nav.friends"
    case .downloads: return "nav.downloads"
    case .settings: return "nav.settings"
    case .game: return currentGameID.map { "nav.running." + $0 } ?? "nav.library"
    case .profiles: return ""
    }
  }

  var evaluationMode = false
  var steamStatus = "Steam"
  var socialUnreadCount = 0
  /// A screen recording is running.
  var recording = RecordingIndicator() { didSet { if recording != oldValue { redraw() } } }
  private let recordingTimer = RecordingTimer()
  let headerIcons = HeaderToolLayers()
  /// An open panel has the icons and the time over its blur.
  private weak var headerHost: CALayer?
  /// Bluetooth is off or missing: its icon has a bar.
  var bluetoothOff = false { didSet { if bluetoothOff != oldValue { redraw() } } }
  var socialNavigationVisible = false { didSet { if socialNavigationVisible != oldValue { redraw() } } }
  var webAppIcons = [UUID: WebAppIcon]()
  /// Blurred last frames of the open web apps, in memory only.
  var webBackdrops = [ReadyWebApp: CGImage]() { didSet { redraw() } }
  /// The page the external client is dissolving. Input already goes to Home.
  var outgoingWebPage: WebAppPageModel?
  nonisolated static let webTransition = 0.36
  /// Icons of the playing sites, by `WebPlayback.icon` key.
  var siteIcons = [String: CGImage]()
  private let mediaProgress = MediaProgressLayer()
  private var mediaLayout: MediaWidgetLayout?
  /// The source picker below the widget. Closes on any other command.
  var mediaPickerOpen = false {
    didSet {
      guard oldValue != mediaPickerOpen else { return }
      if !mediaPickerOpen, focusID?.hasPrefix("media.source.") == true { focusID = navigating ? "media.sources" : nil }
      lastChromeKey = ""
      redraw()
    }
  }
  var webApps = WebAppChrome() {
    didSet {
      guard oldValue != webApps else { return }
      if webApps.sources.count < 2 { mediaPickerOpen = false }
      if oldValue.running != webApps.running || oldValue.installed != webApps.installed {
        cachedItems = nil
        lastViewportCatalog = nil
        catalogRevision = UUID()
      }
      lastChromeKey = ""
      redraw()
    }
  }
  // The host retains the semantic selection even when the external Qt client
  // is the only renderer. An app has a stable key but no index in the game list.
  private(set) var libraryTab: LibraryTab = .home
  private var libraryCursor: String?
  private var firstOpenItem: String?
  private var cachedItems: [LibraryHubItem]? { didSet { cachedAlphabet = nil } }
  private var cachedAlphabet: LibraryAlphabet?
  private var wheelAmount: CGFloat = 0
  private var lastWheel: TimeInterval = 0
  private lazy var homeScene: LibraryScene = {
    let scene = LibraryScene()
    scene.onArtworkTransitionFinished = { [weak self] in self?.updateColorBackdrop() }
    return scene
  }()
  private weak var backdropOwner: ReadySetupView?
  private(set) lazy var colorBackdrop: CanvasColorBackdrop = {
    let backdrop = CanvasColorBackdrop(device:device,host:self)
    backdrop.theme = theme
    return backdrop
  }()
  var onHubChange: (() -> Void)?
  var onHomeWidgets: (() -> Void)?
  weak var sessionWidgets: GameSessionPageView?
  var onHomeSelection: ((LibraryHubItem?) -> Void)?
  var loadingGameID: String? {
    didSet {
      guard loadingGameID != oldValue else { return }
      if let loadingGameID {
        libraryCursor = "game." + loadingGameID
        firstOpenItem = libraryCursor
      }
      invalidateItems()
      onHubChange?()
    }
  }
  /// By game, until its next launch.
  var launchFailures = [String: String]() {
    didSet {
      guard launchFailures != oldValue else { return }
      invalidateItems()
      onHubChange?()
    }
  }
  var drawsListFocus: Bool { !suspended && !externalLibraryActive && !launchChromeSuppressed }
  var externalLibraryActive = false {
    didSet {
      guard externalLibraryActive != oldValue else { return }
      if externalLibraryActive {
        (window as? ReadyWindow)?.listFocus.clear()
        headerClock?.invalidate()
        headerClock = nil
        localMotion = nil
        sectionPresentation.reset()
        captions.reset()
        headerIcons.reset()
        displayLink?.isPaused = true
        renderDirty = false
        colorBackdrop.stop()
        homeScene.reset()
        canvasLayer?.isHidden = true
        chromePreview?.isHidden = true
        shellFocus.isHidden = true
        shellHover.isHidden = true
        tabUnderline.reset()
        // The real AppKit hierarchy stays available for keyboard focus and
        // metadata projection. Do not composite a duplicate of the Qt scene.
        backgroundLayer?.opacity = 0
      } else {
        if let window = window as? ReadyWindow { window.listFocus.focus(window.firstResponder) }
        backgroundLayer?.opacity = 1
        canvasLayer?.isHidden = launchChromeSuppressed
        chromePreview?.isHidden = launchChromeSuppressed
        lastChromeKey = ""
        redraw()
      }
    }
  }
  var libraryItems: [LibraryHubItem] {
    if let cachedItems { return cachedItems }
    let entries = LibraryHubItem.list(tab: libraryTab, games: visibleGames, running: runningGames,
      open: webApps.running, loading: loadingGameID, failures: launchFailures, preferred: firstOpenItem, query: query, webApps: webApps.installed)
    cachedItems = entries
    return entries
  }
  var librarySelection: Int {
    let list = libraryItems
    if let key = libraryCursor, let index = list.firstIndex(where: { $0.id == key }) { return index }
    return 0
  }
  /// The rows of Browse. Home is a single row without letters.
  var libraryAlphabet: LibraryAlphabet {
    if let cachedAlphabet { return cachedAlphabet }
    let alphabet = LibraryAlphabet(libraryTab == .browse ? libraryItems : [])
    cachedAlphabet = alphabet
    return alphabet
  }
  /// The letters make room while a library is chosen, like the title.
  var showsAlphabet: Bool { section == .library && !libraryAlphabet.rows.isEmpty && installChoice?.isOpen(on: .shelf) != true }
  var libraryLetter: String? { libraryRow?.letter }
  private var libraryRow: LibraryAlphabet.Row? {
    libraryAlphabet.index(at: librarySelection).map { libraryAlphabet.rows[$0] }
  }
  /// The tiles of the current row that are on the screen or close to it.
  var shelfRange: Range<Int> {
    libraryGeometry.range(librarySelection, in: libraryRow?.places ?? 0..<libraryItems.count)
  }
  static let alphabetFocus = "hub.letters"
  static func alphabetHit(_ letter: String) -> String { "hub.letter." + letter }

  /// The bar below the shelf. The row follows at once, and the focus stays.
  func selectLetter(_ letter: String) {
    guard section == .library, let row = libraryAlphabet.rows.first(where: { $0.letter == letter }) else { return }
    let focused = focusID == Self.alphabetFocus
    selectLibraryItem(libraryItems[row.first].id)
    if focused { focusID = Self.alphabetFocus; redraw() }
  }
  private func stepLetter(_ step: Int) {
    let rows = libraryAlphabet.rows
    guard let next = libraryAlphabet.index(at: librarySelection).map({ $0 + step }), rows.indices.contains(next) else { return }
    selectLetter(rows[next].letter)
  }
  /// From the shelf to the bar and back with one button.
  func toggleAlphabet() {
    guard showsAlphabet, interactionEnabled, !launchInputBlocked, !suspended, !externalLibraryActive, !mediaPickerOpen else { return }
    beginNavigation()
    focusID = focusID == Self.alphabetFocus ? selectedLibraryItem?.id : Self.alphabetFocus
    ReadyInterfaceSounds.play(.movement)
    redraw()
  }
  /// A search starts at the beginning of its results.
  func selectFirstLibraryItem() {
    if let first = libraryItems.first { selectLibraryItem(first.id, sound: false) }
  }
  var selectedLibraryItem: LibraryHubItem? {
    let items = libraryItems, index = librarySelection
    return items.indices.contains(index) ? items[index] : nil
  }
  var showingSessionWidgets: Bool {
    guard section == .library, libraryTab == .home, gameInterfaceMode,
          let item = selectedLibraryItem, item.active, let game = item.gameID else { return false }
    return currentGameID == game
  }
  /// Where a game goes, asked in place of its title. It ends by itself when
  /// anything below replaces the game that it was asked for.
  weak var installChoice: InstallChoice?
  private var choosingPlace = false
  func installChoiceChanged(returning: Bool) {
    let choice = installChoice?.content(on: .shelf)
    guard choosingPlace || choice != nil else { return }
    choosingPlace = choice != nil
    if let choice {
      let stops: [InstallChoice.Stop: String] = [.here: "hub.primary", .back: "hub.more"]
      focusID = navigating ? stops[choice.stop] ?? "install.places" : nil
    } else if returning { focusID = navigating ? "hub.primary" : nil }
    else if focusID == "install.places" { focusID = navigating ? selectedLibraryItem?.id : nil }
    pressedID = nil
    redraw()
  }
  private func invalidateItems() {
    cachedItems = nil
    lastViewportCatalog = nil
    lastChromeKey = ""
    installChoice?.validate()
    redraw()
  }
  func showHome(gameID: String?) {
    showHome(item: gameID.map { "game." + $0 })
  }
  func showHome(webApp: ReadyWebApp) { showHome(item: webApp.dockID) }
  private func showHome(item: String?) {
    if let item { firstOpenItem = item }
    filter = nil
    query = ""
    libraryTab = .home
    section = .library
    pageTitle = nil
    libraryCursor = item
    focusID = nil
    invalidateItems()
    if let gameIndex = selectedLibraryItem?.gameIndex { selected = gameIndex }
    onHubChange?()
  }
  func switchLibrary(to tab: LibraryTab, sound: Bool = true) {
    let changed = libraryTab != tab
    libraryTab = tab
    filter = nil
    query = ""
    libraryCursor = nil
    wheelAmount = 0
    invalidateItems()
    if let i = selectedLibraryItem?.gameIndex { selected = i }
    focusID = navigating ? selectedLibraryItem?.id : nil
    if changed && sound { ReadyInterfaceSounds.play(.movement) }
    onHomeSelection?(selectedLibraryItem)
    onHubChange?()
  }
  func selectLibraryItem(_ id: String, sound: Bool = true) {
    guard section == .library, let item = libraryItems.first(where: { $0.id == id }) else { return }
    let changed = selectedLibraryItem?.id != item.id
    libraryCursor = item.id
    if let i = item.gameIndex {
      selected = i
      if !externalLibraryActive, changed { _ = selectedLibraryArtwork() }
    }
    if navigating { focusID = item.id }
    installChoice?.validate()
    if changed && sound { ReadyInterfaceSounds.play(.movement) }
    if changed { onHomeSelection?(item) }
    onHubChange?()
    redraw()
  }
  func selectedLibraryArtwork() -> CGImage? { libraryBackdrop().image }

  /// What belongs behind the selected item. A game shows its wide picture,
  /// and its cover only when no store has a wide one. While that is being
  /// read nothing else stands in for it.
  func libraryBackdrop() -> LibraryBackdrop {
    guard section == .library, !showingSessionWidgets, let item = selectedLibraryItem else { return LibraryBackdrop() }
    if let web = item.web {
      guard webApps.running.contains(web), let image = webBackdrops[web] else { return LibraryBackdrop(id: item.id) }
      return LibraryBackdrop(id: item.id, content: .picture(image, key: nil))
    }
    guard let index = item.gameIndex, visibleGames.indices.contains(index) else { return LibraryBackdrop(id: item.id) }
    art.prepareBackdrops([0, 1, -1].compactMap(game(beside:)))
    let game = visibleGames[index]
    let found = backdrop(of: game, id: item.id) { [weak self] in
      guard let self, self.selectedLibraryItem?.gameIndex == index,
            self.visibleGames.indices.contains(index), self.visibleGames[index].id == game.id else { return }
      self.redraw()
      self.onHubChange?()
    }
    if found.image != nil { art.backdrop = found }
    return found
  }

  /// The pictures of the next steps, as far as they are in memory.
  func adjacentBackdrops(refresh: @escaping () -> Void) -> [LibraryBackdrop] {
    guard section == .library, !showingSessionWidgets, selectedLibraryItem?.gameIndex != nil else { return [] }
    return [1, -1].compactMap(game(beside:)).map { backdrop(of: $0, id: "game." + $0.id, refresh: refresh) }
  }

  private func game(beside step: Int) -> Game? {
    let items = libraryItems, i = librarySelection + step
    guard items.indices.contains(i), let index = items[i].gameIndex, visibleGames.indices.contains(index) else { return nil }
    return visibleGames[index]
  }

  private func backdrop(of game: Game, id: String, refresh: @escaping () -> Void) -> LibraryBackdrop {
    let shown = art.backdrop.id == id && art.backdrop.image != nil ? art.backdrop : nil
    for role in [GameArtwork.Role.banner, .card] {
      if let shown, let key = art.contentKey(gameID: game.id, role: role), key == shown.key { return shown }
      if let image = art.image(for: game, role: role, refresh: refresh) {
        return LibraryBackdrop(id: id, content: .picture(image, key: art.contentKey(gameID: game.id, role: role)))
      }
      if art.expectsImage(gameID: game.id, role: role) { return shown ?? LibraryBackdrop(id: id, content: .waiting) }
    }
    return LibraryBackdrop(id: id)
  }

  private func navigateShelf(_ step: Int) {
    guard !libraryItems.isEmpty else { return }
    let current = librarySelection
    let i = max(0, min(current + step, libraryItems.count - 1))
    if current != i { selectLibraryItem(libraryItems[i].id) }
  }
  private func isTab(_ id:String) -> Bool { HeaderTab.allCases.contains { $0.id == id } }

  /// The tab that is open. Nil on a page that replaces the whole row's meaning.
  var headerTab: HeaderTab? {
    switch section {
    case .library: return HeaderTab(libraryTab)
    case .steamAccount where socialNavigationVisible: return .social
    default: return nil
    }
  }

  var hasPageToolbar: Bool { section == .settings || headerTab == .social }

  /// What the header offers over a page: Social keeps the tabs beside the
  /// tools, Settings puts its own title in their place.
  var pageToolIDs: [String] {
    guard hasPageToolbar, interactionEnabled, !launchInputBlocked, !suspended, !externalLibraryActive else { return [] }
    return headerTargets.filter { section != .settings || !isTab($0) }
  }

  var focusedPageTool: String? {
    guard window?.firstResponder === self, navigating, let focusID, pageToolIDs.contains(focusID) else { return nil }
    return focusID
  }

  @discardableResult func focusPageTool(_ id:String) -> Bool {
    guard pageToolIDs.contains(id), window?.makeFirstResponder(self) == true else { return false }
    beginNavigation()
    if focusID != id { ReadyInterfaceSounds.play(.movement) }
    focusID = id
    redraw()
    return true
  }

  func performPageTool() {
    guard let id = focusedPageTool, let hit = hits.first(where: { $0.id == id }) else { return }
    activate(hit)
  }

  private var headerTargets: [String] {
    if mediaPickerOpen {
      let rows = hits.map(\.id).filter { $0.hasPrefix("media.source.") }
      if !rows.isEmpty { return rows }
    }
    return LibraryTabs.controls.filter { id in hits.contains(where: { $0.id == id }) }
  }
  @discardableResult
  func handleHomeNavigation(_ action: ControllerNavigation.Action) -> Bool {
    guard section == .library, interactionEnabled, !launchInputBlocked, !externalLibraryActive else { return false }
    beginNavigation()
    let buttons = headerTargets
    let head = focusID.flatMap { buttons.firstIndex(of:$0) }
    let below = focusID == "hub.primary" || focusID == "hub.more"
    let letters = focusID == Self.alphabetFocus && showsAlphabet
    func focus(_ id: String?) {
      if focusID != id { ReadyInterfaceSounds.play(.movement) }
      focusID = id
      redraw()
    }
    if mediaPickerOpen {
      // The picker is a short vertical list over the header.
      let rows = buttons.filter { $0.hasPrefix("media.source.") }
      let index = focusID.flatMap { rows.firstIndex(of: $0) }
      switch action {
      case .move(let direction):
        let step = direction == .down || direction == .right ? 1 : -1
        focus(rows.isEmpty ? nil : rows[max(0, min((index ?? -step) + step, rows.count - 1))])
      case .activate:
        if let id = focusID, let hit = hits.first(where: { $0.id == id }) { activate(hit) }
      case .cancel:
        mediaPickerOpen = false
        focus("media.sources")
        ReadyInterfaceSounds.play(.back)
      default: return false
      }
      return true
    }
    if let installChoice, installChoice.isOpen(on: .shelf), installChoice.handle(action) { return true }
    switch action {
    case .previousStore, .nextStore:
      // Home, Browse and Social, in the order of the header.
      let next = action == .nextStore
      if next == (libraryTab == .home) { switchLibrary(to: next ? .browse : .home) }
      else { onAction?(HeaderTab.social.action) }
    case .move(let direction):
      switch direction {
      case .left, .right:
        let step = direction == .right ? 1 : -1
        if let head { focus(buttons[max(0,min(head + step, buttons.count-1))]) }
        else if below { focus(step>0 && selectedLibraryItem?.secondaryAction != nil ? "hub.more" : "hub.primary") }
        else if letters { stepLetter(step) }
        else { navigateShelf(step) }
      case .up:
        if letters { focus("hub.primary") }
        else if below { focus(selectedLibraryItem?.id) }
        else if head == nil { focus(libraryTab.id) }
      case .down:
        if head != nil { focus(selectedLibraryItem?.id ?? "hub.primary") }
        else if showingSessionWidgets { onHomeWidgets?() }
        else if below { if showsAlphabet { focus(Self.alphabetFocus) } }
        else if !letters { focus("hub.primary") }
      }
    case .activate:
      if letters { focus(selectedLibraryItem?.id) }
      else if let id = focusID, head != nil || below,
         let hit = hits.first(where: { $0.id == id }) { activate(hit) }
      else { onAction?(selectedLibraryItem?.primaryAction ?? (query.isEmpty ? .importGame : .search)) }
    case .cancel:
      if head != nil || below || letters { focusID = selectedLibraryItem?.id; redraw() }
      else if !query.isEmpty { query = ""; refresh(); onHubChange?() }
      else if libraryTab == .browse { switchLibrary(to: .home, sound: false) }
      else if gameInterfaceMode, let id = currentGameID { onAction?(.resumeGame(id)) }
      else { navigateShelf(-libraryItems.count) }
      ReadyInterfaceSounds.play(.back)
    case .profiles: return false
    }
    return true
  }
  /// A web app covers the current library immediately for input. Its surface
  /// fades in over the outgoing rail so no intermediate empty page is drawn.
  private func changeWebPresentation(from: CanvasSection, to: CanvasSection) {
    guard !suspended, !externalLibraryActive, !launchInputBlocked, window?.isVisible == true,
          !NSWorkspace.shared.accessibilityDisplayShouldReduceMotion else { localMotion = nil; return }
    let entering: Bool
    switch (from, to) {
    case (.library, .webApp): entering = true
    case (.webApp, .library): entering = false
    default: localMotion = nil; return
    }
    let now = CACurrentMediaTime()
    // The shelf dissolves before the page is legible, and comes back once
    // the page is already soft. The two never read as overlapping text.
    localMotion = CanvasOverlayMotion(from:localMotion?.value(at:now) ?? (entering ? 1 : 0), to:entering ? 0 : 1,
      began:entering ? now : now + 0.3 * Self.webTransition, duration:(entering ? 0.55 : 0.7) * Self.webTransition)
  }

  /// Replace the page with its picture in the same frame, then dissolve it.
  func returnFromWeb(_ service: ReadyWebApp, picture: WebBackdrop?) {
    if let picture {
      webBackdrops[service] = picture.blurred
      if selectedLibraryItem?.web == service, section == .library { homeScene.returnFromWeb(picture.sharp) }
    }
    redraw()
    if window?.isVisible == true { renderDisplayTick() }
  }

  func animateHomeEntrance(start: Double, duration: Double) {
    guard !suspended, !externalLibraryActive, window?.isVisible == true,
          !NSWorkspace.shared.accessibilityDisplayShouldReduceMotion else { return }
    localMotion = CanvasOverlayMotion(from:0, to:1, began:start, duration:duration)
    redraw()
  }

  /// The passive preview has no display link. Prime the same finite set of
  /// visible covers before its capture, without starting a catalogue scan.
  func prepareLibraryArtwork(preview: Bool = false) {
    guard !setupActive, section == .library, !suspended, !externalLibraryActive else { return }
    let items = libraryItems
    let models = items[shelfRange].compactMap { $0.gameIndex }.map { visibleGames[$0] }
    let ids = models.map(\.id)
    if !preview && !gameInterfaceMode && preparedCatalog != catalogRevision {
      preparedCatalog = catalogRevision
      art.prepare(games:visibleGames, visibleGameIDs:ids)
    }
    if lastViewportCatalog != catalogRevision || lastViewportIDs != ids {
      lastViewportCatalog = catalogRevision
      lastViewportIDs = ids
      lastViewportModels = models
      // The next and the previous letter arrive with their covers.
      let near = libraryAlphabet.neighbours(of: librarySelection, length: libraryGeometry.visibleCount)
        .flatMap { items[$0] }.compactMap(\.gameIndex).map { visibleGames[$0] }
      art.prepareViewport(games:models + near, visibleGameIDs:ids, lookAheadGameIDs:near.map(\.id))
    }
    if preview { _ = selectedLibraryArtwork() }
  }

  private func updateLibrarySurface() {
    guard !setupActive else { return }
    prepareLibraryArtwork()
    homeScene.update(parent: backgroundLayer, canvas: self, animate: window?.isVisible == true)
    updateColorBackdrop()
  }
  // Move the existing Metal surface above the settings controls. Reusing the
  // renderer preserves the palette, phase and drawable when an account opens.
  func lendBackdrop(to owner: ReadySetupView) {
    backdropOwner = owner
  }

  func reclaimBackdrop(from owner: ReadySetupView) {
    guard backdropOwner === owner else { return }
    backdropOwner = nil
    colorBackdrop.theme = theme
    updateColorBackdrop()
  }

  private func updateColorBackdrop() {
    // macOS may still composite a shared window without the occlusion
    // flag. Keep the same visibility rule as the account and setup views.
    let visible = !setupActive && !externalLibraryActive && !suspended && !launchChromeSuppressed
      && window?.isVisible == true && window?.isMiniaturized == false
      && !NSApp.isHidden && !isHiddenOrHasHiddenAncestor && offscreenShellTarget == nil
    if case .webApp = section { updateClock(visible:false) }
    else { updateClock(visible:visible) }
    let usesBackdrop = (!showingSessionWidgets || !sessionHasLocalPicture)
      && (section == .library || hasPageToolbar || localMotion?.to == 0)
    let hideShade = !usesBackdrop
    if backdropShade.isHidden != hideShade {
      CATransaction.begin()
      CATransaction.setDisableActions(true)
      backdropShade.isHidden = hideShade
      CATransaction.commit()
    }
    guard backdropOwner == nil else { return }
    let active = visible && usesBackdrop && (sectionPresentation.moving || hasPageToolbar || !homeScene.coversBackdrop)
    colorBackdrop.update(in: backgroundLayer, bounds: bounds, scale: pixelScale ?? 1, visible: active)
  }
  private func updateClock(visible: Bool) {
    guard visible else { headerClock?.invalidate(); headerClock = nil; return }
    guard headerClock == nil else { return }
    let delay = 60.05 - Date().timeIntervalSince1970.truncatingRemainder(dividingBy:60)
    let timer = Timer(timeInterval:delay, repeats:false) { [weak self] _ in
      MainActor.assumeIsolated {
        self?.headerClock = nil
        self?.redraw()
      }
    }
    RunLoop.main.add(timer, forMode:.common)
    headerClock = timer
  }
  private func appendLibraryHits() {
    let layout = libraryGeometry
    let items = libraryItems, current = librarySelection
    // A search without results takes the letters away.
    if focusID == Self.alphabetFocus && !showsAlphabet { focusID = selectedLibraryItem?.id }
    for i in shelfRange {
      let item = items[i]
      let frame = layout.tile(i, selected: current, square: item.square).intersection(bounds)
      if !frame.isEmpty {
        hits.append(.init(id:item.id, rect:frame, action:.libraryItem(item.id)))
      }
    }
    if let choice = installChoice?.content(on: .shelf) {
      let places = InstallChoiceGeometry(shelf: layout)
      let offset = places.offset(choice.focused, count: choice.places.count)
      for (index, place) in choice.places.enumerated() where place.enabled {
        let frame = places.place(index, offset: offset).intersection(bounds)
        if !frame.isEmpty { hits.append(.init(id: "install." + place.id, rect: frame, action: .installPlace(place.id))) }
      }
      if choice.enabled { hits.append(.init(id: "hub.primary", rect: layout.primary, action: .installHere)) }
      hits.append(.init(id: "hub.more", rect: layout.secondary, action: .installBack))
    } else if !showingSessionWidgets {
      hits.append(.init(id:"hub.primary", rect:layout.primary, action:selectedLibraryItem?.primaryAction ?? (query.isEmpty ? .importGame:.search)))
      if let more = selectedLibraryItem?.secondaryAction {
        hits.append(.init(id:"hub.more", rect:layout.secondary, action:more))
      }
      if showsAlphabet {
        let letters = libraryAlphabet.letters, bar = LibraryAlphabetLayout(layout, letters: letters.count)
        for (index, letter) in letters.enumerated() where libraryAlphabet.rows.contains(where: { $0.letter == letter }) {
          hits.append(.init(id: Self.alphabetHit(letter), rect: bar.target(index).offsetBy(dx: bar.frame.minX, dy: bar.frame.minY),
                            action: .libraryLetter(letter)))
        }
      }
    }
  }


  var onAction: ((CanvasAction) -> Void)?
  private var hits = [CanvasHit]()
  private var hoverID: String?
  private var pressedID: String?
  private var focusID: String?
  // Pointer hover never steals the logical rail selection.
  private(set) var navigating = false
  var highlightedGameID: String? {
    guard navigating, section == .library, interactionEnabled, !launchInputBlocked else { return nil }
    if let focusID {
      return focusID.hasPrefix("game.") ? String(focusID.dropFirst(5)) : nil
    }
    return selectedLibraryItem?.gameID
  }

  var hoveredGameID: String? {
    guard !navigating, section == .library, interactionEnabled, !launchInputBlocked,
      onDismissControls == nil, let hoverID, hoverID.hasPrefix("game.") else { return nil }
    return String(hoverID.dropFirst(5))
  }

  func beginNavigation() {
    guard !navigating else { return }
    navigating = true
    pointerLocation = nil
    hoverID = nil
    redraw()
  }

  func pointerInput() {
    guard navigating || focusID != nil else { return }
    navigating = false
    if choosingPlace { installChoice?.stand(at: .places) }
    focusID = nil
    redraw()
  }
  private var pointerLocation: CGPoint?
  private var pointerTracking: NSTrackingArea?
  private var hoverRedrawScheduled = false
  var interactionEnabled = true {
    didSet {
      guard oldValue != interactionEnabled else { return }
      if !interactionEnabled { onDismissControls?(false); installChoice?.validate() }
      hoverID = nil; pressedID = nil
      window?.invalidateCursorRects(for: self)
      redraw()
    }
  }
  private var suspended = false
  var interactionSnapshot: (hover: String?, pressed: String?, focus: String?, hits: [CanvasHit]) { (hoverID, pressedID, focusID, hits) }
  var allocatedTextureBytes:Int{suspended ? 0:(shellRenderer?.allocatedBytes ?? 0)}
  var visibleLibraryIDs: Set<String> { Set(homeScene.visibleIDs) }
  override var acceptsFirstResponder: Bool { interactionEnabled && !suspended && !launchInputBlocked }
  override var isFlipped: Bool { true }
  override func makeBackingLayer()->CALayer{
    let root=CAGradientLayer();root.name="Ready.background"
    root.startPoint=CGPoint(x:0,y:1);root.endPoint=CGPoint(x:1,y:0);return root
  }
  init(frame: NSRect, device: MTLDevice,artworkCache:ArtworkCache=ArtworkCache(),offscreenShellTarget:MTLTexture?=nil,returnRendererBuilder:@escaping(MTLDevice)throws->CanvasShellRenderer={try CanvasShellRenderer(device:$0)}) {
    self.device = device;self.art=artworkCache;self.offscreenShellTarget=offscreenShellTarget;self.returnRendererBuilder=returnRendererBuilder
    super.init(frame: frame)
    wantsLayer = true
    recordingTimer.resized = { [weak self] in self?.redraw() }
    do { try configure() } catch { message = locError(error) }
    artworkObserver=NotificationCenter.default.addObserver(forName:.readyArtworkChanged,object:art,queue:.main){[weak self] note in
      guard let self, let id = note.userInfo?["gameID"] as? String else { return }
      if self.selectedLibraryItem?.gameID == id { self.onHubChange?() }
      self.invalidateGame(id:id)
    }
  }
  required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }
  private func configure(asyncRenderer:Bool=false) throws {
    rendererBuild?.cancel();graphicsGeneration=UUID()
    if !asyncRenderer{shellRenderer=try CanvasShellRenderer(device:device)}
    let l = CAMetalLayer()
    // The diagnostic HUD belongs to the hosted game layer, including after
    // this library layer is recreated on return from a session.
    l.developerHUDProperties = ["mode": "disabled"]
    l.device = device
    l.pixelFormat = .bgra8Unorm
    l.isOpaque = false;l.isHidden=launchChromeSuppressed
    l.framebufferOnly = true
    l.maximumDrawableCount = 2
    l.displaySyncEnabled = true
    l.colorspace = CGColorSpace(name: CGColorSpace.sRGB)
    wantsLayer=false;wantsLayer=true
    guard let background=layer as?CAGradientLayer else{throw NSError(domain:"CanvasBackingLayer",code:1)}
    backgroundLayer=background
    backdropShade.name = "Ready.sectionShade"
    backdropShade.backgroundColor = NSColor.black.cgColor
    backdropShade.opacity = Float(Self.backdropOpacity)
    backdropShade.zPosition = 2
    backdropShade.frame = background.bounds
    backdropShade.autoresizingMask = [.layerWidthSizable,.layerHeightSizable]
    background.addSublayer(backdropShade)
    if externalLibraryActive { background.opacity = 0; l.isHidden = true }
    l.name="Ready.chrome";l.frame=bounds;l.isGeometryFlipped=true;l.zPosition=100;background.addSublayer(l)
    canvasLayer = l
    updateBackgroundLayer()
    for overlay in [shellHover,shellFocus]{overlay.fillColor=NSColor.clear.cgColor;overlay.isHidden=true;overlay.zPosition=101;background.addSublayer(overlay)}
    if asyncRenderer{
      // Rebuild visible UI immediately after confirmed producer exit. Compiling
      // a new Metal library/pipeline must not block the first row of covers or disk reads.
      let preview=CALayer();preview.contentsGravity = .resize;preview.frame=bounds
      preview.opacity=Float(overlayMotionValue(at:CACurrentMediaTime()))
      l.insertSublayer(preview,at:0);chromePreview=preview
      // This pipeline has no profile/game data. Only a new graphics lifecycle
      // can obsolete it; a profile change simply redraws current chrome.
      let ticket=CanvasRendererBuildTicket(),epoch=graphicsGeneration,device=self.device,builder=returnRendererBuilder
      rendererBuild=ticket
      DispatchQueue.global(qos:.userInitiated).async{[weak self]in
        guard ticket.active else{return}
        let result=Result{try builder(device)}
        DispatchQueue.main.async{[weak self]in
          guard let self,ticket.active,!self.suspended,self.graphicsGeneration==epoch else{
            if case .success(let renderer)=result{renderer.stop()};return
          }
          self.rendererBuild=nil
          if case .success(let renderer)=result{self.shellRenderer=renderer;self.lastChromeKey="";self.redraw()}
          // A failed optional Metal rebuild leaves the CPU chrome operational.
        }
      }
    }
  }
  var allProfileGames:[Game]{
    if let cachedProfileGames{return cachedProfileGames}
    // Do not lend an installation or artwork from another profile to a
    // matching title while combining store entries.
    let deduplicated = GameDeduplication.deduplicate(state.games.filter {
      $0.profileIDs?.contains(state.activeProfile) != false
    })
    let result=deduplicated.map{state.configured($0)}.filter{
      (filter == nil || GameDeduplication.stores(for: $0).contains(filter!))
        && (query.isEmpty || $0.title.localizedCaseInsensitiveContains(query) || $0.storeID.localizedCaseInsensitiveContains(query))
    }.sorted{
      let a=LibraryEntryPresentation.lastActivity($0,profile:state.activeProfile) ?? .distantPast,b=LibraryEntryPresentation.lastActivity($1,profile:state.activeProfile) ?? .distantPast
      if a != b{return a>b};let order=LibraryEntryPresentation.title($0).localizedStandardCompare(LibraryEntryPresentation.title($1))
      return order == .orderedSame ? $0.id<$1.id:order == .orderedAscending
    }
    cachedProfileGames=result;return result
  }
  var visibleGames:[Game]{
    if let cachedVisibleGames{return cachedVisibleGames}
    let result=allProfileGames.filter{!LibraryEntryPresentation.isOtherContent($0)}
    cachedVisibleGames=result;return result
  }
  override func viewDidMoveToWindow() {
    super.viewDidMoveToWindow()
    window?.acceptsMouseMovedEvents = true
    updateTrackingAreas()
    if let observer = visibilityObserver { NotificationCenter.default.removeObserver(observer); visibilityObserver = nil }
    if let window {
      visibilityObserver = NotificationCenter.default.addObserver(forName: NSWindow.didChangeOcclusionStateNotification,
        object: window, queue: .main) { [weak self] _ in
          MainActor.assumeIsolated { self?.updateColorBackdrop(); self?.redraw() }
        }
      redraw()
    } else { displayLink?.isPaused = true; updateClock(visible:false); colorBackdrop.stop() }
  }
  override func updateTrackingAreas() {
    if let pointerTracking { removeTrackingArea(pointerTracking) }
    let tracking = NSTrackingArea(rect: bounds, options: [.mouseMoved, .mouseEnteredAndExited, .activeInKeyWindow, .inVisibleRect, .enabledDuringMouseDrag], owner: self, userInfo: nil)
    addTrackingArea(tracking); pointerTracking = tracking
    super.updateTrackingAreas()
  }
  override func resetCursorRects() {
    super.resetCursorRects()
    guard interactionEnabled && !suspended && !launchInputBlocked else { return }
    for hit in hits {
      let rect = hit.rect.intersection(bounds)
      guard !rect.isNull, !rect.isEmpty,
        rect.minX.isFinite, rect.minY.isFinite, rect.width.isFinite, rect.height.isFinite
      else { continue }
      addCursorRect(rect, cursor: .pointingHand)
    }
  }
  override func becomeFirstResponder() -> Bool { redraw(); return true }
  override func resignFirstResponder() -> Bool { pressedID = nil; redraw(); return true }
  private func hit(at point: CGPoint) -> CanvasHit? {
    guard interactionEnabled && !suspended && !launchInputBlocked else { return nil }
    return hits.last { $0.rect.contains(point) }
  }
  func updatePointer(_ event: NSEvent) {
    pointerInput()
    let point = convert(event.locationInWindow, from: nil)
    pointerLocation = point
    let next = hit(at: point)?.id
    if next != hoverID {
      if next != nil, event.type == .mouseMoved, !externalLibraryActive { ReadyInterfaceSounds.play(.movement) }
      hoverID = next
      redraw()
    } else if tabUnderline.crossingGap && !headerTabs.containsPointer(point,hits:hits) {
      redraw()
    }
  }
  override func mouseMoved(with event: NSEvent) { updatePointer(event) }
  override func mouseEntered(with event: NSEvent) { updatePointer(event) }
  override func mouseDragged(with event: NSEvent) { updatePointer(event) }
  override func mouseExited(with event: NSEvent) {
    pointerLocation = nil
    if hoverID != nil || tabUnderline.crossingGap { hoverID = nil; redraw() }
  }
  private func registerHit(_ rect: CGRect, hitRect: CGRect? = nil, id: String, action: CanvasAction) {
    hits.append(.init(id: id, rect: hitRect ?? rect, action: action))
    guard interactionEnabled,!launchInputBlocked,!drawingChrome else { return }
    guard !LibraryTabs.controls.contains(id) else { return }
    if !navigating && hoverID == id && id != activeDockID && onDismissControls == nil {
      round(rect, color(pressedID == id ? 0x000000 : 0xffffff, pressedID == id ? 0.18 : 0.065))
      let border = NSBezierPath(roundedRect: rect.insetBy(dx: 0.75, dy: 0.75), xRadius: 12, yRadius: 12)
      color(0xffffff, pressedID == id ? 0.5 : 0.28).setStroke(); border.lineWidth = 1.5; border.stroke()
    }
    if navigating && focusID == id && id != activeDockID && !id.hasPrefix("game.") && window?.isKeyWindow == true && window?.firstResponder === self {
      let border = NSBezierPath(roundedRect: rect.insetBy(dx: -3, dy: -3), xRadius: 14, yRadius: 14)
      NSColor.white.setStroke(); border.lineWidth = 2; border.stroke()
    }
  }
  private func activate(_ hit: CanvasHit) {
    if case .mediaSources = hit.action {} else { mediaPickerOpen = false }
    switch hit.action {
    case .libraryItem(let id):
      guard section == .library else { return }
      if selectedLibraryItem?.id != id { selectLibraryItem(id); return }
      if let installChoice, installChoice.isOpen(on: .shelf) { onAction?(.installBack); return }
      if let item = selectedLibraryItem { onAction?(item.primaryAction) }
      return
    case .libraryLetter(let letter): selectLetter(letter); return
    case .game, .gameOptions: guard section == .library else { return }
    default: break
    }
    focusID = navigating ? hit.id : nil
    if case .game(let id) = hit.action, let index = visibleGames.firstIndex(where: { $0.id == id }) {
      selected = index
      art.prefetch(game: visibleGames[index])
    }
    onAction?(hit.action)
  }
  /// The user's size, and the part of it that this window can hold.
  var interfaceFactor = 1.0 { didSet { if oldValue != interfaceFactor { fitInterface() } } }
  private(set) var interfaceScale: CGFloat = 1
  var libraryGeometry: LibraryGeometry { LibraryGeometry(size: bounds.size, factor: interfaceScale) }

  override func setFrameSize(_ size: NSSize) {
    super.setFrameSize(size)
    fitInterface()
  }

  /// The frame stays in the window's points. The bounds are Ready points, so
  /// AppKit converts every page, popover, click and cursor on its own.
  private func fitInterface() {
    guard frame.width > 0, frame.height > 0 else { return }
    let scale = InterfaceScale.fitting(interfaceFactor, in: frame.size)
    guard scale != interfaceScale || scale != 1 else { return }
    interfaceScale = scale
    setInterfaceBounds(scale)
  }

  override func layout() {
    super.layout()
    canvasLayer?.frame=bounds
    updateColorBackdrop()
    redraw()
  }
  func refresh() {
    selected = min(selected, max(visibleGames.count - 1, 0))
    redraw()
  }
  deinit{headerClock?.invalidate();displayLink?.invalidate();if let artworkObserver{NotificationCenter.default.removeObserver(artworkObserver)};if let visibilityObserver{NotificationCenter.default.removeObserver(visibilityObserver)}}
  func releaseGraphics(){
    (window as? ReadyWindow)?.listFocus.clear()
    updateClock(visible:false)
    localMotion = nil
    backdropShade.removeFromSuperlayer()
    colorBackdrop.stop(); homeScene.reset(); tabUnderline.reset(); mediaProgress.reset(); recordingTimer.reset(); headerIcons.reset(); captions.reset(); sectionPresentation.reset()
    onDismissControls?(false)
    let launchOwnedChrome=launchInputBlocked
    resetLaunchChrome(hidden:false,redraw:false)
    if launchOwnedChrome{
      overlayMotion=nil;priorOverlayMotion=nil;overlayMotionGeneration=UUID();overlayPreparedCompletion=nil;overlayMotionCompletion=nil
    }else{cancelOverlayChromeMotion()}
    rendererBuild?.cancel();rendererBuild=nil;graphicsGeneration=UUID();returnViewportCompletion=nil
    suspended=true;renderDirty=false;displayLink?.invalidate();displayLink=nil;linkTarget=nil
    shellRenderer?.stop();shellRenderer=nil;chromePreview?.contents=nil;chromePreview?.removeFromSuperlayer();chromePreview=nil;canvasLayer?.device=nil;canvasLayer?.removeFromSuperlayer();canvasLayer=nil;backgroundLayer=nil;wantsLayer=false
    lastChromeKey="";cachedShellHits=[];art.purge();hits=[];hoverID=nil;pressedID=nil;window?.invalidateCursorRects(for:self)
    preparedCatalog=nil;lastViewportCatalog=nil;lastViewportIDs=[]
  }
  func resumeGraphics(){if launchChromeSuppressed{launchChromeSuppressed=false;canvasLayer?.isHidden=false;chromePreview?.isHidden=false};if suspended{suspended=false;try?configure(asyncRenderer:true)};redraw()}
  func prepareOverlayChrome(completion:@escaping()->Void){
    overlayMotion=CanvasOverlayMotion(from:0,to:0,began:0,duration:0);priorOverlayMotion=nil;overlayMotionGeneration=UUID()
    overlayPreparedCompletion=completion;overlayMotionCompletion=nil;interactionEnabled=false
    chromePreview?.opacity=0;for child in subviews{child.alphaValue=0};redraw()
  }
  func animateOverlayChrome(start:Double,from:Double,to:Double,duration:Double,completion:@escaping()->Void){
    if let current=overlayMotion,CACurrentMediaTime()>=current.began{priorOverlayMotion=current}
    overlayMotion=CanvasOverlayMotion(from:from,to:to,began:start,duration:duration);overlayMotionGeneration=UUID()
    overlayMotionCompletion=completion;interactionEnabled=false;redraw()
  }
  func cancelOverlayChromeMotion(){
    overlayMotion=nil;priorOverlayMotion=nil;overlayMotionGeneration=UUID();overlayPreparedCompletion=nil;overlayMotionCompletion=nil
    chromePreview?.opacity=1;for child in subviews{child.alphaValue=1}
  }
  /// Launch owns only the already cached chrome layer. It never changes the
  /// opacity/geometry of pages, the real hero, or any other AppKit subview.
  func prepareLaunchChrome(){
    guard !suspended,!launchInputBlocked else{return}
    launchChromePending=true;launchChromeSavedZ=canvasLayer?.zPosition ?? 100;launchChromePreviewZ=chromePreview?.zPosition ?? 100
    // The source banner now extends underneath the header. Preserve its cached
    // chrome above the mounted hero even before the first animation tick.
    let cached=(shellRenderer?.allocatedBytes ?? 0)>0
    CATransaction.begin();CATransaction.setDisableActions(true)
    canvasLayer?.zPosition=cached ? 300:launchChromeSavedZ;chromePreview?.zPosition=cached ? 300:launchChromePreviewZ
    CATransaction.commit()
    shellHover.isHidden=true;shellFocus.isHidden=true;hoverID=nil;pressedID=nil;window?.invalidateCursorRects(for:self)
  }
  func prepareReturnChrome(){
    guard !suspended else{return}
    prepareLaunchChrome();launchChromePending=true;launchChromeSuppressed=true
    // Warm hidden chrome with a transparent endpoint. Revealing a previously
    // full drawable before the first inverse GPU frame would flash the bars.
    launchChromeMotion=CanvasOverlayMotion(from:0,to:0,began:CACurrentMediaTime(),duration:0)
    launchChromeToken=UUID();launchChromeEndpointPending=true
    canvasLayer?.isHidden=true;chromePreview?.isHidden=true;redraw()
  }
  func beginReturnChromeMotion(start:Double,duration:Double=0.32){
    guard !suspended else{return}
    let from=launchChromeMotion?.value(at:start) ?? (launchChromeSuppressed ? 0:1)
    launchChromePending=false;launchChromeSuppressed=false;launchChromeToken=UUID();launchChromeEndpointPending=true
    launchChromeMotion=CanvasOverlayMotion(from:from,to:1,began:start,duration:duration)
    canvasLayer?.isHidden=false;chromePreview?.isHidden=false;canvasLayer?.zPosition=300;chromePreview?.zPosition=300
    redraw()
  }
  func beginLaunchChromeMotion(start:Double,duration:Double=0.32){
    guard !suspended else{return}
    localMotion = nil
    if !launchChromePending && launchChromeMotion==nil && !launchChromeSuppressed{launchChromeSavedZ=canvasLayer?.zPosition ?? 100;launchChromePreviewZ=chromePreview?.zPosition ?? 100}
    let from=launchChromeMotion?.value(at:start) ?? (launchChromeSuppressed ? 0:1)
    launchChromePending=false;launchChromeToken=UUID();launchChromeSuppressed=false;launchChromeEndpointPending=true
    launchChromeMotion=CanvasOverlayMotion(from:from,to:0,began:start,duration:duration)
    canvasLayer?.isHidden=false
    // A cold optional renderer must not leave its CPU preview above the full
    // hero. The normal cached-GPU path alone lifts bars for their slide-out.
    let cached=(shellRenderer?.allocatedBytes ?? 0)>0
    CATransaction.begin();CATransaction.setDisableActions(true)
    canvasLayer?.zPosition=cached ? 300:launchChromeSavedZ;chromePreview?.zPosition=cached ? 300:launchChromePreviewZ
    CATransaction.commit()
    shellHover.isHidden=true;shellFocus.isHidden=true;hoverID=nil;pressedID=nil;window?.invalidateCursorRects(for:self);redraw()
  }
  func finishLaunchChrome(restoring:Bool,animated:Bool=false){
    guard launchInputBlocked else{return}
    if !restoring{resetLaunchChrome(hidden:true,redraw:false);renderDirty=false;displayLink?.isPaused=true;return}
    guard !suspended else{resetLaunchChrome(hidden:false,redraw:false);return}
    guard (shellRenderer?.allocatedBytes ?? 0)>0 else{resetLaunchChrome(hidden:false,redraw:true);return}
    let now=CACurrentMediaTime(),from=launchChromeMotion?.value(at:now) ?? (launchChromePending ? 1:0)
    launchChromePending=false
    launchChromeSuppressed=false;canvasLayer?.isHidden=false;chromePreview?.isHidden=false
    if animated,from<0.999{
      launchChromeToken=UUID();launchChromeEndpointPending=true;launchChromeMotion=CanvasOverlayMotion(from:from,to:1,began:now,duration:0.32)
      canvasLayer?.zPosition=300;chromePreview?.zPosition=300;lastChromeKey="";redraw()
    }else{resetLaunchChrome(hidden:false,redraw:true)}
  }
  private func resetLaunchChrome(hidden:Bool,redraw shouldRedraw:Bool){
    launchChromePending=false;launchChromeToken=UUID();launchChromeMotion=nil;launchChromeSuppressed=hidden;launchChromeEndpointPending=false
    canvasLayer?.zPosition=launchChromeSavedZ;chromePreview?.zPosition=launchChromePreviewZ
    canvasLayer?.isHidden=hidden;chromePreview?.isHidden=hidden
    if hidden { captions.reset(); sectionPresentation.reset(); tabUnderline.reset(); mediaProgress.reset(); recordingTimer.reset(); headerIcons.reset(); (window as? ReadyWindow)?.listFocus.clear() }
    window?.invalidateCursorRects(for:self)
    if shouldRedraw{redraw()}
  }
  private func launchChromePresented(token:UUID,at time:Double){
    guard token==launchChromeToken,let motion=launchChromeMotion else{return}
    chromePreview?.contents=nil;chromePreview?.removeFromSuperlayer();chromePreview=nil
    guard time>=motion.began+motion.duration else{return}
    if motion.to==0{launchChromeEndpointPending=false;canvasLayer?.zPosition=launchChromeSavedZ;chromePreview?.zPosition=launchChromePreviewZ}
    else{resetLaunchChrome(hidden:false,redraw:true)}
  }
  var launchChromeSnapshot:(active:Bool,hidden:Bool,progress:Double,start:Double,duration:Double,z:CGFloat,inputEnabled:Bool,layer:ObjectIdentifier?){
    (launchChromeMotion != nil,launchChromeSuppressed || launchChromeMotion?.value(at:CACurrentMediaTime())==0,launchChromeMotion?.value(at:CACurrentMediaTime()) ?? (launchChromeSuppressed ? 0:1),launchChromeMotion?.began ?? 0,launchChromeMotion?.duration ?? 0,canvasLayer?.zPosition ?? 0,interactionEnabled && !suspended && !launchInputBlocked,canvasLayer.map(ObjectIdentifier.init))
  }
  private func motionNeedsFrames(at time:Double)->Bool{
    if localMotion != nil || sectionPresentation.moving || recordingTimer.moving { return true }
    if let motion=launchChromeMotion{return time<motion.began+motion.duration || (launchChromeEndpointPending && shellRenderer != nil)}
    guard let motion=overlayMotion else{return false}
    return time<motion.began+motion.duration || overlayMotionCompletion != nil
  }
  private func overlayMotionValue(at time:Double)->Double{
    guard let motion=overlayMotion else{return 1}
    if time<motion.began,let prior=priorOverlayMotion{return prior.value(at:time)}
    return motion.value(at:time)
  }
  private func overlayChromePresented(generation:UUID,endpoint:Bool){
    if let ready=overlayPreparedCompletion{overlayPreparedCompletion=nil;ready()}
    guard overlayMotionGeneration==generation,endpoint,let done=overlayMotionCompletion else{return}
    overlayMotionCompletion=nil;done()
  }
  /// Opening the real library during play restores only the visible indexed
  /// cards. Do not let an earlier gameplay purge leave viewport demand stale.
  func restoreInterfaceLibraryArtwork(){
    guard gameInterfaceMode,!suspended,section == .library else{return}
    art.resumeForGameInterface()
    let items = libraryItems
    let games=items[shelfRange].compactMap { $0.gameIndex }.map { visibleGames[$0] },epoch=graphicsGeneration
    lastViewportCatalog=nil;lastViewportIDs=[]
    art.restoreFirstViewport(games:games){[weak self]in
      guard let self,!self.suspended,self.gameInterfaceMode,self.graphicsGeneration==epoch else{return}
      self.redraw()
    }
  }
  /// Called after the return's priority disk reads. Only visible card stamps
  /// must commit before unrelated catalog/artwork maintenance can resume.
  func restoreVisibleLibrary(completion:@escaping()->Void){
    guard !suspended, !externalLibraryActive else { completion(); return }
    returnViewportCompletion=completion;redraw();renderDisplayTick()
  }
  private func visibleLibraryRestored(){
    guard let completion=returnViewportCompletion else{return};returnViewportCompletion=nil
    CATransaction.flush()
    let epoch=graphicsGeneration
    DispatchQueue.main.async{[weak self]in guard let self,!self.suspended,self.graphicsGeneration==epoch else{return};completion()}
  }
  /// Input only requests a display tick. It never rasterizes/uploads a canvas.
  func redraw(){
    guard !suspended, !externalLibraryActive else{return};renderDirty=true
    guard window != nil else{return}
    if displayLink==nil{let target=CanvasDisplayLinkTarget();target.canvas=self;let link=self.displayLink(target:target,selector:#selector(CanvasDisplayLinkTarget.tick(_:)));link.add(to:.main,forMode:.common);link.isPaused=true;displayLink=link;linkTarget=target}
    displayLink?.isPaused=false
  }
  func invalidateGame(id:String){
    guard !suspended, !externalLibraryActive, selectedLibraryItem?.gameID == id || lastViewportIDs.contains(id) else { return }
    redraw()
  }
  private func rebuildInteractiveHits(){
    hits = section == .settings ? cachedShellHits.filter { !isTab($0.id) } : cachedShellHits
    if section == .library { appendLibraryHits() }
    hoverID = pointerLocation.flatMap { hit(at: $0)?.id }
    window?.invalidateCursorRects(for: self)
  }
  private func chromeKey()->String{
    let minute=Int(Date().timeIntervalSince1970/60)
    // The title lives on its own layers. Reuse the identical toolbar and
    // its hit geometry while moving between the library and settings.
    let shared = usesCaptionLayers && query.isEmpty && localMotion == nil
    let page = shared ? "library" : String(describing:section)
    return [String(describing:bounds.size),page,query,shared ? "" : activeDockID + (headerTab?.id ?? ""),state.activeProfile.uuidString,messageIsError ? message:"",shared ? "" : (pageTitle ?? ""),runningGames.map{$0.id+":"+$0.title}.joined(separator:"|"),steamStatus,String(socialUnreadCount),recordingTimer.shown ? "timer \(headerTools.player ? recordingTimer.room : 0) \(recording.clock()?.count ?? 0)" : String(recording.enabled),String(bluetoothOff),String(evaluationMode),String(gameInterfaceMode),currentGameName ?? "",String(minute)].joined(separator:"|_|")
  }
  /// Called by CADisplayLink on Main. Hidden fixtures call this same entry point.
  func renderDisplayTick(){
    let clock=CACurrentMediaTime()
    if let motion = localMotion, clock >= motion.began + motion.duration {
      localMotion = nil
      renderDirty = true
    }
    let timerMoved = recordingTimer.moving
    if recordingTimer.follow(recording, header:headerTools, at:clock, animate:window?.isVisible == true && offscreenShellTarget == nil && !launchInputBlocked,
                             still:NSWorkspace.shared.accessibilityDisplayShouldReduceMotion) { renderDirty = true }
    // The media widget makes room frame by frame.
    if (timerMoved || recordingTimer.moving) && headerTools.player { renderDirty = true }
    let contentDirty = renderDirty
    guard !suspended,!externalLibraryActive,(contentDirty || motionNeedsFrames(at:clock)),bounds.width>100,bounds.height>100 else{displayLink?.isPaused=true;return}
    renderDirty=false;renderTicks+=1
    let progress = launchChromeMotion?.value(at:clock) ?? localMotion?.value(at:clock) ?? overlayMotionValue(at:clock)
    let wasMoving = sectionPresentation.moving
    sectionPresentation.present(sectionDestination,at:clock,
      animate:animatesSections && (section == .library || hasPageToolbar))
    let levels = sectionPresentation.current
    if usesCaptionLayers, !launchChromeSuppressed, let backgroundLayer {
      captions.present(in:backgroundLayer,canvas:self,levels:levels,chrome:CGFloat(progress),travel:headerTravel)
    } else { captions.reset() }
    homeScene.setSectionOpacity(levels)
    if wasMoving && !sectionPresentation.moving && !contentDirty {
      updateLibrarySurface()
      updateHeaderUnderline(progress:CGFloat(progress))
      displayLink?.isPaused = !renderDirty && !motionNeedsFrames(at:clock)
    }
    if !contentDirty && (wasMoving || sectionPresentation.moving || timerMoved) && overlayMotion == nil && launchChromeMotion == nil && localMotion == nil {
      // Only composited properties change. Do not upload or present an
      // identical full-window Metal texture for every animation frame.
      return
    }
    let motionGeneration = overlayMotionGeneration, launchToken = launchChromeToken, launchOwned = launchChromeMotion != nil
    let endpoint=overlayMotion.map{clock >= $0.began+$0.duration} ?? false
    // Refresh a stationary pointer against the newly laid out hit areas
    // below. Motion-only frames can use the existing header geometry.
    if !contentDirty || launchChromeMotion?.to == 0 || localMotion?.to == 0 {
      updateHeaderUnderline(progress:CGFloat(progress))
    }
    let geometry = libraryGeometry
    // Between Home and a page everything dissolves almost in place. Only
    // the overlay above a game needs the full travel out of the window.
    let soft = localMotion != nil
    let travel = headerTravel
    homeScene.motion(CGFloat(progress), top: soft ? travel : geometry.rowY + geometry.rowHeight + 23, bottom: travel)
    if showingSessionWidgets { sessionWidgets?.presentTransition(CGFloat(progress)) }
    if let canvasLayer {
      CATransaction.begin(); CATransaction.setDisableActions(true)
      let moving = soft && progress < 0.99
      let shift = moving ? -(1 - CGFloat(progress)) * travel : 0
      if canvasLayer.affineTransform().ty != shift { canvasLayer.setAffineTransform(CGAffineTransform(translationX: 0, y: shift)) }
      canvasLayer.setGaussianBlur(moving && progress > 0.01 ? 12 * (1 - CGFloat(progress)) : 0)
      CATransaction.commit()
    }
    let uniforms=SIMD4<Float>(0,soft ? 0 : Float(84/bounds.height),Float(progress),(launchChromeMotion != nil || overlayMotion != nil || localMotion != nil) ? 1:0)
    if overlayMotion != nil && launchChromeMotion==nil{CATransaction.begin();CATransaction.setDisableActions(true);for child in subviews{child.alphaValue=progress};chromePreview?.opacity=Float(progress);CATransaction.commit()}
    let graphics=graphicsGeneration
    let motionDone:((Bool)->Void) = {[weak self] success in
      guard let self,!self.suspended,self.graphicsGeneration==graphics else{return}
      if success{if launchOwned{self.launchChromePresented(token:launchToken,at:clock)}else{self.overlayChromePresented(generation:motionGeneration,endpoint:endpoint)}}else{self.lastChromeKey="";self.redraw()}
    }
    if launchChromeMotion?.to==0 || localMotion?.to==0,let renderer=shellRenderer,renderer.allocatedBytes>0,let layer=canvasLayer{
      if !renderer.presentCurrent(layer:layer,target:offscreenShellTarget,motion:uniforms,completion:motionDone){renderDirty=true}
      displayLink?.isPaused = !renderDirty && !motionNeedsFrames(at:clock);return
    }
    if !contentDirty {
      if let renderer=shellRenderer,let layer=canvasLayer{
        if !renderer.presentCurrent(layer:layer,target:offscreenShellTarget,motion:uniforms,completion:motionDone){renderDirty=true}
      }else{renderDirty=true}
      displayLink?.isPaused = !renderDirty && !motionNeedsFrames(at:clock);return
    }
    updateLibrarySurface();var submittedChrome=false
    let key=chromeKey(),scale=pixelScale ?? 2
    if key != lastChromeKey,let renderer=shellRenderer,renderer.canSubmit,let canvasLayer{
      let w=max(1,Int((bounds.width*scale).rounded())),h=max(1,Int((bounds.height*scale).rounded()))
      if let bitmap=CanvasRaster(width:w,height:h){
        drawingChrome=true;bitmap.draw(logicalSize:bounds.size,scale:scale){drawScene($0)};drawingChrome=false;cachedShellHits=hits
        canvasLayer.contentsScale=scale;canvasLayer.drawableSize=CGSize(width:w,height:h)
        let epoch=graphicsGeneration
        let completion:((Bool)->Void) = {[weak self] success in
          guard let self,!self.suspended,self.graphicsGeneration==epoch else{return}
          if !success{self.lastChromeKey="";self.redraw()}
          else{self.chromePreview?.contents=nil;self.chromePreview?.removeFromSuperlayer();self.chromePreview=nil;if launchOwned{self.launchChromePresented(token:launchToken,at:clock)}else{self.overlayChromePresented(generation:motionGeneration,endpoint:endpoint)}}
        }
        let accepted=offscreenShellTarget.map{renderer.submit(bitmap,target:$0,motion:uniforms,completion:completion)} ?? renderer.submit(bitmap,layer:canvasLayer,motion:uniforms,completion:completion)
        submittedChrome=accepted
        if accepted{lastChromeKey=key;chromeRasters+=1}else{renderDirty=true}
      }
    }else if key != lastChromeKey,shellRenderer==nil,let preview=chromePreview{
      let w=max(1,Int((bounds.width*scale).rounded())),h=max(1,Int((bounds.height*scale).rounded()))
      if let bitmap=CanvasRaster(width:w,height:h){
        drawingChrome=true;bitmap.draw(logicalSize:bounds.size,scale:scale){drawScene($0)};drawingChrome=false;cachedShellHits=hits
        preview.frame=bounds;preview.contentsScale=scale;preview.contents=bitmap.context.makeImage();lastChromeKey=key;chromeRasters+=1
      }
    }else if key != lastChromeKey{renderDirty=true}
    rebuildInteractiveHits()
    updateHeaderUnderline(progress:CGFloat(progress))
    visibleLibraryRestored()
    updateShellFeedback()
    if !submittedChrome,(overlayMotion != nil || launchChromeMotion != nil || localMotion != nil),let renderer=shellRenderer,let layer=canvasLayer{
      if !renderer.presentCurrent(layer:layer,target:offscreenShellTarget,motion:uniforms,completion:motionDone){renderDirty=true}
    }
    displayLink?.isPaused = !renderDirty && !motionNeedsFrames(at:clock)
  }
  private var headerTravel: CGFloat { localMotion == nil ? 84 : (26 * libraryGeometry.unit).rounded() }
  /// The arrow of Settings is a control of its page, on top of this header.
  weak var headerBack: ReadySettingsTabButton?
  private var headerPreview: CGRect? {
    guard interactionEnabled, !launchInputBlocked, !suspended, onDismissControls == nil else { return nil }
    if section == .settings, let headerBack, headerBack.window === window,
       navigating ? headerBack.focused : headerBack.hovered {
      return headerTabs.indicator(back:convert(headerBack.bounds, from:headerBack))
    }
    guard
          let id = navigating ? (window?.firstResponder === self ? focusID : nil) : hoverID,
          let hit = hits.first(where: { $0.id == id }),
          // A panel that closes still has its blur over them, and its icon on
          // the way: a line there would look like a second, blurred icon.
          headerHost == nil || HeaderTab.allCases.contains(where: { $0.id == id }) else { return nil }
    return headerTabs.indicator(at:hit)
  }

  private func updateHeaderUnderline(progress:CGFloat) {
    let preview = headerPreview
    guard let backgroundLayer, !launchChromeSuppressed, !externalLibraryActive else {
      tabUnderline.reset()
      mediaProgress.reset()
      recordingTimer.reset()
      headerIcons.reset()
      return
    }
    var webPage = false
    if case .webApp = section { webPage = true }
    if let layout = mediaLayout, let playback = webApps.playback, !webPage {
      let line = convertToLayer(layout.progress).offsetBy(dx: 0, dy: -(1 - progress) * headerTravel)
      mediaProgress.present(playback, frame: line, in: backgroundLayer,
                            emphasized: playback.seekable && (hoverID == "media.seek" || pressedID == "media.seek"),
                            opacity: Float(progress))
    } else { mediaProgress.reset() }
    if webPage { recordingTimer.reset() }
    else {
      recordingTimer.present(headerTools, in:headerHost ?? backgroundLayer, scale:pixelScale ?? 2, slide:-(1 - progress) * headerTravel, opacity:Float(progress)) {
        [unowned self] in convertToLayer($0)
      }
    }
    if usesCaptionLayers {
      headerIcons.present(headerTools, bluetoothOff:bluetoothOff, record:!recordingTimer.shown, recordEnabled:recording.enabled, clock:clockText,
                          in:headerHost ?? backgroundLayer, scale:pixelScale ?? 2, slide:-(1 - progress) * headerTravel, opacity:progress) { convertToLayer($0) }
    } else { headerIcons.reset() }
    tabUnderline.present(preview.map { convertToLayer($0) }, in:backgroundLayer, progress:progress, travel:headerTravel,
      animate:window?.isVisible == true && !NSWorkspace.shared.accessibilityDisplayShouldReduceMotion,
      returning:preview == nil && !navigating && hoverID == nil && interactionEnabled
        && headerTabs.containsPointer(pointerLocation,hits:hits))
  }

  var headerIndicatorFrame: CGRect? {
    guard !tabUnderline.layer.isHidden, tabUnderline.layer.opacity > 0, tabUnderline.layer.superlayer != nil else { return nil }
    return convertFromLayer(tabUnderline.layer.frame)
  }

  var shellFeedbackFrames:[CGRect]{
    guard let layer else{return []}
    return [shellHover,shellFocus].filter{!$0.isHidden}.map{convertFromLayer($0.convert($0.bounds,to:layer))}
  }
  private func updateShellFeedback(){
    CATransaction.begin();CATransaction.setDisableActions(true)
    for (overlay,id) in [(shellHover,hoverID),(shellFocus,navigating && window?.firstResponder===self ? focusID:nil)]{
      guard interactionEnabled, !launchInputBlocked, let id, CanvasHit.place(id) == nil,
            !LibraryTabs.controls.contains(id), id != activeDockID || overlay === shellFocus,
            let hit = hits.first(where: { $0.id == id }), !id.hasPrefix("hub."),
            // The time line thickens instead of gaining a box.
            id != "media.seek" else {
        overlay.isHidden = true
        continue
      }
      if case .libraryItem = hit.action { overlay.isHidden = true; continue }
      overlay.isHidden = false
      overlay.frame = convertToLayer(hit.rect)
      overlay.path = CGPath(roundedRect:overlay.bounds.insetBy(dx:0.5,dy:0.5),cornerWidth:10,cornerHeight:10,transform:nil)
      overlay.strokeColor = NSColor.white.withAlphaComponent(0.35).cgColor
      overlay.fillColor = NSColor.white.withAlphaComponent(0.065).cgColor
      overlay.lineWidth = 1.5
    }
    CATransaction.commit()
  }
  private func color(_ hex: Int, _ alpha: CGFloat = 1) -> NSColor {
    let gray=(0.2126*CGFloat((hex>>16)&255)+0.7152*CGFloat((hex>>8)&255)+0.0722*CGFloat(hex&255))/255
    return NSColor(srgbRed:gray,green:gray,blue:gray,alpha:alpha)
  }
  private func updateBackgroundLayer(){
    backgroundLayer?.colors=gameInterfaceMode ? nil:[color(0x242424).cgColor,color(0x141414).cgColor,color(0x101010).cgColor]
    backgroundLayer?.backgroundColor=gameInterfaceMode ? NSColor.clear.cgColor:color(0x101010).cgColor
  }
  private func round(_ rect: CGRect, _ fill: NSColor, radius: CGFloat = 12) {
    fill.setFill()
    NSBezierPath(roundedRect: rect, xRadius: radius, yRadius: radius).fill()
  }
  private func text(
    _ s: String, _ rect: CGRect, size: CGFloat = 16, bold: Bool = false, color: NSColor = .white, centered: Bool = false
  ) {
    let p = NSMutableParagraphStyle()
    p.lineBreakMode = .byTruncatingTail
    if centered { p.alignment = .center }
    (s as NSString).draw(
      in: rect,
      withAttributes: [
        .font: bold
          ? NSFont.systemFont(ofSize: size, weight: .semibold) : NSFont.systemFont(ofSize: size),
        .foregroundColor: color, .paragraphStyle: p,
      ])
  }
  private func icon(_ name: String, _ rect: CGRect, tint: NSColor = .white) {
    guard let image = NSImage(systemSymbolName: name, accessibilityDescription: nil) else { return }
    // Rasterize symbols into the single canvas; no intermediate NSView or compositor sublayer.
    let configuration = NSImage.SymbolConfiguration(paletteColors: [tint])
    let symbol = image.withSymbolConfiguration(configuration) ?? image
    symbol.draw(
      in: CanvasGeometry.aspectFit(symbol.size, in: rect), from: .zero, operation: .sourceOver, fraction: 1, respectFlipped: true, hints: nil)
  }
  private func drawBackground(_ cg:CGContext){
    guard !gameInterfaceMode else{return}
    cg.setFillColor(color(0x101010).cgColor);cg.fill(bounds)
    let colors=[color(0x242424).cgColor,color(0x141414).cgColor,color(0x101010).cgColor]as CFArray
    if let gradient=CGGradient(colorsSpace:CGColorSpaceCreateDeviceRGB(),colors:colors,locations:[0,0.5,1]){
      cg.drawLinearGradient(gradient,start:CGPoint(x:0,y:0),end:CGPoint(x:bounds.width,y:bounds.height),options:[])
    }
  }
  private var headerTools: HeaderTools { HeaderTools(width: bounds.width, playback: webApps.playback != nil) }
  private static let clockFormat: DateFormatter = {
    let format = DateFormatter()
    format.dateFormat = "HH:mm"
    return format
  }()
  private var clockText: String { Self.clockFormat.string(from:Date()) }
  /// The icons and the clock, where they have no layers of their own.
  private func drawTools(_ header: HeaderTools) {
    let timerText = recording.clock()
    for tool in header.tools {
      let rect = header.frame(tool)
      if tool == .record, let timerText {
        // While the chrome is cached, what moves is on layers of its own.
        if !drawingChrome { RecordingTimerLayout(header, clock: timerText).draw(timerText) }
      } else if tool != .record || !drawingChrome || !recordingTimer.shown {
        HeaderGlyph.draw(tool.symbol(bluetoothOff: bluetoothOff), at: CGPoint(x: rect.midX, y: rect.midY),
                         tint: NSColor(white: 1, alpha: tool != .record || recording.enabled ? 1 : 0.34))
      }
    }
    let clock = HeaderTools.label(clockText)
    clock.draw(at:header.clockOrigin(clock.size()))
  }
  /// The icons, the clock and the time of a recording: over the blur of a panel
  /// in STAGE, or in the page again.
  func lendHeader(to stage: CALayer?) {
    // The line below the pointer has waited for this.
    if stage == nil, headerHost != nil { redraw() }
    headerHost = stage
    guard let parent = stage ?? backgroundLayer else { return }
    for part in [headerIcons.layer, recordingTimer.layer] where part.superlayer != nil && part.superlayer !== parent { parent.addSublayer(part) }
  }
  func yieldRecordingTimer(_ away: Bool, animate: Bool) { recordingTimer.yield(away, animate: animate) }
  private func drawPersistentChrome(_ cg: CGContext) {
    if case .webApp = section { mediaLayout = nil; return }
    let width = bounds.width, height = bounds.height
    let inset = libraryGeometry.headerInset
    drawSoftChrome(cg, rect: CGRect(x:0,y:0,width:width,height:84), top:true)
    cg.saveGState()
    HeaderTools.shadow(cg)
    if section != .settings || (drawingChrome && usesCaptionLayers) {
      for tab in headerTabs.tabs { registerHit(tab.target, id:tab.section.id, action:tab.section.action) }
      if !drawingChrome || !usesCaptionLayers {
        headerTabs.draw(current:headerTab, unread:socialUnreadCount, context:cg)
      }
    } else {
      SectionHeaderLayout(width:width,playback:webApps.playback != nil).drawCaption()
    }
    let header = headerTools, timerText = recording.clock()
    for tool in header.tools.reversed() {
      let target = tool == .record ? timerText.map { RecordingTimerLayout(header, clock: $0).target } : nil
      registerHit(header.frame(tool), hitRect: target ?? header.target(tool), id: tool.id, action: tool.action)
    }
    if !drawingChrome || !usesCaptionLayers { drawTools(header) }
    cg.restoreGState()
    mediaLayout = nil
    if let player = webApps.playback, header.player {
      let room = drawingChrome ? recordingTimer.room : timerText.map { RecordingTimerLayout(header, clock: $0).room } ?? 0
      let right = header.playerRight - room
      drawPlayback(player, right: right, available: right - libraryGeometry.headerInset - LibraryTabs.room)
    }
    if !drawingChrome, let line = headerPreview {
      NSColor.white.setFill()
      NSBezierPath(roundedRect:line,xRadius:1.25,yRadius:1.25).fill()
    }
    if section == .library, !query.isEmpty {
      let layout = libraryGeometry
      text(loc("Risultati per “%1$@”", query),
           CGRect(x:layout.margin, y:layout.rowY+layout.rowHeight+16, width:width-2*layout.margin,height:26), size:17)
    }
    finishScene(left:inset,content:width-2*inset,height:height)
  }
  /// The site's icon, a title and white glyphs straight on the header's own
  /// shade: no box or border. The text keeps the toolbar's soft shadow for
  /// contrast on bright library artwork.
  private func drawPlayback(_ player: WebPlayback, right: CGFloat, available: CGFloat) {
    guard let layout = MediaWidgetLayout(right: right, available: available, title: MediaWidgetLayout.width(of: player.title),
                                         picker: webApps.sources.count > 1, progress: player.duration > 0),
          let cg = NSGraphicsContext.current?.cgContext else { return }
    mediaLayout = layout
    cg.saveGState()
    cg.setShadow(offset: CGSize(width: 0, height: 2), blur: 9, color: NSColor(white: 0, alpha: 0.45).cgColor)
    drawSiteIcon(player.icon.flatMap { siteIcons[$0] }, symbol: player.service.symbol.rawValue, in: layout.icon)
    text(player.title, layout.text, size: MediaWidgetLayout.font.pointSize, bold: true, centered: true)
    for (command, rect) in layout.controls {
      let enabled = player.can(command)
      HeaderGlyph.draw(command.symbol(playing: player.playing), at: CGPoint(x: rect.midX, y: rect.midY),
                       size: HeaderGlyph.size(of: command), tint: NSColor(white: 1, alpha: enabled ? 1 : 0.32))
    }
    if let picker = layout.picker {
      HeaderGlyph.draw("chevron.down", at: CGPoint(x: picker.midX, y: picker.midY), size: 11,
                       tint: NSColor(white: 1, alpha: mediaPickerOpen ? 1 : 0.78))
    }
    cg.restoreGState()
    // While the chrome is cached, the live line is a compositor layer.
    if !drawingChrome, player.duration > 0 {
      let fraction = CGFloat(player.elapsed() / player.duration)
      let line = layout.progress
      round(line, NSColor(white: 1, alpha: 0.22), radius: line.height / 2)
      round(CGRect(x: line.minX, y: line.minY, width: line.width * fraction, height: line.height),
            NSColor(white: 1, alpha: 0.92), radius: line.height / 2)
    }
    registerHit(layout.open, id: "media.open", action: .webApp(player.service))
    if player.seekable && player.duration > 0 { hits.append(.init(id: "media.seek", rect: layout.seek, action: .mediaSeek(0))) }
    for (command, rect) in layout.controls where player.can(command) {
      registerHit(rect, id: "media." + command.rawValue, action: .media(command))
    }
    if let picker = layout.picker { registerHit(picker, id: "media.sources", action: .mediaSources) }
    if mediaPickerOpen, webApps.sources.count > 1 { drawSources(right: layout.frame.maxX, playing: player.service.rawValue) }
  }

  /// Site icons keep their own shape. Until one is loaded, a white glyph
  /// stands in, like the rest of the toolbar.
  private func drawSiteIcon(_ image: CGImage?, symbol: String, in rect: CGRect) {
    guard let cg = NSGraphicsContext.current?.cgContext else { return }
    guard let image else { icon(symbol, rect.insetBy(dx: 1, dy: 1)); return }
    cg.saveGState()
    let radius = rect.width * 0.22
    cg.addPath(CGPath(roundedRect: rect, cornerWidth: radius, cornerHeight: radius, transform: nil)); cg.clip()
    cg.interpolationQuality = .high
    CanvasGeometry.drawUpright(image, in: CanvasGeometry.aspectFit(CGSize(width: image.width, height: image.height), in: rect), context: cg)
    cg.restoreGState()
  }

  /// The picker is the only panel: it floats above the page content.
  private func drawSources(right: CGFloat, playing current: String) {
    let sources = webApps.sources
    let panel = MediaWidgetLayout.pickerPanel(count: sources.count, right: right)
    round(panel, color(0x16191f, 0.985), radius: 14)
    let border = NSBezierPath(roundedRect: panel.insetBy(dx: 0.5, dy: 0.5), xRadius: 14, yRadius: 14)
    color(0xffffff, 0.10).setStroke(); border.lineWidth = 1; border.stroke()
    for (source, row) in zip(sources, MediaWidgetLayout.pickerRows(count: sources.count, right: right)) {
      // Hover and controller focus use the shared live feedback layers.
      let id = "media.source." + source.id
      if source.id == current { round(row, NSColor(white: 1, alpha: 0.06), radius: 10) }
      let mark = CGRect(x: row.minX + 11, y: row.midY - 11, width: 22, height: 22)
      drawSiteIcon(source.icon.flatMap { siteIcons[$0] }, symbol: source.symbol, in: mark)
      text(source.title, CGRect(x: mark.maxX + 11, y: row.midY - 9, width: row.maxX - mark.maxX - 48, height: 18), size: 13, bold: true)
      if source.playing {
        icon("speaker.wave.2.fill", CGRect(x: row.maxX - 28, y: row.midY - 7, width: 16, height: 14), tint: NSColor(white: 1, alpha: 0.85))
      }
      hits.append(.init(id: id, rect: row, action: .mediaSource(source.id)))
    }
  }

  private func drawBackdropPreview(_ context: CGContext) {
    if let image = CanvasColorBackdrop.previewImage(device:device,size:bounds.size,phase:0,mood:[theme.hueShift,0,0,0]) {
      CanvasGeometry.drawUpright(image,in:bounds,context:context)
    }
    context.setFillColor(NSColor(white:0,alpha:Self.backdropOpacity).cgColor)
    context.fill(bounds)
  }

  private func drawScene(_ cg: CGContext) {
    hits.removeAll()
    if drawingChrome || gameInterfaceMode { cg.clear(bounds) } else { drawBackground(cg) }
    if !drawingChrome, section == .library {
      let snapshot = LibraryScene()
      snapshot.update(parent:nil, canvas:self, animate:false)
      if !snapshot.hasArt, !showingSessionWidgets || !sessionHasLocalPicture {
        drawBackdropPreview(cg)
      }
      snapshot.render(in:cg)
      appendLibraryHits()
    }
    drawPersistentChrome(cg)
  }
  private func drawSoftChrome(_ cg:CGContext,rect:CGRect,top:Bool){
    // Contrast fades are painted above scrolling content; no live backdrop filter.
    let colors=[color(0x0c1114,top ? 0.50:0.0).cgColor,color(0x101719,0.24).cgColor,color(0x0c1114,top ? 0.0:0.50).cgColor] as CFArray
    guard let gradient=CGGradient(colorsSpace:CGColorSpaceCreateDeviceRGB(),colors:colors,locations:[0,0.5,1])else{return}
    cg.saveGState();cg.clip(to:rect);cg.drawLinearGradient(gradient,start:CGPoint(x:rect.midX,y:rect.minY),end:CGPoint(x:rect.midX,y:rect.maxY),options:[]);cg.restoreGState()
  }

  private func finishScene(left: CGFloat, content: CGFloat, height: CGFloat) {
    let nextHover = drawingChrome ? hoverID:pointerLocation.flatMap { hit(at: $0)?.id }
    if nextHover != hoverID {
      hoverID = nextHover
      if !hoverRedrawScheduled {
        hoverRedrawScheduled = true
        DispatchQueue.main.async { [weak self] in
          guard let self else { return }
          self.hoverRedrawScheduled = false; self.redraw()
        }
      }
    }
    let footer=messageIsError ? message:""
    if !footer.isEmpty {
      drawSoftChrome(NSGraphicsContext.current!.cgContext,rect:CGRect(x:0,y:height-55,width:bounds.width,height:55),top:false)
      NSGraphicsContext.current?.cgContext.saveGState();NSGraphicsContext.current?.cgContext.setShadow(offset:CGSize(width:0,height:1),blur:8,color:color(0x000000,0.45).cgColor)
      text(footer,CGRect(x:left,y:height-36,width:content,height:25),size:12,color:color(0xf1b5a6));NSGraphicsContext.current?.cgContext.restoreGState()
    }
  }
  // Controller focus on the persistent shell must never activate hidden games.
  func handleShellController(_ action: ControllerNavigation.Action) {
    guard section != .library, interactionEnabled, !launchInputBlocked, !suspended else { return }
    beginNavigation()
    switch action {
    case .move(let direction):
      guard !hits.isEmpty else { return }
      let step = direction == .left || direction == .up ? -1 : 1
      let current = focusID.flatMap { id in hits.firstIndex { $0.id == id } } ?? (step > 0 ? -1 : 0)
      focusID = hits[(current + step + hits.count) % hits.count].id
      redraw()
    case .activate:
      if let id = focusID, let target = hits.first(where: { $0.id == id }) { activate(target) }
    default: break
    }
  }
  override func keyDown(with event: NSEvent) {
    guard interactionEnabled && !suspended && !launchInputBlocked else { return }
    if [48, 123, 124, 125, 126, 36, 49].contains(event.keyCode) { beginNavigation() }
    if section == .library, !mediaPickerOpen, let installChoice, installChoice.isOpen(on: .shelf),
       installChoice.handleKey(event) { return }
    if section == .library {
      switch event.keyCode {
      case 123: handleHomeNavigation(.move(.left)); return
      case 124: handleHomeNavigation(.move(.right)); return
      case 125: handleHomeNavigation(.move(.down)); return
      case 126: handleHomeNavigation(.move(.up)); return
      case 116, 121:
        if !event.isARepeat { handleHomeNavigation(event.keyCode == 116 ? .previousStore : .nextStore) }
        return
      case 115: navigateShelf(-libraryItems.count); return
      case 119: navigateShelf(libraryItems.count); return
      case 48:
        let step = event.modifierFlags.contains(.shift) ? -1 : 1
        var order = headerTargets
        if let item = selectedLibraryItem { order.append(item.id) }
        if !showingSessionWidgets {
          order.append("hub.primary")
          if selectedLibraryItem?.secondaryAction != nil { order.append("hub.more") }
          if showsAlphabet { order.append(Self.alphabetFocus) }
        }
        guard !order.isEmpty else { return }
        let current = focusID.flatMap { order.firstIndex(of:$0) } ?? (step > 0 ? -1 : 0)
        focusID = order[(current + step + order.count) % order.count]
        ReadyInterfaceSounds.play(.movement)
        redraw()
        return
      case 36, 76: if !event.isARepeat { handleHomeNavigation(.activate) }; return
      case 49:
        if !event.isARepeat {
          if let id = focusID, id == Self.alphabetFocus || headerTargets.contains(id) { handleHomeNavigation(.activate) }
          else if let item = selectedLibraryItem { onAction?(item.secondaryAction ?? item.primaryAction) }
        }
        return
      case 53: handleHomeNavigation(.cancel); return
      default: break
      }
    }
    switch event.keyCode {
    case 48:
      guard !hits.isEmpty else { return }
      let step = event.modifierFlags.contains(.shift) ? -1 : 1
      let current = focusID.flatMap { id in hits.firstIndex { $0.id == id } } ?? (step > 0 ? -1 : 0)
      focusID = hits[(current + step + hits.count) % hits.count].id; redraw()
      ReadyInterfaceSounds.play(.movement)
    case 36, 76, 49:
      if !event.isARepeat, let id = focusID, let target = hits.first(where: { $0.id == id }) {
        activate(target)
      }
    case 53:
      return // Escape belongs to UI/game actions, never the Ready Space.
    default: super.keyDown(with: event)
    }
  }
  func handleLibraryHeader(_ action: ControllerNavigation.Action) -> Bool {
    handleHomeNavigation(action)
  }
  func moveLibrarySelection(_ direction: ControllerNavigation.Direction) {
    _ = handleHomeNavigation(.move(direction))
  }
  static func platformLabels(_ game:Game)->[String]{
    var labels=[String]()
    if game.variants.contains(where:{$0.platform == .macOS && $0.installed && ($0.architecture == .arm64 || $0.architecture == .universal)}){labels.append("Apple Silicon")}
    else if game.variants.contains(where:{$0.platform == .macOS}){labels.append("Mac")}
    if game.variants.contains(where:{$0.platform == .windows}){labels.append("Windows")}
    return labels
  }
  override func scrollWheel(with event:NSEvent){
    guard section == .library,interactionEnabled,!launchInputBlocked,!suspended else{super.scrollWheel(with:event);return}
    let dx = event.scrollingDeltaX, dy = event.scrollingDeltaY
    guard ![dx,dy].contains(where: { !$0.isFinite }) else { return }
    let delta = abs(dx) > abs(dy) ? dx : dy
    if event.timestamp - lastWheel > 0.32 { wheelAmount = 0 }
    lastWheel = event.timestamp
    wheelAmount -= delta * (event.hasPreciseScrollingDeltas ? 1 : 52)
    let step = max(-8,min(8,Int(wheelAmount/48)))
    if step != 0 {
      wheelAmount -= CGFloat(step)*48
      if let installChoice, installChoice.isOpen(on: .shelf) { installChoice.move(step) } else { navigateShelf(step) }
    }
  }
  func scrollLibrary(by amount: CGFloat) {
    guard section == .library, amount.isFinite, amount != 0 else { return }
    pointerInput()
    navigateShelf(amount > 0 ? 1 : -1)
  }
  private func downInside(_ event: NSEvent) {
    guard interactionEnabled && !suspended && !launchInputBlocked else { return }
    window?.makeFirstResponder(self)
    updatePointer(event)
    pressedID = hit(at: convert(event.locationInWindow, from: nil))?.id
    redraw()
  }
  override func mouseDown(with event: NSEvent) {
    let point = convert(event.locationInWindow, from: nil)
    if mediaPickerOpen, hit(at: point)?.id.hasPrefix("media.") != true { mediaPickerOpen = false }
    downInside(event)
  }
  override func mouseUp(with event: NSEvent) {
    let point = convert(event.locationInWindow, from: nil)
    let target = hit(at: point)
    let shouldActivate = pressedID != nil && pressedID == target?.id
    pressedID = nil; updatePointer(event); redraw()
    guard shouldActivate, let target else { return }
    if target.id == "media.seek", let layout = mediaLayout {
      mediaPickerOpen = false
      onAction?(.mediaSeek(layout.fraction(at: point.x)))
      return
    }
    activate(target)
  }
  override func rightMouseDown(with event: NSEvent) {
    updatePointer(event)
    guard section == .library else { return }
    guard let target = hit(at:convert(event.locationInWindow,from:nil)),
          case .libraryItem(let key) = target.action, let item = libraryItems.first(where: { $0.id == key }) else { return }
    selectLibraryItem(key)
    if let gameID = item.gameID { onAction?(.gameOptions(gameID)) }
  }
  func writePreview(_ url: URL, presentedView: NSView? = nil, popup: NSView? = nil) throws {
    // Use Ready's own drawing and view hierarchy without screen recording.
    let width = Int(bounds.width)
    let height = Int(bounds.height)
    guard let bitmap = CanvasRaster(width: width, height: height) else { return }
    func capture(_ view: NSView) -> (CGImage, CGRect)? {
      view.layoutSubtreeIfNeeded()
      guard let representation = view.bitmapImageRepForCachingDisplay(in: view.bounds) else { return nil }
      view.cacheDisplay(in: view.bounds, to: representation)
      guard let image = representation.cgImage else { return nil }
      return (image, convert(view.bounds, from: view))
    }
    let overlay = presentedView.flatMap(capture)
    let front = popup.flatMap(capture)
    bitmap.draw(logicalSize: bounds.size, scale: 1) { context in
      if let (image, frame) = overlay {
        if section == .library {
          drawScene(context)
        } else {
          drawBackground(context)
          if hasPageToolbar { drawBackdropPreview(context) }
        }
        CanvasGeometry.drawUpright(image, in:frame, context:context)
        if section != .library { drawPersistentChrome(context) }
      } else { drawScene(context) }
      if let (image, frame) = front { CanvasGeometry.drawUpright(image, in: frame, context: context) }
    }
    guard let image = bitmap.context.makeImage() else { return }
    let rep = NSBitmapImageRep(cgImage: image)
    if let png = rep.representation(using: .png, properties: [:]) { try png.write(to: url) }
  }
  /// Reference and native layer snapshots are for owned UI validation only.
  /// Interactive scrolling never invokes this full-canvas raster path.
  func makeReferenceRaster(scale:CGFloat=1)->CanvasRaster?{
    guard let bitmap=CanvasRaster(width:Int(bounds.width*scale),height:Int(bounds.height*scale))else{return nil}
    bitmap.draw(logicalSize:bounds.size,scale:scale){drawScene($0)};return bitmap
  }

}

extension MetalCanvas: UIStateSnapshotProviding {
  public func captureSnapshot() -> ReadyShellSnapshot {
    let tab: String
    switch section {
    case .settings: tab = "settings"
    case .steamAccount: tab = "social"
    case .downloads: tab = "downloads"
    case .game: tab = "game"
    default: tab = libraryTab == .browse ? "browse" : "library"
    }
    let selID: String? = section == .game ? currentGameID : selectedLibraryItem?.gameID
    return ReadyShellSnapshot(
      activeTab: tab,
      selectedGameID: selID,
      searchQuery: query,
      scrollOffset: Double(librarySelection),
      isModalPresented: false,
      modalIdentifier: nil,
      timestamp: Date()
    )
  }

  public func restoreSnapshot(_ snapshot: ReadyShellSnapshot) {
    switch snapshot.activeTab {
    case "settings": section = .settings
    case "social": section = .steamAccount
    case "downloads": section = .downloads
    case "game": section = .game
    default: section = .library
    }
    libraryTab = snapshot.activeTab == "browse" ? .browse : .home
    cachedItems = nil
    query = snapshot.searchQuery
    if let id = snapshot.selectedGameID, section == .game { currentGameID = id }
    if section == .library {
      let offset = snapshot.scrollOffset
      let fallback = offset.isFinite && offset >= 0 && offset < Double(libraryItems.count) ? Int(offset) : 0
      let entry = snapshot.selectedGameID.flatMap { game in libraryItems.first(where:{ $0.gameID == game }) }
        ?? (libraryItems.indices.contains(fallback) ? libraryItems[fallback] : nil)
      if let entry { selectLibraryItem(entry.id, sound:false) }
    }
    refresh()
  }
}
