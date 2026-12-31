// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore
import Metal
import XCTest

@testable import ReadyLauncher

final class GameLaunchFailureTests: XCTestCase {
  private static let long = "Il runtime Wine Linux ha perso il collegamento con la scheda grafica durante la creazione della finestra del gioco."

  private func game(_ id: String, _ store: Store = .local, installed: Bool = true, title: String? = nil) -> Game {
    Game(id: id, store: store, storeID: id, title: title ?? id,
         variants: [GameVariant(id: "win", platform: .windows, installed: installed)])
  }

  private func list(_ games: [Game], failures: [String: String], loading: String? = nil,
                    running: [ReadyShellRunningGame] = []) -> [LibraryHubItem] {
    LibraryHubItem.list(tab: .home, games: games, running: running, open: [], loading: loading,
                        failures: failures, preferred: nil, query: "")
  }

  @MainActor private func canvas(_ games: [Game]) throws -> MetalCanvas {
    _ = NSApplication.shared
    guard let device = MTLCreateSystemDefaultDevice() else { throw XCTSkip("No Metal device") }
    let desc = MTLTextureDescriptor.texture2DDescriptor(pixelFormat: .bgra8Unorm, width: 1440, height: 810, mipmapped: false)
    desc.usage = [.renderTarget, .shaderRead]
    let texture = try XCTUnwrap(device.makeTexture(descriptor: desc))
    let canvas = MetalCanvas(frame: CGRect(x: 0, y: 0, width: 1440, height: 810), device: device,
      artworkCache: ArtworkCache(directory: nil, networkEnabled: false), offscreenShellTarget: texture)
    canvas.state.games = games
    return canvas
  }

  func testTheButtonOfTheGameThatFailedTriesAgain() throws {
    let item = try XCTUnwrap(list([game("a"), game("b")], failures: ["b": "motivo"]).first { $0.gameID == "b" })
    XCTAssertEqual(item.failure, "motivo")
    XCTAssertTrue(item.subtitle.contains(loc("Avvio non riuscito")))
    guard case .primaryGame("b") = item.primaryAction else { return XCTFail("The button does not start the game") }
    XCTAssertNil(list([game("a"), game("b")], failures: ["b": "motivo"]).first { $0.gameID == "a" }?.failure)
    let json = try XCTUnwrap(JSONSerialization.jsonObject(with: JSONEncoder().encode(item)) as? [String: Any])
    XCTAssertEqual(json["failure"] as? String, "motivo")
  }

  func testALaunchInProgressOrARunningGameShowsNoFailure() {
    let games = [game("a")], failures = ["a": "motivo"]
    XCTAssertNil(list(games, failures: failures, loading: "a").first?.failure)
    XCTAssertNil(list(games, failures: failures, running: [.init(id: "a", title: "a")]).first?.failure)
  }

  func testAMergedTitleKeepsTheEditionThatFailed() throws {
    let games = [game("s", .steam, title: "Sample"), game("e", .epic, title: "Sample")]
    let merged = GameDeduplication.deduplicate(games)
    XCTAssertEqual(merged.count, 1)
    let item = try XCTUnwrap(list(merged, failures: ["e": "motivo"]).first)
    XCTAssertEqual(item.failure, "motivo")
    guard case .primaryGame("e") = item.primaryAction else { return XCTFail("It would start the other store's edition") }
  }

  @MainActor func testTheFailureEndsWithTheNextLaunchAndWithTheProfile() throws {
    let canvas = try canvas([game("a")])
    defer { canvas.releaseGraphics() }
    var changes = 0
    canvas.onHubChange = { changes += 1 }
    canvas.launchFailures["a"] = "motivo"
    XCTAssertEqual(canvas.libraryItems.first?.failure, "motivo")
    XCTAssertEqual(changes, 1)
    canvas.launchFailures["a"] = nil
    XCTAssertNil(canvas.libraryItems.first?.failure)
    canvas.launchFailures["a"] = "motivo"
    canvas.state.activeProfile = UUID()
    XCTAssertTrue(canvas.launchFailures.isEmpty)
  }

  @MainActor func testOnlyLongWordsMoveAndNeverWithReducedMotion() {
    let marquee = MarqueeLayer()
    marquee.frame = CGRect(x: 0, y: 0, width: 150, height: 44)
    marquee.show("Errore", size: 17, scale: 2, still: false)
    XCTAssertFalse(marquee.moving)
    marquee.show(Self.long, size: 17, scale: 2, still: false)
    XCTAssertTrue(marquee.moving)
    marquee.show(Self.long, size: 17, scale: 2, still: true)
    XCTAssertFalse(marquee.moving)
    marquee.clear()
    XCTAssertFalse(marquee.moving)
  }

  func testTheWordsStayInsideTheButton() {
    for size in [CGSize(width: 176, height: 48), CGSize(width: 220, height: 58), CGSize(width: 440, height: 116)] {
      let parts = GameLaunchFailure.layout(size)
      XCTAssertLessThanOrEqual(parts.sign.maxX, parts.words.minX)
      XCTAssertLessThan(parts.words.maxX, size.width)
      XCTAssertGreaterThan(parts.words.width, size.width * 0.5)
    }
    XCTAssertEqual(GameLaunchFailure.line(" una\n\nriga  sola "), "una riga sola")
    XCTAssertEqual(GameLaunchFailure.line("\n"), loc("Avvio non riuscito"))
  }

