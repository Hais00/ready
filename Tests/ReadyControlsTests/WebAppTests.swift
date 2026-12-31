// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import Darwin
import ReadyHostedView
import WebKit
import LauncherCore
import XCTest
@testable import ReadyLauncher

extension XCTestCase {
  /// Use an isolated profile with a user-installed site and no icon network requests.
  @MainActor func launcherWithSavedSite() throws -> (AppDelegate, ReadyWebApp) {
    let root = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString, isDirectory: true)
    addTeardownBlock { try? FileManager.default.removeItem(at: root) }
    let app = AppDelegate(project: root, paths: LauncherPaths(root: root))
    var library = try WebAppLibrary(paths: app.paths, profile: app.state.activeProfile)
    let site = try library.install(URL(string: "https://music.example/")!, name: "Music")
    try library.storeIcon(nil, for: site.id)
    return (app, .installed(site))
  }
}

final class WebAppTests: XCTestCase {
  func testHomeOnlyIncludesBrowserAndSitesTheUserInstalled() {
    func home(_ apps: [InstalledWebApp]) -> [ReadyWebApp] {
      LibraryHubItem.list(tab: .home, games: [], running: [], open: [], loading: nil, preferred: nil,
                          query: "", webApps: apps).compactMap(\.web)
    }
    let site = InstalledWebApp(id: UUID(), name: "Music", url: URL(string: "https://music.example/")!)
    XCTAssertEqual(home([]), [.browser])
    XCTAssertEqual(home([site]), [.browser, .installed(site)])
  }

  func testSurfaceWritesOnlyChangedRectanglesAndUnlinks() throws {
    let name = "/rw-" + UUID().uuidString.replacingOccurrences(of: "-", with: "").prefix(24).lowercased()
    XCTAssertNil(ReadyWebFrameCreate("/invalid", 3, 5))
    XCTAssertNil(ReadyWebFrameCreate(name, UInt32(ReadyWebMaxWidth + 1), 5))
    let width = 300, height = 180, stride = width + 2
    let writer = try XCTUnwrap(ReadyWebFrameCreate(name, UInt32(width), UInt32(height)))
    var input = [UInt32](repeating: 0xff224466, count: stride * height)
    func send() -> Int {
      input.withUnsafeBytes { ReadyWebFramePublish(writer, $0.baseAddress, stride * 4, $0.count) }
    }
    XCTAssertEqual(send(), width * height * 4)
    XCTAssertEqual(send(), 0)
    input[width] = 0xff123456 // row padding
    XCTAssertEqual(send(), 0)
    input[0] = 0xffffffff
    XCTAssertEqual(send(), 4)
    input[3 * stride + 2] ^= 0x33
    input[4 * stride + 6] ^= 0x44
    input[179 * stride + 299] ^= 0x55
    XCTAssertEqual(send(), 5 * 2 * 4 + 4)
    XCTAssertEqual(send(), 0)
    ReadyWebFrameClose(writer)
    let next = try XCTUnwrap(ReadyWebFrameCreate(name, UInt32(width), UInt32(height)))
    ReadyWebFrameClose(next)
  }

  @MainActor private func waitUntil(file: StaticString = #filePath, line: UInt = #line, _ predicate: () -> Bool) throws {
    let timeout: TimeInterval = 8
    let until = Date().addingTimeInterval(timeout)
    while !predicate() && Date() < until { RunLoop.main.run(until: Date().addingTimeInterval(0.02)) }
    _ = try XCTUnwrap(predicate() ? true : nil, "Timed out waiting for the WebKit fixture", file: file, line: line)
  }

