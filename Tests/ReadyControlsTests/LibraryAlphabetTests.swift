// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore
import Metal
import QuartzCore
import XCTest

@testable import ReadyLauncher

final class LibraryAlphabetTests: XCTestCase {
  private func game(_ title: String, id: String? = nil, installed: Bool = true) -> Game {
    let id = id ?? title
    return Game(id: id, store: .epic, storeID: id, title: title,
                variants: [GameVariant(id: "win", platform: .windows, installed: installed)])
  }

  private func browse(_ games: [Game], running: [String] = [], query: String = "") -> [LibraryHubItem] {
    LibraryHubItem.list(tab: .browse, games: games, running: running.map { .init(id: $0, title: $0) }, open: [.browser],
                        loading: nil, preferred: "", query: query)
  }

  @MainActor private func canvas(_ games: [Game], width: Int = 1440, height: Int = 810) throws -> MetalCanvas {
    _ = NSApplication.shared
    guard let device = MTLCreateSystemDefaultDevice() else { throw XCTSkip("No Metal device") }
    let desc = MTLTextureDescriptor.texture2DDescriptor(pixelFormat: .bgra8Unorm, width: width, height: height, mipmapped: false)
    desc.usage = [.renderTarget, .shaderRead]
    let canvas = MetalCanvas(frame: CGRect(x: 0, y: 0, width: width, height: height), device: device,
      artworkCache: ArtworkCache(directory: nil, networkEnabled: false),
      offscreenShellTarget: try XCTUnwrap(device.makeTexture(descriptor: desc)))
    canvas.state.games = games
    canvas.switchLibrary(to: .browse, sound: false)
    return canvas
  }

  private let strange = ["007", "Überfall", "é", "", "\u{1F47E} Invaders", "ARK", "a", "The Witcher", "Zelda", "zoo", "Ångström",
                         "Portal 10", "Portal 2", "  Portal", "Ægis", "ßeta", "\"Quoted\"", "Œuvre", "Łódź", "Ørsted", "²nd", "ﬁre"]

  func testInitialsIgnoreCaseAccentsAndDecoration() {
    for (title, letter) in [("ARK", "A"), ("a", "A"), ("é", "E"), ("Überfall", "U"), ("Ångström", "A"), ("Ægis", "A"), ("ßeta", "S"),
                            ("Œuvre", "O"), ("Łódź", "L"), ("Ørsted", "O"), ("ﬁre", "F"), ("Ｚelda", "Z"), ("  Portal", "P"),
                            ("The Witcher", "T"), ("007", "#"), ("", "#"), ("   ", "#"), ("\u{1F47E} Invaders", "#"), ("\"Quoted\"", "#"),
                            ("²nd", "#"), ("٣", "#"), ("Ведьмак", "В"), ("ёлка", "Е"), ("Ώμέγα", "Ω"), ("龍が如く", "漢"), ("仁王", "漢"),
                            ("ペルソナ", "ヘ"), ("검은사막", "ᄀ")] {
      XCTAssertEqual(LibraryAlphabet.letter(title), letter, title)
    }
  }

  func testBrowseIsAlphabeticalWhateverRunsOrIsInstalled() {
    var games = strange.filter { !$0.isEmpty }.map { game($0, id: "id." + $0, installed: $0.count % 2 == 0) }
    let expected = browse(games).map(\.title)
    XCTAssertEqual(expected.filter { $0.hasPrefix("Portal") }, ["Portal", "Portal 2", "Portal 10"], "numbers count by value")
    XCTAssertEqual(expected.last, "zoo")
    let rows = LibraryAlphabet(browse(games)).rows
    XCTAssertEqual(rows.map(\.letter), ["#", "A", "E", "F", "L", "O", "P", "S", "T", "U", "Z"])
    XCTAssertEqual(rows.reduce(0) { $0 + $1.count }, games.count)
    XCTAssertEqual(rows.first?.count, 4)
    for seed in 1...5 {
      games = games.enumerated().sorted { ($0.offset * 7 * seed) % 23 < ($1.offset * 7 * seed) % 23 }.map(\.element)
      XCTAssertEqual(browse(games, running: ["id.zoo", "id.é"]).map(\.title), expected)
    }
    // Every item still names its own game.
    for item in browse(games) { XCTAssertEqual(games[try! XCTUnwrap(item.gameIndex)].id, item.gameID) }
  }

