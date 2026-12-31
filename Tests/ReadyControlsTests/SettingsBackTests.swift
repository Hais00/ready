// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore
import Metal
import XCTest

@testable import ReadyLauncher

/// The arrow of Settings leaves Settings. B and Escape agree with it, once a
/// menu or a page inside the category is closed.
final class SettingsBackTests: XCTestCase {
  @MainActor private func withLibrary(_ check: (AppDelegate, ReadyWindow) throws -> Void) throws {
    _ = NSApplication.shared
    guard let device = MTLCreateSystemDefaultDevice() else { throw XCTSkip("No Metal device") }
    let root = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
    let app = AppDelegate(project: root, paths: LauncherPaths(root: root))
    let frame = CGRect(x: 0, y: 0, width: 1240, height: 760)
    let window = ReadyWindow(contentRect: frame, styleMask: .borderless, backing: .buffered, defer: false)
    window.isReleasedWhenClosed = false
    app.window = window
    app.session = SessionManager(paths: app.paths, project: root, runtimeRoot: root)
    app.canvas = MetalCanvas(frame: frame, device: device,
      artworkCache: ArtworkCache(directory: nil, networkEnabled: false))
    window.contentView = app.canvas
    defer {
      _ = app.pages.detachForSession()
      app.canvas.releaseGraphics()
      window.contentView = nil
      window.close()
    }
    try check(app, window)
  }

  @MainActor private func arrow(_ app: AppDelegate) throws -> ReadySettingsTabButton {
    let surface = try XCTUnwrap(app.pages.displaySurface)
    let header = try XCTUnwrap(surface.subviews.first { $0.identifier?.rawValue == "ready.settings.navigation" })
    return try XCTUnwrap(header.subviews.compactMap { $0 as? ReadySettingsTabButton }.first)
  }

  @MainActor private func section(_ app: AppDelegate, _ section: SettingsPageSection) {
    app.beginSettingsSection(section)
    app.pages.present(title: section.title, message: "", content: NSView(), actions: []) { _ in }
    app.pages.layoutCurrentNow()
  }

  @MainActor func testArrowReturnsToTheLibraryTabFromAnyCategory() throws {
    try withLibrary { app, _ in
      for tab in [LibraryTab.home, .browse] {
        app.canvas.switchLibrary(to: tab, sound: false)
        app.settings()
        section(app, .storage)
        section(app, .hud)
        app.settings()
        section(app, .network)
        try arrow(app).activate()
        XCTAssertEqual(app.canvas.section, .library)
        XCTAssertEqual(app.canvas.libraryTab, tab)
        XCTAssertFalse(app.pages.isPresenting)
        XCTAssertNil(app.settingsBack)
      }
    }
  }

  @MainActor func testArrowReturnsToTheSocialTabBeneath() throws {
    try withLibrary { app, _ in
      app.showReadyRequests()
      app.settings()
      XCTAssertEqual(app.canvas.section, .settings)
      section(app, .controllers)
      try arrow(app).activate()
      XCTAssertEqual(app.canvas.section, .steamAccount)
      XCTAssertEqual(app.pages.displayContent.selected, "requests")
      // The next visit starts from Social again, not from a former screen.
      app.canvas.section = .library
      app.navigateToLibrary()
      app.settings()
      XCTAssertNil(app.settingsBack)
    }
  }

  @MainActor func testArrowReturnsToAGamePageAndFallsBackWhenItIsGone() throws {
    try withLibrary { app, _ in
      app.state.games = [Game(id: "game-1", store: .local, storeID: "", title: "Prova",
        variants: [GameVariant(id: "variant-1", platform: .windows)])]
      app.showGameDetails(id: "game-1")
      XCTAssertEqual(app.gameDetailID, "game-1")
      app.settings()
      section(app, .recording)
      try arrow(app).activate()
      XCTAssertEqual(app.canvas.section, .utility)
      XCTAssertEqual(app.gameDetailID, "game-1")

      app.settings()
      section(app, .storage)
      app.state.games = []
      try arrow(app).activate()
      XCTAssertEqual(app.canvas.section, .library)
      XCTAssertFalse(app.pages.isPresenting)
    }
  }

  @MainActor func testAPageThatItsSectionDoesNotIdentifyIsReopened() throws {
    try withLibrary { app, _ in
      var reopened = 0
      @MainActor func open() {
        app.beginPage(.utility)
        app.pageReopening = { reopened += 1; MainActor.assumeIsolated { open() } }
        app.pages.present(title: "Cloud", message: "", content: NSView(), actions: []) { _ in }
      }
      open()
      app.settings()
      section(app, .display)
      XCTAssertTrue(app.pages.backFromSettings())
      XCTAssertEqual(reopened, 1)
      XCTAssertEqual(app.canvas.section, .utility)
    }
  }

  @MainActor func testBackClosesANestedPageFirstAndTheArrowDoesNot() throws {
    try withLibrary { app, _ in
      for useArrow in [false, true] {
        var returned = 0, cancelled = 0
        app.beginSettingsSection(.hud, onBack: { returned += 1; app.navigateToLibrary() })
        app.pages.present(title: "HUD", message: "", content: NSView(), actions: []) { _ in }
        app.pages.present(title: "Conferma", message: "", content: NSView(),
          actions: [.init("Annulla", role: .cancel)]) { _ in cancelled += 1 }
        app.pages.layoutCurrentNow()
        if useArrow {
          try arrow(app).activate()
          XCTAssertEqual([cancelled, returned], [1, 1])
          XCTAssertEqual(app.canvas.section, .library)
        } else {
          XCTAssertTrue(app.pages.handleController(.cancel))
          XCTAssertEqual([cancelled, returned], [1, 0])
          XCTAssertEqual(app.settingsPageSection, .hud)
          XCTAssertEqual(app.canvas.section, .settings)
          XCTAssertTrue(app.pages.handleController(.cancel))
          XCTAssertEqual(returned, 1)
        }
      }
    }
  }