  @MainActor func testNavigationKeepsPlaybackButClosesOldProfile() throws {
    _ = NSApplication.shared
    guard let device = MTLCreateSystemDefaultDevice() else { throw XCTSkip("No Metal device") }
    let (app, saved) = try launcherWithSavedSite()
    let rect = CGRect(x: 0, y: 0, width: 1240, height: 760)
    app.window = ReadyWindow(contentRect: rect, styleMask: .borderless, backing: .buffered, defer: false)
    app.canvas = MetalCanvas(frame: rect, device: device, artworkCache: ArtworkCache(directory: nil, networkEnabled: false))
    app.window.contentView = app.canvas
    let preview = """
      <script>
      navigator.mediaSession.metadata = new MediaMetadata({title:'Nocturne',artist:'Test'});
      navigator.mediaSession.playbackState = 'playing';
      navigator.mediaSession.setActionHandler('pause', () => { navigator.mediaSession.playbackState = 'paused'; });
      </script>
      """
    var count = 0
    app.webApps = WebApps(app: app, dataStore: { _ in .nonPersistent() }, searchIcon: { _ in nil }) { tab in
      count += 1
      tab.view.loadHTMLString(tab.service == saved ? preview : "<p>Example</p>", baseURL: tab.service.home)
    }
    defer {
      app.webApps.reset()
      app.window.contentView = nil
      app.canvas.releaseGraphics()
    }
    // A menu-bar open does not first select a web tile. The game used to
    // retain its widgets after returning to Home through this path.
    app.canvas.state.games = [Game(id:"demo",store:.local,storeID:"demo",title:"Demo",
      variants:[GameVariant(id:"Win",platform:.windows,installed:true)])]
    app.canvas.gameInterfaceMode = true
    app.canvas.currentGameID = "demo"
    app.canvas.runningGames = [.init(id:"demo",title:"Demo")]
    app.canvas.showHome(gameID:"demo")
    let games = GameSessionPageView(gameID:"demo",title:"Demo",embeddedOnHome:true)
    app.gameSessionPage = games
    app.pages.present(title:"",message:"",content:games,actions:[]){ _ in }
    XCTAssertTrue(app.canvas.showingSessionWidgets)
    app.action(.webApp(saved))
    XCTAssertNil(app.gameSessionPage)
    let first = try XCTUnwrap(app.pages.displayContent.view as? WebAppPage)
    try waitUntil { app.canvas.webApps.playback?.title == "Nocturne" }
    XCTAssertEqual(app.canvas.section, .webApp(saved))
    XCTAssertEqual(app.canvas.webApps.running, [saved])
    XCTAssertEqual(first.tab.view.frame, first.bounds)
    XCTAssertNil(first.capture.surface)
    app.webApps.returnToHome()
    XCTAssertNil(first.tab.view.window)
    XCTAssertFalse(app.canvas.showingSessionWidgets)
    XCTAssertEqual(app.canvas.selectedLibraryItem?.web, saved)
    XCTAssertFalse(app.pages.isDisplayingContent(games))
    app.canvas.gameInterfaceMode = false
    app.canvas.runningGames = []
    app.canvas.currentGameID = nil
    XCTAssertNil(app.canvas.webApps.page)
    XCTAssertEqual(app.canvas.webApps.running, [saved])
    XCTAssertEqual(app.canvas.webApps.playback?.artist, "Test")
    app.action(.media(.toggle))
    try waitUntil { app.canvas.webApps.playback?.playing == false }
    app.action(.webApp(.browser))
    XCTAssertEqual(app.canvas.webApps.running, [.browser, saved])
    app.action(.webApp(saved))
    let again = try XCTUnwrap(app.pages.displayContent.view as? WebAppPage)
    XCTAssertTrue(first.tab === again.tab)
    XCTAssertEqual(count, 2)
    XCTAssertEqual(app.canvas.webApps.running, [saved, .browser])
    XCTAssertEqual(again.tab.view.frame, again.bounds)
    app.webApps.interruptForGameHandoff()
    XCTAssertTrue(again.tab.view.window === app.window)
    app.webApps.dismissForGameHandoff()
    XCTAssertNil(again.tab.view.window)
    XCTAssertNil(app.canvas.webApps.page)
    XCTAssertEqual(app.canvas.section, .webApp(saved))
    XCTAssertEqual(app.canvas.webApps.running, [saved, .browser])
    app.webApps.returnToHome()
    app.webApps.close(saved)
    XCTAssertNil(app.canvas.webApps.page)
    XCTAssertNil(app.canvas.webApps.playback)
    XCTAssertEqual(app.canvas.section, .library)
    XCTAssertEqual(app.canvas.webApps.running, [.browser])
    app.action(.webApp(.browser))
    app.webApps.reset()
    XCTAssertNil(app.canvas.webApps.page)
    XCTAssertNil(app.canvas.webApps.playback)
    XCTAssertTrue(app.canvas.webApps.running.isEmpty)
  }

  @MainActor func testNativeFullscreenToolbarOnlyAppearsAtTheTop() throws {
    _ = NSApplication.shared
    let tab = WebAppTab(.installed(.init(id: UUID(), name: "Site", url: URL(string: "https://site.example/")!)),
                        store: .nonPersistent())
    let size = CGRect(x: 0, y: 0, width: 900, height: 640)
    let window = NSWindow(contentRect: size, styleMask: .borderless, backing: .buffered, defer: true)
    window.isReleasedWhenClosed = false
    let page = WebAppPage(tab: tab)
    page.frame = size
    window.contentView = page
    defer { window.contentView = nil; window.close(); tab.close() }
    page.layoutSubtreeIfNeeded()
    let toolbar = try XCTUnwrap(page.subviews.compactMap { $0 as? WebAppToolbar }.first)
    XCTAssertEqual(tab.view.frame, page.bounds)
    XCTAssertTrue(toolbar.isHidden)
    XCTAssertEqual(toolbar.frame, CGRect(x: 312, y: 12, width: 276, height: 48))
    page.updateToolbarPointer(CGPoint(x: 450, y: 240))
    XCTAssertTrue(toolbar.isHidden)
    page.updateToolbarPointer(CGPoint(x: 450, y: 8))
    XCTAssertFalse(toolbar.isHidden)
    XCTAssertTrue(toolbar.exposed)
    var action: WebAppAction?
    page.onAction = { action = $0 }
    let home = try XCTUnwrap(toolbar.subviews.compactMap { $0 as? NSButton }.first)
    home.performClick(nil)
    XCTAssertEqual(action, .home)
    page.isExternal = { true }
    page.updateRoute()
    XCTAssertTrue(toolbar.isHidden)
    XCTAssertFalse(toolbar.exposed)
    XCTAssertEqual(tab.view.frame, page.bounds)
  }