  func testAGameWithoutATitleSortsByTheWordsInItsPlace() throws {
    let items = browse([game("", id: "x"), game("A"), game("Z")])
    let nameless = try XCTUnwrap(items.first { $0.gameID == "x" })
    XCTAssertFalse(nameless.title.isEmpty)
    XCTAssertTrue(LibraryAlphabet(items).rows.contains { $0.letter == String(nameless.title.prefix(1)) })
  }

  func testEqualTitlesHaveAStableOrder() {
    let games = ["b", "c", "a"].map { game("Same", id: $0) }
    XCTAssertEqual(browse(games).compactMap(\.gameID), ["a", "b", "c"])
    XCTAssertEqual(browse(games.reversed()).compactMap(\.gameID), ["a", "b", "c"])
  }

  func testOtherAlphabetsFollowLatinOnlyWhenPresent() {
    XCTAssertEqual(LibraryAlphabet(browse([game("B")])).letters, LibraryAlphabet.latin)
    XCTAssertEqual(LibraryAlphabet.latin.count, 27)
    let mixed = LibraryAlphabet(browse(["仁王", "Ведьмак", "Atomic", "Αθήνα", "7"].map { game($0) }))
    XCTAssertEqual(mixed.rows.prefix(2).map(\.letter), ["#", "A"])
    XCTAssertEqual(Set(mixed.letters.dropFirst(27)), ["Α", "В", "漢"])
    XCTAssertEqual(Array(mixed.letters.dropFirst(27)), mixed.rows.dropFirst(2).map(\.letter), "the bar and the rows have one order")
    XCTAssertTrue(LibraryAlphabet([]).rows.isEmpty)
  }

  func testNeighboursAreWhatOneStepShows() {
    let games = ["A", "B", "C"].flatMap { letter in (0..<20).map { game("\(letter)\($0)") } }
    let alphabet = LibraryAlphabet(browse(games))
    XCTAssertEqual(alphabet.neighbours(of: 0, length: 8), [20..<28])
    XCTAssertEqual(alphabet.neighbours(of: 39, length: 8), [40..<48, 0..<8, 17..<20])
    XCTAssertEqual(alphabet.neighbours(of: 59, length: 19), [20..<39, 39..<40])
    XCTAssertEqual(alphabet.neighbours(of: 40, length: 40), [20..<40])
    XCTAssertEqual(alphabet.neighbours(of: 60, length: 8), [])
  }

  func testTwoThousandTitlesSortQuickly() {
    let games = (0..<2000).map { game("\(strange[$0 % strange.count]) \(($0 * 7919) % 2003)", id: "g\($0)") }
    let start = ProcessInfo.processInfo.systemUptime
    let items = browse(games)
    let alphabet = LibraryAlphabet(items)
    let elapsed = ProcessInfo.processInfo.systemUptime - start
    print("ALPHABET 2000 titles", elapsed)
    XCTAssertEqual(items.count, 2000)
    XCTAssertEqual(alphabet.rows.last?.places.upperBound, 2000)
    XCTAssertLessThan(elapsed, 0.5)
  }

