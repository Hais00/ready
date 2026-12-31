// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import CryptoKit
import ImageIO
import LauncherCore

struct DisplayLibraryAction: Decodable {
  let name: String
  let value: String
}

/// Exports only presentation data. The Qt process receives stable game IDs
/// and artwork, while Ready keeps profiles, store sessions and launch policy.
@MainActor
final class DisplayLibraryState {
  struct LaunchMotion: Encodable {
    let id = UUID()
    let gameID: String
    let duration: Double
    let returning: Bool
  }

  struct Detail {
    let content: DisplayGameDetailContent
    let image: CGImage?
    let aspectFit: Bool
  }

  struct Artwork: Encodable {
    let source: String
    let width: Int
    let height: Int
    /// Saved sites: the picture covers the rounded tile, and its color.
    var fill: Bool? = nil
    var tint: String? = nil
  }

  /// Consecutive items from the place `first` in the catalogue.
  private struct HubPart: Encodable {
    let first: Int
    let items: [LibraryHubItem]
  }

  private struct Card: Encodable {
    let id: String
    let title: String
  }

  private struct Cursor: Encodable {
    let source: String
    let width: Double
    let height: Double
    let hotX: Double
    let hotY: Double
  }

  private struct PageTab: Encodable {
    let id: String
    let title: String
    var icon: String?
  }

  private struct ModalPanel: Encodable {
    let left: Double
    let top: Double
    let right: Double
    let bottom: Double

    init(_ frame: CGRect) {
      left = frame.minX
      top = frame.minY
      right = frame.maxX
      bottom = frame.maxY
    }
  }

  private struct Controls: Encodable {
    let choice: ModalPanel?
    let source: String
    let token: String
    /// What the panel shows and in which strips, as for ControlStage.
    let place: String
    let elements: [ControlFrame.Element]
    /// The icon that stays sharp, by its number in the header.
    let tool: Int
    let symbol: String
    let solid: Bool
    let width: CGFloat
    let height: CGFloat
    /// Where that icon goes.
    let icon: CGFloat
    let right: CGFloat
    let top: CGFloat
    /// The end of the elements, for the zone behind them.
    let bottom: CGFloat
  }

  var controlPopover: (() -> ControlPopover?)?
  var sharingDisplay: (() -> Bool)?
  var recording: (() -> RecordingIndicator)?

  private struct View: Encodable {
    let schema = 1
    let wantsViewport = true
    let setup: ReadySetupSurface?
    let themeShift: Double
    let header: String
    let footerError: String?
    let page: String
    let interfaceFactor: Double
    let query: String
    let selected: Int
    let libraryTab: LibraryTab
    let libraryItems: [LibraryHubItem]
    let libraryCovers: [String: Artwork]
    let hubFirst: Int
    let hubCount: Int
    let hubIndex: Int
    /// Every letter of Browse with games, and where its row starts.
    let hubRows: [LibraryAlphabet.Row]
    /// The start of the rows beside the current one, if it is not above.
    let hubNear: [HubPart]
    let libraryHeroID: String?
    let libraryHero: Artwork?
    /// The selected item when it has no picture. Without this the right one is
    /// still on its way and the monitor holds the last one for a moment.
    let libraryHeroAbsent: String?
    let reduceMotion: Bool
    let activeGame: String
    let installChoice: InstallChoiceContent?
    let gameDetail: DisplayGameDetailContent?
    let gameHero: Artwork?
    let gameHeroAspectFit: Bool
    let launchMotion: LaunchMotion?
    let preferences: DisplayPreferencesContent?
    let settingsTabs: [PageTab]
    let settingsTab: String
    let settingsListFocus: String?
    let settingsSummary: DisplayPageProjection?
    let socialNavigation: DisplayPageProjection?
    let nativePage: DisplayPageProjection?
    let nativePageCoversContent: Bool
    let web: WebAppPageModel?
    let playback: WebPlayback?
    let mediaSources: [WebMediaSource]
    /// Site icon files by `WebPlayback.icon` key.
    let siteIcons: [String: String]
    let controls: Controls?
    let sharingDisplay: Bool
    let recording: RecordingIndicator
    let bluetoothOff: Bool
    let storeLogin: StoreLoginDisplay?
    let modalPage: DisplayPageProjection?
    let modalInset: Double
    let modalDismissOutside: ModalPanel?
    let downloads: DisplayDownloadsContent?
    let accounts: DisplayStoreAccountsContent?
    let activeDockID: String
    let unread: Int
    let running: [ReadyShellRunningGame]
    let cards: [Card]
    let icons: [String: String]
    let arrow: Cursor?
    let hand: Cursor?
    let textCursor: Cursor?
  }