  @MainActor func testWebKitPlaybackAndVisibility() throws {
    _ = NSApplication.shared
    let tab = WebAppTab(.installed(.init(id: UUID(), name: "Site", url: URL(string: "https://site.example/")!)),
                        store: .nonPersistent())
    let window = NSWindow(contentRect: CGRect(x: 0, y: 0, width: 900, height: 620),
                          styleMask: .borderless, backing: .buffered, defer: false)
    window.isReleasedWhenClosed = false
    let page = WebAppPage(tab: tab)
    var external = false, presented = true
    page.isExternal = { external }
    page.isPresented = { presented }
    window.contentView = page
    defer {
      window.contentView = nil
      tab.close()
    }
    let html = """
      <!doctype html><meta charset="utf-8">
      <style>body{margin:0;background:#334455;height:2500px}button{width:200px;height:80px}</style>
      <button onclick="this.style.background='#990000';document.title='clicked'">Play</button>
      <input id="entry" oninput="document.title='typed'">
      <script>
      addEventListener("scroll", () => { if (window.scrollY > 0) document.title = "scrolled"; });
      navigator.mediaSession.metadata = new MediaMetadata({title:'Song',artist:'Artist'});
      navigator.mediaSession.playbackState = 'playing';
      navigator.mediaSession.setActionHandler('pause', () => { navigator.mediaSession.playbackState = 'paused'; });
      navigator.mediaSession.setActionHandler('nexttrack', () => {
        navigator.mediaSession.metadata = new MediaMetadata({title:'Next',artist:'Artist'});
      });
      </script>
      """
    tab.view.loadHTMLString(html, baseURL: tab.service.home)
    try waitUntil { tab.playback?.title == "Song" }
    XCTAssertNil(page.capture.surface)
    XCTAssertTrue(tab.playback?.playing == true)
    XCTAssertTrue(tab.playback?.next == true)
    tab.media(.toggle)
    try waitUntil { tab.playback?.playing == false }
    tab.media(.next)
    try waitUntil { tab.playback?.title == "Next" }
    external = true
    page.updateRoute()
    page.setExternalSize(width: 720, height: 480)
    var updates = [Int]()
    page.capture.onFrame = { _, bytes in updates.append(bytes) }
    try waitUntil { !updates.isEmpty }
    XCTAssertEqual(updates.first, 720 * 480 * 4)
    XCTAssertNotNil(page.model.surface)
    page.pointer([Substring(tab.token), "down", "0.1", "0.05", "0", "0"])
    page.pointer([Substring(tab.token), "up", "0.1", "0.05", "0", "0"])
    try waitUntil { tab.view.title == "clicked" }
    try waitUntil { updates.count > 1 }
    XCTAssertLessThan(updates.last ?? Int.max, 720 * 480 * 4)
    page.pointer([Substring(tab.token), "down", "0.35", "0.09", "0", "0"])
    page.pointer([Substring(tab.token), "up", "0.35", "0.09", "0", "0"])
    let key = try XCTUnwrap(NSEvent.keyEvent(with: .keyDown, location: .zero, modifierFlags: [],
      timestamp: ProcessInfo.processInfo.systemUptime, windowNumber: window.windowNumber,
      context: nil, characters: "x", charactersIgnoringModifiers: "x", isARepeat: false, keyCode: 7))
    tab.view.keyDown(with: key)
    try waitUntil { tab.view.title == "typed" }
    page.pointer([Substring(tab.token), "wheel", "0.5", "0.5", "0", "-120"])
    try waitUntil { tab.view.title == "scrolled" }
    presented = false
    page.updateRoute()
    let count = updates.count
    XCTAssertNil(page.capture.surface)
    RunLoop.main.run(until: Date().addingTimeInterval(0.2))
    XCTAssertEqual(updates.count, count)
    presented = true
    page.updateRoute()
    try waitUntil { updates.count > count }
    XCTAssertEqual(updates.last, 720 * 480 * 4)
    external = false
    page.updateRoute()
    XCTAssertNil(page.capture.surface)
    XCTAssertEqual(tab.view.frame.width, page.bounds.width)
  }
}