  /// tst_alphabet.qml has the same rows: a page in points, the interface size,
  /// then the bar's edges, the step and the size of a letter in tenths, and the
  /// line below the sixth one.
  func testTheBarHasTheSameMeasuresOnBothSides() {
    for (width, height, factor, expected) in Self.measures {
      let page = LibraryGeometry(size: CGSize(width: width, height: height), factor: factor)
      let bar = LibraryAlphabetLayout(page, letters: 27), line = bar.underline(5)
      XCTAssertEqual([bar.frame.minX, bar.frame.minY, bar.frame.height, (bar.step * 10).rounded(), (bar.fontSize * 10).rounded(),
                      (line.minX * 10).rounded(), line.minY, line.width], expected, "\(width)x\(height) at \(factor)")
      XCTAssertGreaterThanOrEqual(bar.frame.minY + 2, page.primary.maxY, "\(width)x\(height) at \(factor)")
      // The messages at the lower edge begin 36 points above it.
      XCTAssertLessThanOrEqual(bar.frame.maxY, CGFloat(height) - 35.5, "\(width)x\(height) at \(factor)")
      XCTAssertLessThanOrEqual(bar.target(26).maxX + bar.frame.minX, CGFloat(width) - page.margin + 1)
      XCTAssertGreaterThanOrEqual(bar.fontSize, 11, "\(width)x\(height) at \(factor)")
      XCTAssertLessThanOrEqual(line.maxY, bar.frame.height + 1)
    }
  }
  /// Steps are in a window of 1440 x 810 with a few letters.
  @MainActor func testAStepAcrossALetterChangesTheRow() throws {
    let canvas = try canvas(["Alpha", "Ark", "Bolt", "Civ", "Cuphead", "9 Years"].map { game($0) })
    defer { canvas.releaseGraphics() }
    canvas.selectFirstLibraryItem()
    XCTAssertEqual(canvas.libraryLetter, "#")
    XCTAssertEqual(canvas.shelfRange, 0..<1)
    var seen = [String]()
    for _ in 0..<7 {
      seen.append("\(canvas.libraryLetter ?? "-") \(canvas.selectedLibraryItem?.title ?? "-") \(canvas.shelfRange)")
      XCTAssertTrue(canvas.handleHomeNavigation(.move(.right)))
    }
    XCTAssertEqual(seen, ["# 9 Years 0..<1", "A Alpha 1..<3", "A Ark 1..<3", "B Bolt 3..<4", "C Civ 4..<6", "C Cuphead 4..<6", "C Cuphead 4..<6"])
    XCTAssertTrue(canvas.handleHomeNavigation(.move(.left)))
    XCTAssertTrue(canvas.handleHomeNavigation(.move(.left)))
    XCTAssertTrue(canvas.handleHomeNavigation(.move(.left)))
    XCTAssertEqual(canvas.selectedLibraryItem?.title, "Ark", "back to the end of the previous letter")
  }

  @MainActor func testTheBarIsAQuickFilterForControllerKeyboardAndMouse() throws {
    let canvas = try canvas(["Alpha", "Ark", "Bolt", "Civ", "Cuphead", "Zelda"].map { game($0) })
    defer { canvas.releaseGraphics() }
    canvas.selectFirstLibraryItem()
    canvas.redraw(); canvas.renderDisplayTick()
    var focus: String? { canvas.interactionSnapshot.focus }
    canvas.handleHomeNavigation(.move(.down))
    XCTAssertEqual(focus, "hub.primary")
    canvas.handleHomeNavigation(.move(.down))
    XCTAssertEqual(focus, "hub.letters")
    canvas.handleHomeNavigation(.move(.down))
    XCTAssertEqual(focus, "hub.letters", "nothing below")
    for title in ["Bolt", "Civ", "Zelda", "Zelda"] {
      canvas.handleHomeNavigation(.move(.right))
      XCTAssertEqual(canvas.selectedLibraryItem?.title, title)
      XCTAssertEqual(focus, "hub.letters")
    }
    canvas.handleHomeNavigation(.move(.left))
    XCTAssertEqual(canvas.selectedLibraryItem?.title, "Civ", "the first game of the letter, not its last")
    canvas.handleHomeNavigation(.move(.up))
    XCTAssertEqual(focus, "hub.primary")
    canvas.handleHomeNavigation(.move(.down))
    canvas.handleHomeNavigation(.cancel)
    XCTAssertEqual(focus, canvas.selectedLibraryItem?.id)
    XCTAssertEqual(canvas.libraryTab, .browse, "B only leaves the bar")
    canvas.toggleAlphabet()
    XCTAssertEqual(focus, "hub.letters")
    var actions = 0
    canvas.onAction = { _ in actions += 1 }
    canvas.handleHomeNavigation(.activate)
    XCTAssertEqual(focus, canvas.selectedLibraryItem?.id)
    XCTAssertEqual(actions, 0, "the first press returns to the row and does not start a game")
    canvas.toggleAlphabet(); canvas.toggleAlphabet()
    XCTAssertEqual(focus, canvas.selectedLibraryItem?.id)
    // The pointer reaches the letters with games and only these.
    canvas.redraw(); canvas.renderDisplayTick()
    let letters = canvas.interactionSnapshot.hits.filter { $0.id.hasPrefix("hub.letter.") }
    XCTAssertEqual(letters.map(\.id), ["A", "B", "C", "Z"].map { "hub.letter." + $0 })
    for hit in letters {
      XCTAssertGreaterThanOrEqual(hit.rect.minY + 2, canvas.libraryGeometry.primary.maxY)
      XCTAssertTrue(canvas.bounds.contains(hit.rect))
    }
    let window = ReadyWindow(contentRect: canvas.bounds, styleMask: [.borderless], backing: .buffered, defer: false)
    window.contentView = canvas
    func click(_ rect: CGRect) throws {
      let point = canvas.convert(CGPoint(x: rect.midX, y: rect.midY), to: nil)
      for type in [NSEvent.EventType.leftMouseDown, .leftMouseUp] {
        let event = try XCTUnwrap(NSEvent.mouseEvent(with: type, location: point, modifierFlags: [], timestamp: 0,
          windowNumber: window.windowNumber, context: nil, eventNumber: 0, clickCount: 1, pressure: 1))
        if type == .leftMouseDown { canvas.mouseDown(with: event) } else { canvas.mouseUp(with: event) }
      }
    }
    try click(letters[3].rect)
    XCTAssertEqual(canvas.selectedLibraryItem?.title, "Zelda")
    try click(letters[0].rect)
    XCTAssertEqual(canvas.selectedLibraryItem?.title, "Alpha")
  }