  let directory: URL
  var model: URL { directory.appendingPathComponent("library.json") }
  var performanceModel: URL { directory.appendingPathComponent("performance.json") }
  private let files = DisplayFiles()
  private let canvas: MetalCanvas
  private let icons: [String: String]
  private let arrow: Cursor?
  private let hand: Cursor?
  private let textCursor: Cursor?
  private var lastModel = Data()
  private var lastPerformanceModel = Data()
  private var artworkFiles = [String: Artwork]()
  private var webIcons = [UUID: (file: URL, revision: String)]()
  private var siteIconFiles = [String: URL]()
  private var preparedArtwork = Set<String>()
  private var pendingRefresh = false
  private let artworkEncoder: OperationQueue = {
    let queue = OperationQueue()
    queue.name = "app.ready.display.artwork"
    queue.maxConcurrentOperationCount = 2
    queue.qualityOfService = .userInitiated
    return queue
  }()
  private var encoding = [String: BlockOperation]()
  private var closed = false
  private let heroes: DisplayHeroFiles
  private var detailAsset: (image: CGImage, url: URL)?
  var detailContent: ((String, UUID) -> Detail?)?
  private var launchDetail: (motion: UUID, profile: UUID, detail: Detail)?
  var preferencesView: (() -> ReadyPreferencesView?)?
  var downloadsView: (() -> ReadyDownloadsView?)?
  var accountsView: (() -> AccountSettingsView?)?
  var settingsListFocus: (() -> String?)?
  var settingsSummary: (() -> DisplayPageProjection?)?
  var pageContent: (() -> (view: NSView?, title: String, message: String, tabs: [ReadyPageTab], selected: String?))?
  var pageDocument: (() -> (view: NSView?, background: NSColor?))?
  var socialNavigationView: (() -> NSView?)?
  let socialControls = DisplayPageControls()
  let pageControls = DisplayPageControls()
  let modalControls = DisplayPageControls()
  var setupSurface: (() -> ReadySetupSurface?)?
  var overlayView: (() -> (view: NSView, inset: Double, dismissOutside: (() -> CGRect)?)?)?
  private var modalImages = Set<URL>()
  private var currentModalImages = Set<URL>()
  private var downloadImages = [ObjectIdentifier: (image: CGImage, file: URL)]()
  private var visibleDownloadImages = Set<ObjectIdentifier>()
  /// The model on disk is a new one. Without a reader to tell, write() returns when it is.
  var onChange: (() -> Void)?
  var hudScale: CGFloat = 1
  /// The user's size on the monitor, for LibraryGeometry's twin in QML.
  var interfaceFactor = 1.0

