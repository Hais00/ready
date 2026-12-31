// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore

enum LibraryTab: String, CaseIterable, Codable {
  case home, browse
  var title: String { self == .home ? loc("Home") : loc("Sfoglia") }
  var id: String { self == .home ? "nav.library" : "nav.browse" }
}

/// The destinations at the left of the header, in one row. Home and Browse
/// are two catalogues of the same shelf, Social is a page below that row.
enum HeaderTab: String, CaseIterable {
  case home, browse, social

  init(_ tab: LibraryTab) { self = tab == .home ? .home : .browse }

  private var library: LibraryTab? { LibraryTab(rawValue: rawValue) }
  var title: String { library?.title ?? loc("Social") }
  var id: String { library?.id ?? "nav.friends" }
  var action: CanvasAction { library.map { .libraryTab($0) } ?? .steamAccount }
}

/// A single logical catalogue for the two renderers. Only the game index
/// refers to the cover cache. Web apps never become synthetic store games.
struct LibraryHubItem: Equatable, Encodable {
  let id: String
  let gameIndex: Int?
  let gameID: String?
  let web: ReadyWebApp?
  let title: String
  let subtitle: String
  let installed: Bool
  let active: Bool
  let loading: Bool
  let primary: String
  /// Why it did not start. The primary button shows it and tries again.
  let failure: String?
  let initials: String
  /// Shifts of the background shader while this item has no picture.
  let mood: [Double]
  /// Games are upright book covers, applications square icons.
  var square: Bool { web != nil }

  static func list(tab: LibraryTab, games: [Game], running: [ReadyShellRunningGame],
                   open: [ReadyWebApp], loading: String?, failures: [String: String] = [:], preferred: String?, query: String,
                   webApps: [InstalledWebApp] = []) -> [Self] {
    var result = [Self](), front = [Self]()
    let active = Set(running.map(\.id))
    for (index, game) in games.enumerated() {
      let installed = game.variants.contains(where: \.installed)
      // In a merged tile, the launched edition can belong to a different
      // store than the base game. Keep the actual session/cancel identity.
      let stores = GameDeduplication.stores(for:game)
      let editions = stores.count < 2 || (active.isEmpty && loading == nil && failures.isEmpty) ? [] : stores.compactMap { store in
        game.metadata?[store.rawValue + "GameID"]?.foundation as? String
      }
      let busy = loading.map { game.id == $0 || editions.contains($0) } ?? false
      let session = active.contains(game.id) ? game.id : editions.first(where: active.contains)
      let playing = session != nil && !busy
      let failed = busy || playing || !installed ? nil : ([game.id] + editions).first(where: { failures[$0] != nil })
      let target = (busy ? loading : session ?? failed) ?? game.id
      if tab == .home && !installed && !busy && !playing { continue }
      let title = LibraryEntryPresentation.title(game)
      var source = [stores.map(\.title).joined(separator:" / ")]
      if game.variants.contains(where: { $0.platform == .windows }) { source.append("Windows") }
      if game.variants.contains(where: { $0.platform == .macOS }) { source.append("macOS") }
      if busy { source.append(loc("Avvio in corso…")) }
      else if playing { source.append(loc("In esecuzione")) }
      else if failed != nil { source.append(loc("Avvio non riuscito")) }
      let initials = title.split(whereSeparator: \.isWhitespace).prefix(2).compactMap(\.first)
      let item = Self(id: "game." + target, gameIndex: index, gameID: target, web: nil, title: title,
                      subtitle: source.joined(separator: "   ·   "), installed: installed, active: playing,
                      loading: busy, primary: busy ? loc("Annulla avvio") : playing ? loc("Riprendi") :
                        installed ? loc("Gioca") : loc("Installa"), failure: failed.flatMap { failures[$0] },
                      initials: String(initials).uppercased(),
                      mood: BackdropMood("game." + target).values)
      if tab == .home && (playing || busy) { front.append(item) } else { result.append(item) }
    }
    if tab == .home {
      let services = [ReadyWebApp.browser] + webApps.map(ReadyWebApp.installed)
      for app in services where query.isEmpty || app.title.localizedCaseInsensitiveContains(query)
          || app.saved?.url.host?.localizedCaseInsensitiveContains(query) == true {
        let active = open.contains(app)
        let item = Self(id: app.dockID, gameIndex: nil, gameID: nil, web: app, title: app.title,
                        subtitle: active ? loc("In esecuzione") : app.subtitle,
                        installed: true, active: active, loading: false,
                        primary: active ? loc("Riprendi") : loc("Apri"), failure: nil,
                        initials: app.saved.map { String($0.name.prefix(1)).uppercased() } ?? "",
                        mood: BackdropMood(app.dockID).values)
        if active { front.append(item) } else { result.append(item) }
      }
      // Only a running application is promoted. Moving focus never reorders the rail.
      if let preferred, let index = front.firstIndex(where: { $0.id == preferred }) {
        front.insert(front.remove(at: index), at: 0)
      }
    }
    return tab == .browse ? LibraryAlphabet.sorted(result) : front + result
  }