  @MainActor func testHomeAndEmptyResultsHaveNoBar() throws {
    let canvas = try canvas(["Alpha", "Arkanoid", "Bolt"].map { game($0) })
    defer { canvas.releaseGraphics() }
    XCTAssertTrue(canvas.showsAlphabet)
    canvas.query = "Ark"
    XCTAssertEqual(canvas.libraryAlphabet.rows, [.init(letter: "A", first: 0, count: 1)])
    canvas.toggleAlphabet()
    canvas.query = "nothing"
    canvas.selectFirstLibraryItem()
    XCTAssertFalse(canvas.showsAlphabet)
    canvas.redraw(); canvas.renderDisplayTick()
    XCTAssertNotEqual(canvas.interactionSnapshot.focus, "hub.letters", "the focus never stays on something hidden")
    canvas.query = ""
    canvas.selectFirstLibraryItem()
    XCTAssertEqual(canvas.selectedLibraryItem?.title, "Alpha")
    canvas.toggleAlphabet()
    canvas.switchLibrary(to: .home, sound: false)
    XCTAssertFalse(canvas.showsAlphabet)
    XCTAssertEqual(canvas.shelfRange.lowerBound, 0)
    canvas.redraw(); canvas.renderDisplayTick()
    XCTAssertNotEqual(canvas.interactionSnapshot.focus, "hub.letters")
    canvas.toggleAlphabet()
    XCTAssertNotEqual(canvas.interactionSnapshot.focus, "hub.letters", "Home has no bar")
  }

  @MainActor func testRowsChangeWithoutBlankFramesAndCanTurnBack() {
    let rows = LibraryRows<CALayer>()
    func show(_ letter: String, forward: Bool = true, animate: Bool = true) {
      rows.show(letter, forward: forward, travel: 54, animate: animate)
      rows.keep([letter])
      _ = rows.tile(letter) { CALayer() }
    }
    show("A", animate: false)
    let first = rows.tiles["A"]
    XCTAssertEqual(rows.leavingLetters, [])
    show("B")
    XCTAssertEqual(rows.leavingLetters, ["A"])
    XCTAssertEqual(rows.layer.sublayers?.count, 2)
    XCTAssertEqual(rows.tiles["B"]?.superlayer?.affineTransform().ty, 0)
    XCTAssertEqual(first?.superlayer?.affineTransform().ty, -54, "forward leaves upwards")
    let slide = rows.tiles["B"]?.superlayer?.animation(forKey: "slide") as? CABasicAnimation
    XCTAssertEqual(slide?.fromValue as? CGFloat, 54)
    XCTAssertEqual(slide?.duration, 0.2)
    show("A", forward: false)
    XCTAssertTrue(rows.tiles["A"] === first, "a row that is still leaving returns with its covers")
    XCTAssertEqual(rows.leavingLetters, ["B"])
    for letter in ["C", "D", "E", "F"] { show(letter) }
    XCTAssertEqual(rows.leavingLetters, ["D", "E"])
    XCTAssertEqual(rows.layer.sublayers?.count, 3)
    show("F")
    XCTAssertEqual(rows.leavingLetters, ["D", "E"], "the same letter does not restart anything")
    show("G", animate: false)
    XCTAssertEqual(rows.leavingLetters, [])
    XCTAssertEqual(rows.layer.sublayers?.count, 1)
    XCTAssertEqual(Array(rows.tiles.keys), ["G"])
    XCTAssertNil(rows.tiles["G"]?.superlayer?.animationKeys())
  }