  @MainActor func testAPageInsideACategoryLeadsBackToItsCategory() throws {
    try withLibrary { app, _ in
      var parent = 0
      @MainActor func open() {
        app.beginSettingsSection(.storage)
        app.pages.nestSettings { parent += 1; MainActor.assumeIsolated { self.section(app, .storage) } }
        app.pages.present(title: "Motori", message: "", content: NSView(),
          actions: [.init("Indietro", role: .cancel)]) { _ in }
        app.pages.layoutCurrentNow()
      }
      app.settings()
      open()
      XCTAssertTrue(app.pages.backFromSettings())
      XCTAssertEqual(parent, 1)
      XCTAssertEqual(app.settingsPageSection, .storage)
      open()
      // The selected category is a way back for the pointer.
      XCTAssertTrue(app.pages.selectSettingsTab("storage"))
      XCTAssertEqual(parent, 2)
      open()
      let button = try XCTUnwrap(app.pages.displayDocument?.subviews.compactMap { $0 as? NSButton }.first { $0.title == "Indietro" })
      button.performClick(nil)
      XCTAssertEqual(parent, 3)
      open()
      try arrow(app).activate()
      XCTAssertEqual(parent, 3)
      XCTAssertEqual(app.canvas.section, .library)
    }
  }

  @MainActor func testArrowClosesAnOpenMenuAndLeaves() throws {
    try withLibrary { app, window in
      app.beginSettingsSection(.network)
      let content = NSView(frame: CGRect(x: 0, y: 0, width: 500, height: 80))
      let menu = MetalDropdownButton(frame: CGRect(x: 0, y: 0, width: 240, height: 30))
      menu.addItems(withTitles: ["Uno", "Due"])
      content.addSubview(menu)
      app.pages.present(title: "", message: "", content: content, actions: []) { _ in }
      app.pages.layoutCurrentNow()
      let face = try XCTUnwrap(menu.focusableControl as? ReadyPageActionControl)
      face.activate()
      XCTAssertTrue(window.firstResponder is MetalDropdownOverlay)
      XCTAssertTrue(app.pages.exitSettings())
      XCTAssertEqual(app.canvas.section, .library)
      XCTAssertFalse(app.canvas.subviews.contains { $0 is MetalDropdownOverlay })
    }
  }

  /// The arrow uses the moving line of the header, like the tools beside it.
  @MainActor func testArrowIsUnderlinedLikeTheOtherHeaderControls() throws {
    try withLibrary { app, window in
      let canvas = try XCTUnwrap(app.canvas)
      app.settings()
      section(app, .hud)
      canvas.renderDisplayTick()
      XCTAssertNil(canvas.headerIndicatorFrame)
      let back = try arrow(app)
      let frame = canvas.convert(back.bounds, from: back)
      let line = canvas.headerTabs.indicator(back: frame)
      XCTAssertEqual(line.midX, frame.midX, accuracy: 1)
      XCTAssertEqual(line.minY, canvas.headerTabs.tabs[0].underline.minY)
      XCTAssertEqual(line.height, 2.5)

      let event = try XCTUnwrap(NSEvent.enterExitEvent(with: .mouseEntered,
        location: back.convert(CGPoint(x: 20, y: 20), to: nil), modifierFlags: [], timestamp: 0,
        windowNumber: window.windowNumber, context: nil, eventNumber: 1, trackingNumber: 1, userData: nil))
      canvas.pointerInput()
      back.mouseEntered(with: event)
      canvas.renderDisplayTick()
      XCTAssertEqual(canvas.headerIndicatorFrame, line)
      back.mouseExited(with: event)
      canvas.renderDisplayTick()
      XCTAssertNil(canvas.headerIndicatorFrame)

      // From the sidebar with a pad: up to the arrow, right to the tools.
      let row = back.superview?.subviews.compactMap { $0 as? NSScrollView }.first?.documentView?.subviews.first
      XCTAssertTrue(window.makeFirstResponder(row))
      XCTAssertTrue(app.pages.handleController(.move(.up)))
      XCTAssertTrue(window.firstResponder === back)
      canvas.renderDisplayTick()
      XCTAssertEqual(canvas.headerIndicatorFrame, line)
      XCTAssertTrue(app.pages.handleController(.move(.right)))
      canvas.renderDisplayTick()
      XCTAssertGreaterThan(try XCTUnwrap(canvas.headerIndicatorFrame).minX, 600)

      // Nothing else is painted behind the arrow when it has the focus.
      XCTAssertTrue(window.makeFirstResponder(back))
      let picture = try XCTUnwrap(back.bitmapImageRepForCachingDisplay(in: back.bounds))
      back.cacheDisplay(in: back.bounds, to: picture)
      XCTAssertEqual(picture.colorAt(x: picture.pixelsWide / 8, y: picture.pixelsHigh / 8)?.alphaComponent ?? 0, 0)
    }
  }
}