  var primaryAction: CanvasAction {
    if let web { return .webApp(web) }
    if let gameID {
      if loading { return .cancelGameLaunch(gameID) }
      if active { return .resumeGame(gameID) }
      return .primaryGame(gameID)
    }
    return .search
  }
  var secondaryAction: CanvasAction? {
    if let web {
      if active { return .closeWebApp(web) }
      if let saved = web.saved { return .removeWebApp(saved) }
      return nil
    }
    if let gameID { return .game(gameID) }
    return nil
  }
}

/// Four stable shifts in -1...1 derived from an item's identity: angle,
/// scale, frequency and hue, warp. The same item always looks the same.
struct BackdropMood: Equatable {
  let values: [Double]
  static let neutral = BackdropMood(values: [0, 0, 0, 0])
  private init(values: [Double]) { self.values = values }
  init(_ id: String) {
    var hash: UInt64 = 0xcbf2_9ce4_8422_2325
    for byte in id.utf8 { hash = (hash ^ UInt64(byte)) &* 0x100_0000_01b3 }
    // Nearby names differ only in their last byte. Mix it into every value.
    hash ^= hash >> 33
    hash = hash &* 0xff51_afd7_ed55_8ccd
    hash ^= hash >> 33
    values = (0..<4).map { index in
      let part = Double((hash >> (UInt64(index) * 16)) & 0xffff) / 65535
      return ((part * 2 - 1) * 1000).rounded() / 1000
    }
  }
}

/// Mirrored in ReadyHome.qml. Dimensions are logical points, independently
/// scaled on each screen. Only the visible range is decoded or drawn.
/// Book covers and square icons share one height, so the row keeps straight
/// upper and lower edges.
struct LibraryGeometry: Equatable {
  let size: CGSize
  /// The interface size within `size`. The row follows the room of a page,
  /// which a larger interface divides: measure it as at 100 %, so that the
  /// covers and titles grow with everything else until they fill the height.
  var factor: CGFloat = 1
  var height: CGFloat { size.height }
  var width: CGFloat { size.width }
  var unit: CGFloat {
    func fit(_ factor: CGFloat) -> CGFloat { min(1.65, max(0.65, min(width * factor / 1440, height * factor / 810))) }
    guard factor > 1 else { return fit(factor) }
    // The row, 34 points of clearance, the title and its label take 425.
    return max(fit(1), min(fit(factor), (height * 0.777 - rowY) / 425))
  }
  var margin: CGFloat { (width * 0.089).rounded() }
  var rowY: CGFloat { max(width < 590 ? 96 : 77, (height * 0.116).rounded()) }
  /// Widths of the selected and of the other tiles. An application is a
  /// square. A game is as wide and half as tall again, like a book.
  var big: CGFloat { round(168 * unit) }
  var small: CGFloat { round(108 * unit) }
  var gap: CGFloat { max(8, round(12 * unit)) }
  static func cover(_ width: CGFloat) -> CGFloat { round(width * 1.5) }
  /// The tallest tile. Whatever sits below the row starts after it.
  var rowHeight: CGFloat { Self.cover(big) }
  var visibleCount: Int { max(2, Int(ceil((width - margin - big) / (small + gap))) + 1) }
  /// The tiles around the selected one that belong to its row.
  func range(_ index: Int, in row: Range<Int>) -> Range<Int> {
    max(row.lowerBound, min(index - 2, row.upperBound))..<min(row.upperBound, index + visibleCount + 2)
  }
  /// How far a row of Browse moves when the letter changes.
  var snap: CGFloat { round(54 * unit) }
  /// Every tile hangs from the same top edge.
  func tile(_ index: Int, selected: Int, square: Bool) -> CGRect {
    let side = index == selected ? big : small
    let x = margin + CGFloat(index - selected) * (small + gap) + (index > selected ? big - small : 0)
    return CGRect(x: x, y: rowY, width: side, height: square ? side : Self.cover(side))
  }
  var primary: CGRect {
    CGRect(x: margin, y: round(height * 0.777), width: round(max(174, 253 * unit)), height: round(max(42, 57 * unit)))
  }
  var secondary: CGRect {
    CGRect(x: primary.maxX + max(10, 14 * unit), y: primary.minY, width: primary.height, height: primary.height)
  }
  var heroTextWidth: CGFloat { min(width * 0.76, 860 * unit) }
  var labelY: CGFloat { primary.minY - max(36, 54 * unit) }
  var titleHeight: CGFloat { max(44, 80 * unit) }
  var titleY: CGFloat { labelY - titleHeight - 5 * unit }
  /// The rail, the indicator below its selected tile and the title must stay
  /// outside the scrolling session document, even on a tall or ultrawide panel.
  var sessionTop: CGFloat {
    let clear = rowY + rowHeight + max(28, round(34 * unit))
    let balance = min(305, max(204, floor(height * 0.32)))
    return max(clear, min(balance, height - 420))
  }
  var headerInset: CGFloat { round(width * 0.048) }
}