  /// The monitor receives the letters and the start of the next rows. It never
  /// receives the whole library.
  @MainActor func testTheMonitorKnowsEveryRowAndTheStartOfTheNextOnes() throws {
    let letters = (0..<26).map { String(UnicodeScalar(UInt8(65 + $0))) }
    let canvas = try canvas((0..<2000).map { game("\(letters[$0 % 26]) Title \($0)", id: "g\($0)", installed: false) })
    let model = try DisplayLibraryState(canvas: canvas)
    defer { model.close(); canvas.releaseGraphics() }
    canvas.externalLibraryActive = true
    func read() throws -> [String: Any] {
      try model.write(page: "library", activeGame: "")
      let data = try Data(contentsOf: model.model)
      XCTAssertLessThan(data.count, 100_000)
      return try XCTUnwrap(JSONSerialization.jsonObject(with: data) as? [String: Any])
    }
    for letter in ["A", "M", "Z", "B"] {
      canvas.selectLetter(letter)
      let json = try read(), index = try XCTUnwrap(json["hubIndex"] as? Int), first = try XCTUnwrap(json["hubFirst"] as? Int)
      let rows = try XCTUnwrap(json["hubRows"] as? [[String: Any]])
      XCTAssertEqual(rows.compactMap { $0["letter"] as? String }, letters)
      let place = try XCTUnwrap(letters.firstIndex(of: letter))
      XCTAssertEqual(rows[place]["first"] as? Int, first + index)
      // One step in the bar shows covers without waiting for an answer.
      let window = first..<first + (json["libraryItems"] as! [Any]).count
      let parts = try XCTUnwrap(json["hubNear"] as? [[String: Any]])
      for next in [place - 1, place + 1] where rows.indices.contains(next) {
        let start = try XCTUnwrap(rows[next]["first"] as? Int)
        let near = parts.first { $0["first"] as? Int == start }
        XCTAssertTrue((window.contains(start) && window.contains(start + 15)) || (near?["items"] as? [Any])?.count == 16, letter)
        if let id = (near?["items"] as? [[String: Any]])?.first?["id"] as? String { XCTAssertEqual(canvas.libraryItems[start].id, id) }
      }
    }
    canvas.switchLibrary(to: .home, sound: false)
    XCTAssertEqual((try read()["hubRows"] as? [Any])?.count, 0)
  }

  static let measures: [(Int, Int, CGFloat, [CGFloat])] = [
    (1440, 810, 1, [112, 730, 36, 439, 180, 2332, 32, 16]), (900, 620, 1, [70, 556, 28, 274, 120, 1452, 25, 11]),
    (760, 480, 1, [60, 416, 28, 231, 120, 1216, 25, 11]), (960, 540, 1.5, [75, 475, 29, 293, 150, 1539, 27, 14]),
    (1280, 720, 1.5, [101, 644, 40, 390, 200, 2053, 36, 18]), (783, 539, 1.15, [62, 475, 28, 238, 120, 1255, 25, 11]),
    (1920, 1080, 1, [149, 974, 48, 584, 240, 3104, 42, 22]), (2560, 1440, 1, [201, 1297, 59, 726, 300, 3858, 52, 27]),
    (1800, 1012, 0.8, [144, 910, 36, 440, 180, 2339, 32, 16]),
  ]
}