  @MainActor func testTheDetailPageShowsTheFailureInItsButton() throws {
    _ = NSApplication.shared
    let view = GameDetailView(game: game("a"), artwork: ArtworkCache(directory: nil, networkEnabled: false), profile: UUID())
    XCTAssertNil(view.displayContent.primaryFailure)
    view.launchFailure = Self.long
    view.update(game: game("a"), jobs: [])
    XCTAssertEqual(view.displayContent.primaryFailure, Self.long)
    XCTAssertEqual(view.displayContent.status, Self.long)
    XCTAssertTrue(view.displayContent.primaryEnabled)
    var started = 0
    view.onPlay = { _ in started += 1 }
    view.activateDisplayPrimary()
    XCTAssertEqual(started, 1)
    view.protectDuringGame(runningGameID: "a")
    XCTAssertNil(view.displayContent.primaryFailure)
    view.protectDuringGame(runningGameID: nil)
    view.launchFailure = nil
    view.update(game: game("a"), jobs: [])
    XCTAssertNil(view.displayContent.primaryFailure)
  }

  @MainActor private func withLibrary(_ check: (AppDelegate) throws -> Void) throws {
    _ = NSApplication.shared
    guard let device = MTLCreateSystemDefaultDevice() else { throw XCTSkip("No Metal device") }
    let root = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
    let app = AppDelegate(project: root, paths: LauncherPaths(root: root))
    let frame = CGRect(x: 0, y: 0, width: 1440, height: 810)
    let window = ReadyWindow(contentRect: frame, styleMask: .borderless, backing: .buffered, defer: false)
    window.isReleasedWhenClosed = false
    app.window = window
    app.canvas = MetalCanvas(frame: frame, device: device, artworkCache: ArtworkCache(directory: nil, networkEnabled: false))
    window.contentView = app.canvas
    app.connectLibraryNavigation()
    app.canvas.state.games = [game("a"), game("b")]
    defer {
      _ = app.pages.detachForSession()
      app.canvas.releaseGraphics()
      window.contentView = nil
      window.close()
    }
    try check(app)
  }

  @MainActor func testAFailureOpensNoPageAndNoBand() throws {
    try withLibrary { app in
      app.canvas.showHome(gameID: "b")
      app.showLaunchFailure(LauncherError.failed("motivo"), gameID: "b")
      XCTAssertFalse(app.pages.isPresenting)
      XCTAssertFalse(app.canvas.messageIsError)
      XCTAssertEqual(app.canvas.selectedLibraryItem?.gameID, "b")
      XCTAssertEqual(app.canvas.selectedLibraryItem?.failure, "motivo")
      // What stops the session afterwards does not hide the reason.
      app.showLaunchFailure(LauncherError.failed("Avvio annullato."), gameID: "b", keepingEarlier: true)
      XCTAssertEqual(app.canvas.selectedLibraryItem?.failure, "motivo")
    }
  }

  @MainActor func testAnErrorWhileTheTileLoadsBelongsToItsGame() throws {
    try withLibrary { app in
      app.canvas.showHome(gameID: "a")
      app.canvas.loadingGameID = "a"
      app.launchSplash = GameLaunchSplash(game: game("a"), profileID: app.state.activeProfile, backgroundPreparation: true)
      app.showError(LauncherError.unavailable("Steam non risponde."))
      XCTAssertNil(app.launchSplash)
      XCTAssertNil(app.canvas.loadingGameID)
      XCTAssertFalse(app.pages.isPresenting)
      XCTAssertEqual(app.canvas.selectedLibraryItem?.failure, "Steam non risponde.")
    }
  }

  func testAWindowsExitCodeIsNotACrash() {
    for status: Int32 in [0, 1, 2, 3, 53, 75, 137, 143, 208, 255] { XCTAssertFalse(SessionManager.crashed(status), "\(status)") }
    for signal: Int32 in [SIGILL, SIGABRT, SIGBUS, SIGSEGV] { XCTAssertTrue(SessionManager.crashed(128 + signal)) }
  }

  private enum Silent: Error { case somethingInside(Int) }
  private struct Spoken: LocalizedError { let errorDescription: String? }

  func testEveryErrorHasATextInEveryLanguage() {
    defer { Localization.override(nil) }
    let errors: [Error] = [
      NSError(domain: NSPOSIXErrorDomain, code: Int(ENOSPC)), NSError(domain: NSPOSIXErrorDomain, code: 9999),
      CocoaError(.fileReadNoPermission), CocoaError(.featureUnsupported), URLError(.timedOut), URLError(.badURL),
      NSError(domain: NSOSStatusErrorDomain, code: -50), Silent.somethingInside(7), LauncherError.busy,
    ]
    for error in errors {
      var seen = Set<String>()
      for language in ReadyLanguage.allCases {
        Localization.override(language)
        let text = locError(error)
        XCTAssertFalse(text.isEmpty)
        XCTAssertFalse(text.contains("%1$@"), text)
        XCTAssertFalse(text.contains("couldn’t be completed"), text)
        seen.insert(text)
      }
      XCTAssertEqual(seen.count, ReadyLanguage.allCases.count, "\(error): \(seen)")
    }
    Localization.override(.italian)
    XCTAssertEqual(locError(Spoken(errorDescription: "testo proprio")), "testo proprio")
    XCTAssertTrue(locError(Silent.somethingInside(7)).contains("somethingInside(7)"))
    XCTAssertEqual(locError(NSError(domain: "ready.test", code: 1, userInfo: [NSLocalizedDescriptionKey: "testo dentro"])), "testo dentro")
    let wrapped = NSError(domain: NSCocoaErrorDomain, code: 512, userInfo: [NSUnderlyingErrorKey: NSError(domain: NSPOSIXErrorDomain, code: Int(EROFS))])
    XCTAssertEqual(locError(wrapped), systemText(posix: Int(EROFS)))
  }
}