  init(canvas: MetalCanvas) throws {
    _ = Self.abandonedCleared
    let directory = FileManager.default.temporaryDirectory
      .appendingPathComponent(Self.folderPrefix + "\(getpid())-" + UUID().uuidString, isDirectory: true)
    try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: false,
      attributes: [.posixPermissions: 0o700])
    self.directory = directory
    self.canvas = canvas
    heroes = DisplayHeroFiles(directory: directory, queue: artworkEncoder)
    var icons = [String: String]()
    for symbol in ReadyDockSymbol.allCases {
      let key = "dock-" + symbol.rawValue
      let file = directory.appendingPathComponent(key + ".png")
      if let data = symbol.png() {
        try data.write(to: file)
        icons[key] = file.absoluteString
      }
    }
    for (name, tint) in [
      ("gearshape", NSColor.white), ("magnifyingglass", .white), ("plus", .white),
      ("ellipsis", .white), ("person.2", .white), ("house.fill", .white),
      ("chevron.left", .white), ("speaker.wave.2.fill", .white), ("wifi", .white),
      ("gamecontroller", .white), ("card-placeholder", NSColor(white: 0.817, alpha: 0.7)),
      ("apple.logo", NSColor(white: 0.96, alpha: 1)),
    ] {
      let symbol = name == "card-placeholder" ? "gamecontroller" : name
      let path = directory.appendingPathComponent(name + ".png")
      if let data = Self.icon(symbol, tint: tint) {
        try? data.write(to: path, options: .atomic)
        icons[name] = path.absoluteString
      }
    }
    let symbols = WebAppChrome.symbols.union(SettingsPageSection.allCases.map(\.symbol))
      .union(["arrow.left"])
    for symbol in symbols where icons[symbol] == nil {
      let file = directory.appendingPathComponent(symbol + ".png")
      if let data = Self.icon(symbol, tint: .white) {
        try data.write(to: file)
        icons[symbol] = file.absoluteString
      }
    }
    // The pictures that the shelf itself draws, in its weight.
    for symbol in InstallPlace.symbols {
      let file = directory.appendingPathComponent("install-" + symbol + ".png")
      if let image = LibraryScene.icon(symbol),
         let data = NSBitmapImageRep(cgImage: image).representation(using: .png, properties: [:]) {
        try data.write(to: file)
        icons["install-" + symbol] = file.absoluteString
      }
    }
    for glyph in HeaderGlyph.exports {
      let file = directory.appendingPathComponent("header-" + glyph.name + ".png")
      if let data = HeaderGlyph.png(glyph.symbol, size: glyph.size, tint: glyph.tint) {
        try data.write(to: file)
        icons["header-" + glyph.name] = file.absoluteString
      }
    }
    for store in [Store.steam, .epic, .xbox, .gog, .amazon] {
      let key = "store-" + store.rawValue
      let file = directory.appendingPathComponent(key + ".png")
      if let data = Self.imageData(StoreIconRenderer.icon(for: store)) {
        try? data.write(to: file, options: .atomic)
        icons[key] = file.absoluteString
      }
    }
    self.icons = icons
    arrow = Self.writeCursor(.arrow, name: "arrow", in: directory)
    hand = Self.writeCursor(.pointingHand, name: "hand", in: directory)
    textCursor = Self.writeCursor(.iBeam, name: "text", in: directory)
    modalControls.imageSource = { [weak self] in self?.stageModalImage($0) }
    pageControls.imageSource = modalControls.imageSource
    heroes.onReady = { [weak self] in self?.onArtworkChange?() }
  }

  nonisolated static let folderPrefix = "ready-display-"
  /// Once per start, away from the main thread.
  private static let abandonedCleared: Void = DispatchQueue.global(qos: .utility).async {
    clearAbandoned(in: FileManager.default.temporaryDirectory)
  }

  /// close() removes this library's pictures. A Ready that ended without it, by a crash or a forced
  /// quit, leaves about 3 MB that nothing else would remove for days. The name says whose they are;
  /// folders of older builds do not have the process in it and go after a day without a change.
  nonisolated static func clearAbandoned(in temporary: URL, now: Date = Date()) {
    let files = FileManager.default
    let found = (try? files.contentsOfDirectory(at: temporary, includingPropertiesForKeys: [.contentModificationDateKey])) ?? []
    for folder in found where folder.lastPathComponent.hasPrefix(folderPrefix) {
      let name = folder.lastPathComponent.dropFirst(folderPrefix.count)
      let abandoned: Bool
      if UUID(uuidString: String(name)) != nil {
        let changed = try? folder.resourceValues(forKeys: [.contentModificationDateKey]).contentModificationDate
        abandoned = changed.map { now.timeIntervalSince($0) > 86_400 } ?? false
      } else if let owner = name.split(separator: "-").first.flatMap({ pid_t($0) }), owner > 0 {
        abandoned = kill(owner, 0) != 0 && errno == ESRCH
      } else {
        abandoned = false
      }
      if abandoned { try? files.removeItem(at: folder) }
    }
  }

  func pauseShelf() {
    // Compressed covers can stay on disk for an instant return to Home.
    // Release decoded banners and pending encodes while the game is visible.
    heroes.clear()
    for operation in encoding.values { operation.cancel() }
    encoding.removeAll()
    preparedArtwork = Set(artworkFiles.keys)
  }

  func close() {
    guard !closed else { return }
    closed = true
    artworkEncoder.cancelAllOperations()
    encoding.removeAll()
    heroes.close()
    onArtworkChange = nil
    onChange = nil
    detailContent = nil
    launchDetail = nil
    detailAsset = nil
    preferencesView = nil
    downloadsView = nil
    accountsView = nil
    settingsListFocus = nil
    settingsSummary = nil
    pageContent = nil
    pageDocument = nil
    socialNavigationView = nil
    socialControls.select(nil,title:"",message:"")
    pageControls.select(nil, title: "", message: "")
    modalControls.select(nil, title: "", message: "")
    overlayView = nil
    downloadImages.removeAll()
    files.close(directory)
  }

  func write(page: String, activeGame: String,
    launchMotion: LaunchMotion? = nil) throws {
    guard !closed else { return }
    let state = canvas.state
    let games = canvas.visibleGames
    let setup = setupSurface?()
    let inLibrary = (page == "library" || page == "session") && !canvas.setupActive
    let items = inLibrary ? canvas.libraryItems : []
    let index = inLibrary ? canvas.librarySelection : 0
    // Keep an extra page on either side of the cursor. A move in a large
    // store library must not export thousands of titles and images. Absolute
    // slots keep a tile alive across page boundaries in the Qt client.
    let first = max(0, (index / 32 - 1) * 32)
    let window = items[first..<min(first + 96, items.count)]
    let shelf = max(index - 4, 0)..<min(index + 36, items.count)
    let backdrop = !canvas.setupActive && page == "library" ? canvas.libraryBackdrop() : LibraryBackdrop()
    let selectedHero = page == "library" ? prepareLibraryHero(backdrop) : heroes.file(for: backdrop)
    // A jump in the alphabet shows the next row before Ready answers.
    let alphabet = inLibrary ? canvas.libraryAlphabet : LibraryAlphabet([])
    let near = alphabet.neighbours(of: index, length: 16)
      .filter { $0.lowerBound < window.startIndex || $0.upperBound > window.endIndex }
      .map { HubPart(first: $0.lowerBound, items: Array(items[$0])) }
    let visible = (items[shelf] + near.flatMap(\.items)).compactMap(\.gameIndex)
    prepareArtwork(games, indices:visible)
    var covers = [String:Artwork]()
    for (id, cached) in webIcons where canvas.webAppIcons[id]?.revision != cached.revision {
      webIcons.removeValue(forKey: id)
      files.remove(cached.file)
    }
    for entry in window + near.flatMap(\.items) {
      if let id = entry.web?.saved?.id, let icon = canvas.webAppIcons[id] {
        // Qt caches images by address. A better icon gets a new file name.
        var source = ""
        if icon.displayable {
          let file = webIcons[id]?.file ?? directory.appendingPathComponent("site-\(id.uuidString.prefix(8))-\(icon.revision).png")
          if webIcons[id] == nil {
            files.add(file) { icon.png }
            webIcons[id] = (file, icon.revision)
          }
          source = file.absoluteString
        }
        covers[entry.id] = Artwork(source: source, width: icon.image.width, height: icon.image.height,
                                   fill: icon.displayable && icon.traits.fullBleed, tint: icon.backgroundHex)
        continue
      }
      guard let game = entry.gameIndex, let artwork = artworkFiles[games[game].id] else { continue }
      covers[entry.id] = artwork
    }
    let cards: [Card]
    if page == "game", let active = state.games.first(where: { $0.id == activeGame }) {
      cards = [Card(id:activeGame, title:LibraryEntryPresentation.title(active))]
    } else { cards = [] }
    let motion = page == "game" && launchMotion?.gameID == activeGame ? launchMotion : nil
    let detail = presentationDetail(page: page, game: activeGame, profile: state.activeProfile, motion: motion)
    let heroImage = detail?.image
    let heroURL = prepareHero(heroImage)
    let hero = heroImage.flatMap { image in
      heroURL.map { Artwork(source: $0, width: image.width, height: image.height) }
    }
    let isSettingsList = page == "settings-list"
    let isSettingsSection = !isSettingsList && page.hasPrefix("settings-")
    let isDetail = isSettingsSection || page == "settings" || page == "accounts"
    let isProjected = isDetail || page == "social" || page == "session"
    let pageView = isProjected ? pageContent?() : nil
    let section = isSettingsList ? "" : page == "social" ? (pageView?.selected ?? "friends")
      : isSettingsSection ? String(page.dropFirst("settings-".count)) : page == "accounts" ? "accounts" : "overview"
    let tabs = page == "social" ? (pageView?.tabs ?? []).map { PageTab(id: $0.id, title: $0.title) }
      : SettingsPageSection.allCases.map {
          PageTab(id:$0.rawValue,title:$0.title,icon:isSettingsList || isDetail ? icons[$0.symbol] : nil)
        }
    let document = isProjected ? pageDocument?() : nil
    pageControls.select(document?.view ?? pageView?.view,
      title: pageView?.title ?? "", message: pageView?.message ?? "", background: document?.background)
    socialControls.select(page == "social" ? socialNavigationView?() : nil, title:"", message:"")
    let popup = overlayView?()
    modalControls.select(popup?.view, title: "", message: "")
    currentModalImages.removeAll()
    let modal = modalControls.capture()
    let projection = pageControls.capture()
    for stale in modalImages.subtracting(currentModalImages) { files.remove(stale) }
    modalImages = currentModalImages
    visibleDownloadImages.removeAll()
    var controls: Controls?
    if modal == nil, let popup = controlPopover?(), let frame = popup.frame,
       let source = stageDownloadImage(frame.image) {
      controls = Controls(choice:popup.highlightedChoice.map(ModalPanel.init),source:source, token:popup.token,
                          place: popup.place, elements: frame.elements, tool: popup.panel.tool.rawValue,
                          symbol: popup.panel.tool.symbol(bluetoothOff: canvas.bluetoothOff),
                          solid: NSWorkspace.shared.accessibilityDisplayShouldReduceTransparency, width:frame.size.width,
                          height:frame.size.height, icon:frame.icon, right:frame.right, top:ControlFrame.top, bottom:frame.body.maxY)
    }
    let downloadContent = page == "downloads" ? downloadsView?()?.displayContent(stageImage: stageDownloadImage) : nil
    for id in Array(downloadImages.keys) where !visibleDownloadImages.contains(id) {
      if let image = downloadImages.removeValue(forKey: id) { files.remove(image.file) }
    }
    let encoder = JSONEncoder()
    encoder.outputFormatting = .sortedKeys
    let shell = canvas.shellSnapshot
    let data = try encoder.encode(View(setup: setup, themeShift: canvas.theme.hueShift, header: shell.header, footerError: shell.footerError,
      page: page, interfaceFactor: interfaceFactor, query: canvas.query, selected: canvas.selected, libraryTab: canvas.libraryTab,
      libraryItems: Array(window), libraryCovers: covers, hubFirst: first, hubCount: items.count,
      hubIndex: index - first, hubRows: alphabet.rows, hubNear: near, libraryHeroID: selectedHero == nil ? nil : canvas.selectedLibraryItem?.id,
      libraryHero: selectedHero, libraryHeroAbsent: backdrop.image == nil && !backdrop.waiting ? backdrop.id : nil,
      reduceMotion: NSWorkspace.shared.accessibilityDisplayShouldReduceMotion,
      activeGame: activeGame,
      installChoice: canvas.installChoice?.content(on: page == "game" ? .page : .shelf).flatMap {
        page == "game" || page == "library" ? $0 : nil
      },
      gameDetail: detail?.content, gameHero: hero, gameHeroAspectFit: detail?.aspectFit ?? true,
      launchMotion: motion,
      preferences: page == "settings" ? preferencesView?()?.displayContent : nil,
      settingsTabs: tabs,
      settingsTab: section, settingsListFocus: isSettingsList ? settingsListFocus?() : nil,
      settingsSummary: isSettingsList ? settingsSummary?() : nil,
      socialNavigation:socialControls.capture(), nativePage: projection, nativePageCoversContent: document?.view != nil,
      web: page == "web" ? canvas.webApps.page : page == "library" ? canvas.outgoingWebPage : nil,
      playback: canvas.webApps.playback,
      mediaSources: canvas.webApps.sources, siteIcons: exportSiteIcons(),
      controls: controls, sharingDisplay: sharingDisplay?() ?? false, recording: recording?() ?? .init(), bluetoothOff: canvas.bluetoothOff,
      storeLogin: setup?.browser ?? (popup?.view as? StoreAccountPopup)?.displayLogin, modalPage: modal, modalInset: popup?.inset ?? 0, modalDismissOutside: popup?.dismissOutside.map { ModalPanel($0()) },
      downloads: downloadContent,
      accounts: page == "accounts" ? accountsView?()?.displayContent : nil,
      activeDockID: canvas.activeDockID, unread: canvas.socialUnreadCount, running: canvas.runningGames, cards: cards, icons: icons,
      arrow: arrow, hand: hand, textCursor: textCursor))
    guard data != lastModel else { return }
    try publish(data, to: model, onChange) { $0.lastModel = Data() }
    lastModel = data
  }

  private func publish(_ data: Data, to file: URL, _ changed: (() -> Void)?,
                       failed: @escaping (DisplayLibraryState) -> Void) throws {
    guard let changed else { return try files.write(data, to: file) }
    files.publish(data, to: file) { [weak self] error in
      guard let self, !self.closed else { return }
      guard let error else { return changed() }
      failed(self) // The next change writes all of it again.
      FileHandle.standardError.write(Data("READY_DISPLAY_PROBE \(file.lastPathComponent) error=\(error.localizedDescription)\n".utf8))
    }
  }

  /// Waits for what write() has left to do. Only for a reader that starts now.
  func settle() { files.settle() }

  // AppKit detaches the detail page on process start. Qt still needs its banner
  // through model reloads until the presentation callback ends this motion.
  private func presentationDetail(page: String, game: String, profile: UUID, motion: LaunchMotion?) -> Detail? {
    if let motion, let saved = launchDetail, saved.motion == motion.id, saved.profile == profile {
      if saved.detail.image != nil { return saved.detail }
      // Artwork may finish decoding during authentication.
      guard let fresh = detailContent?(game, profile), fresh.image != nil else { return saved.detail }
      launchDetail = (motion.id, profile, fresh)
      return fresh
    }
    launchDetail = nil
    let live = page == "game" ? detailContent?(game, profile) : nil
    if let motion, let live { launchDetail = (motion.id, profile, live) }
    return live
  }

  func writePerformance(_ snapshot: PerformanceSnapshot?) throws {
    guard !closed else { return }
    let data: Data
    if let snapshot {
      let payload = DisplayPerformanceContent(snapshot, settings: PerformanceOverlaySettings.load(),
                                              widgetWidth: pageControls.performanceWidth, hudScale: hudScale,
                                              compact: pageControls.compactPerformance)
      let encoder = JSONEncoder()
      encoder.outputFormatting = .sortedKeys
      data = try encoder.encode(payload)
    } else {
      data = Data(#"{"schema":1}"#.utf8)
    }
    guard data != lastPerformanceModel else { return }
    try publish(data, to: performanceModel, {}) { $0.lastPerformanceModel = Data() } // the library watches this file
    lastPerformanceModel = data
  }

  private func stageDownloadImage(_ image: CGImage) -> String? {
    let id = ObjectIdentifier(image)
    guard visibleDownloadImages.contains(id) || visibleDownloadImages.count < 32 else { return nil }
    if let saved = downloadImages[id] {
      visibleDownloadImages.insert(id)
      return saved.file.absoluteString
    }
    let file = directory.appendingPathComponent("download-" + UUID().uuidString + ".png")
    files.add(file) { NSBitmapImageRep(cgImage: image).representation(using: .png, properties: [:]) }
    downloadImages[id] = (image, file)
    visibleDownloadImages.insert(id)
    return file.absoluteString
  }

  private func stageModalImage(_ image: NSImage) -> String? {
    // Two pixels per point, and more only for a monitor that shows more.
    let sharp = max(1, hudScale / 2)
    var rect = CGRect(x: 0, y: 0, width: image.size.width * sharp, height: image.size.height * sharp)
    guard !closed, currentModalImages.count < 24,
      let cg = withUnsafeMutablePointer(to: &rect, { image.cgImage(forProposedRect: sharp > 1 ? $0 : nil, context: nil, hints: nil) }),
      cg.width <= 1024, cg.height <= 1024,
      let data = NSBitmapImageRep(cgImage: cg).representation(using: .png, properties: [:]) else { return nil }
    let digest = SHA256.hash(data: data).map { String(format: "%02x", $0) }.joined()
    let url = directory.appendingPathComponent("modal-" + digest + ".png")
    if !modalImages.contains(url) { files.add(url) { data } }
    currentModalImages.insert(url)
    return url.absoluteString
  }

  private func prepareHero(_ image: CGImage?) -> String? {
    guard let image else {
      if let detailAsset { files.remove(detailAsset.url) }
      detailAsset = nil
      return nil
    }
    if let detailAsset, detailAsset.image === image { return detailAsset.url.absoluteString }
    let file = directory.appendingPathComponent("hero-" + UUID().uuidString + ".png")
    files.add(file) { NSBitmapImageRep(cgImage: image).representation(using: .png, properties: [:]) }
    if let detailAsset { files.remove(detailAsset.url) }
    detailAsset = (image, file)
    return file.absoluteString
  }

  /// The selected picture as a file, and the pictures of the next steps.
  private func prepareLibraryHero(_ backdrop: LibraryBackdrop) -> Artwork? {
    let artwork = heroes.file(for: backdrop)
    prepareAdjacentHeroes()
    return artwork
  }

  private func prepareAdjacentHeroes() {
    guard !closed else { return }
    heroes.prepare(canvas.adjacentBackdrops { [weak self] in self?.prepareAdjacentHeroes() })
  }

  private func prepareArtwork(_ games: [Game], indices visible: [Int]) {
    let workingSet = Set(visible.map { games[$0].id })
    for id in Array(encoding.keys) where !workingSet.contains(id) {
      encoding.removeValue(forKey: id)?.cancel()
      preparedArtwork.remove(id)
    }
    if artworkFiles.count > 240 {
      for id in Array(artworkFiles.keys) where !workingSet.contains(id) {
        if let source = artworkFiles.removeValue(forKey: id)?.source, let file = URL(string: source) {
          try? FileManager.default.removeItem(at: file)
        }
        preparedArtwork.remove(id)
      }
    }
    for index in visible {
      let game = games[index]
      guard preparedArtwork.insert(game.id).inserted else { continue }
      let image = canvas.artworkCache.image(for: game, role: .card) { [weak self] in
        guard let self else { return }
        self.preparedArtwork.remove(game.id)
        self.scheduleRefresh()
      }
      guard let image else { continue }
      let id = game.id
      let file = directory.appendingPathComponent(UUID().uuidString + ".png")
      let operation = BlockOperation()
      encoding[id] = operation
      operation.addExecutionBlock { [weak self, weak operation] in
        guard let operation, !operation.isCancelled else { return }
        let wrote = autoreleasepool { () -> Bool in
          guard let destination = CGImageDestinationCreateWithURL(file as CFURL, "public.png" as CFString, 1, nil)
          else { return false }
          CGImageDestinationAddImage(destination, image, nil)
          return CGImageDestinationFinalize(destination)
        }
        DispatchQueue.main.async { [weak self] in
          guard let self, !self.closed, self.encoding[id] === operation else {
            try? FileManager.default.removeItem(at: file)
            return
          }
          self.encoding.removeValue(forKey: id)
          guard wrote else {
            self.preparedArtwork.remove(id)
            try? FileManager.default.removeItem(at: file)
            return
          }
          let artwork = Artwork(source: file.absoluteString, width: image.width, height: image.height)
          if let source = self.artworkFiles.updateValue(artwork, forKey: id)?.source, let old = URL(string: source) {
            try? FileManager.default.removeItem(at: old)
          }
          self.scheduleRefresh()
        }
      }
      artworkEncoder.addOperation(operation)
    }
  }

  var onArtworkChange: (() -> Void)?

  private func scheduleRefresh() {
    guard !pendingRefresh else { return }
    pendingRefresh = true
    // Export one library snapshot for a batch of covers.
    DispatchQueue.main.asyncAfter(deadline: .now() + .milliseconds(65)) { [weak self] in
      guard let self else { return }
      self.pendingRefresh = false
      self.onArtworkChange?()
    }
  }

  private static func writeCursor(_ cursor: NSCursor, name: String, in directory: URL) -> Cursor? {
    // The largest picture that macOS keeps for enlarged pointers.
    var rect = CGRect(x: 0, y: 0, width: cursor.image.size.width * 4, height: cursor.image.size.height * 4)
    guard let image = cursor.image.cgImage(forProposedRect: &rect, context: nil, hints: nil),
      let data = NSBitmapImageRep(cgImage: image).representation(using: .png, properties: [:]) else { return nil }
    let file = directory.appendingPathComponent("cursor-" + name + ".png")
    do {
      try data.write(to: file, options: .atomic)
      return Cursor(source: file.absoluteString, width: cursor.image.size.width, height: cursor.image.size.height,
        hotX: cursor.hotSpot.x, hotY: cursor.hotSpot.y)
    } catch { return nil }
  }

  private static func icon(_ name: String, tint: NSColor) -> Data? {
    guard let image = NSImage(systemSymbolName: name, accessibilityDescription: nil),
      let symbol = image.withSymbolConfiguration(.init(paletteColors: [tint])) else { return nil }
    return imageData(symbol)
  }

  /// Keys name the picture's content, so an existing file is never stale.
  private func exportSiteIcons() -> [String: String] {
    let wanted = Set(([canvas.webApps.playback?.icon] + canvas.webApps.sources.map(\.icon)).compactMap { $0 })
    for (key, file) in siteIconFiles where !wanted.contains(key) {
      siteIconFiles[key] = nil
      files.remove(file)
    }
    var result = [String: String]()
    for key in wanted {
      if let file = siteIconFiles[key] { result[key] = file.absoluteString; continue }
      guard key.allSatisfy({ $0.isLetter || $0.isNumber || $0 == "-" }), let image = canvas.siteIcons[key] else { continue }
      let file = directory.appendingPathComponent("icon-" + key + ".png")
      files.add(file) { NSBitmapImageRep(cgImage: image).representation(using: .png, properties: [:]) }
      siteIconFiles[key] = file
      result[key] = file.absoluteString
    }
    return result
  }

  private static func imageData(_ symbol: NSImage) -> Data? {
    guard let raster = CanvasRaster(width: 112, height: 112) else { return nil }
    raster.draw(logicalSize: CGSize(width: 56, height: 56), scale: 2) { _ in
      let frame = CanvasGeometry.aspectFit(symbol.size, in: CGRect(x: 0, y: 0, width: 56, height: 56))
      symbol.draw(in: frame, from: .zero, operation: .sourceOver, fraction: 1, respectFlipped: true, hints: nil)
    }
    guard let cg = raster.context.makeImage() else { return nil }
    return NSBitmapImageRep(cgImage: cg).representation(using: .png, properties: [:])
  }
}
