// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import Metal
import LauncherCore
import XCTest
@testable import ReadyLauncher

final class DisplayLaunchArtworkTests: XCTestCase {
  func testLinuxVSyncIsOptOutAndScopedToVerifiedEdition() throws {
    let owner = UUID(), suite = "ready.tests.vsync." + owner.uuidString
    let prefs = try XCTUnwrap(UserDefaults(suiteName: suite))
    defer { prefs.removePersistentDomain(forName: suite) }
    let scan = InstallationAntiCheat(providers: [.easyAntiCheat], scanComplete: true,
      protectedBootstrap: true, linuxX64Launcher: "test.exe", linuxX64LauncherSHA256: String(repeating: "1", count: 64))
    let variant = GameVariant(id: "win", platform: .windows, architecture: .x86_64,
      executable: "/test.exe", installed: true, antiCheat: scan)
    let game = Game(id: "demo", store: .epic, storeID: "test", title: "Test")
    let steam = Game(id: game.id, store: .steam, storeID: game.storeID, title: game.title)
    typealias Choice = ReadyWineBackendChoice
    XCTAssertTrue(Choice.vsyncEnabled(owner, game, variant, defaults: prefs))
    Choice.saveVSync(false, owner, game, variant, defaults: prefs)
    XCTAssertFalse(Choice.vsyncEnabled(owner, game, variant, defaults: prefs))
    XCTAssertTrue(Choice.vsyncEnabled(UUID(), game, variant, defaults: prefs))
    XCTAssertTrue(Choice.vsyncEnabled(owner, steam, variant, defaults: prefs))
    var changed = variant
    changed.antiCheat = nil
    XCTAssertTrue(Choice.vsyncEnabled(owner, game, changed, defaults: prefs))
    Choice.saveVSync(true, owner, game, variant, defaults: prefs)
    XCTAssertTrue(Choice.vsyncEnabled(owner, game, variant, defaults: prefs))
  }

  func testRetryAfterFailedLaunchDoesNotWaitForDetachedPage() async {
    await MainActor.run {
      _ = NSApplication.shared
      let rect = CGRect(x: 0, y: 0, width: 900, height: 620)
      let window = ReadyWindow(contentRect: rect, styleMask: [.borderless], backing: .buffered, defer: false)
      let root = NSView(frame: rect), detail = NSView(frame: rect), hero = NSView(frame: rect)
      window.contentView = root
      root.addSubview(detail)
      detail.addSubview(hero)
      let play = NSButton()
      hero.addSubview(play)
      let game = Game(id: "retry", store: .epic, storeID: "test", title: "Retry")
      let lease = GameHeroTransitionLease(gameID: game.id, hero: hero, owner: detail, primary: play,
        fadeViews: [], isCurrent: { detail.window === window }, layers: { [] }, layout: { _ in },
        loading: { _, _ in }, failure: { _ in }, onRestore: {}, onDiscard: {}, displayTicksEnabled: false)
      let splash = GameLaunchSplash(game: game, heroLease: lease)
      splash.frame = rect
      root.addSubview(splash)
      XCTAssertTrue(lease.mount(in: splash))
      lease.setExpanded(to: rect)
      splash.prepareRetry()
      XCTAssertTrue(splash.canReuseForRetry)
      detail.removeFromSuperview()
      XCTAssertFalse(splash.canReuseForRetry)
      splash.finish()
      let fallback = GameLaunchSplash(game: game, artwork: ArtworkCache(directory: nil, networkEnabled: false))
      var started = false
      fallback.afterHeroExpansion { started = true }
      XCTAssertTrue(started)
      fallback.finish()
    }
  }

  func testArtworkSurvivesPageDetachUntilPresentation() async throws {
    try await MainActor.run {
      _ = NSApplication.shared
      guard let device = MTLCreateSystemDefaultDevice() else { throw XCTSkip("No Metal device") }
      let rect = CGRect(x: 0, y: 0, width: 900, height: 620)
      let window = ReadyWindow(contentRect: rect, styleMask: [.borderless], backing: .buffered, defer: false)
      let canvas = MetalCanvas(frame: rect, device: device,
                               artworkCache: ArtworkCache(directory: nil, networkEnabled: false))
      let model = try DisplayLibraryState(canvas: canvas)
      defer { model.close(); canvas.releaseGraphics() }
      let probe = DisplayLibraryProbe(window: window, placement: HostedWindowPlacement(window: window), library: model)
      let content = DisplayGameDetailContent(title: "Example", summary: "Summary", description: "",
        facts: "", dlc: "", version: "", storage: "", status: "", primaryTitle: "Play", primaryEnabled: true, progress: nil)
      let context = try XCTUnwrap(CGContext(data: nil, width: 192, height: 80, bitsPerComponent: 8,
        bytesPerRow: 0, space: CGColorSpaceCreateDeviceRGB(), bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue))
      context.setFillColor(NSColor.orange.cgColor)
      context.fill(CGRect(x: 0, y: 0, width: 192, height: 80))
      let banner = try XCTUnwrap(context.makeImage())
      let profile = canvas.state.activeProfile
      var live: DisplayLibraryState.Detail? = .init(content: content, image: banner, aspectFit: false)
      model.detailContent = { game, owner in game == "one" && owner == profile ? live : nil }
      @MainActor func read() throws -> [String: Any] {
        model.settle() // The files are written behind the change.
        return try XCTUnwrap(JSONSerialization.jsonObject(with: Data(contentsOf: model.model)) as? [String: Any])
      }
      probe.showDetail(gameID: "one")
      let original = try XCTUnwrap(try read()["gameHero"] as? [String: Any])
      let url = try XCTUnwrap((original["source"] as? String).flatMap(URL.init(string:)))
      probe.beginLaunchMotion(gameID: "one", duration: 0.32)
      let motion = try XCTUnwrap(try read()["launchMotion"] as? [String: Any])
      // Mirror onWillLaunch and the page refresh before either first-frame callback.
      live = nil
      canvas.artworkCache.beginGameplay()
      probe.showLibrary()
      probe.setGameSessionActive(true)
      canvas.runningGames = [.init(id: "one", title: "Example")]
      probe.updateLibrary()
      let waiting = try read()
      XCTAssertEqual(waiting["page"] as? String, "game")
      XCTAssertEqual((waiting["launchMotion"] as? [String: Any])?["id"] as? String, motion["id"] as? String)
      XCTAssertEqual((waiting["gameDetail"] as? [String: Any])?["title"] as? String, "Example")
      XCTAssertEqual((waiting["gameHero"] as? [String: Any])?["source"] as? String, url.absoluteString)
      XCTAssertEqual(waiting["gameHeroAspectFit"] as? Bool, false)
      XCTAssertTrue(FileManager.default.fileExists(atPath: url.path))
      probe.finishLaunchMotion()
      let presented = try read()
      XCTAssertNil(presented["launchMotion"])
      XCTAssertNil(presented["gameHero"])
      XCTAssertFalse(FileManager.default.fileExists(atPath: url.path))

      // A late banner can still arrive, but a subsequent launch cannot inherit it.
      live = .init(content: content, image: nil, aspectFit: true)
      probe.beginLaunchMotion(gameID: "one", duration: 0.32)
      XCTAssertNil(try read()["gameHero"])
      live = .init(content: content, image: banner, aspectFit: false)
      probe.updateLibrary()
      live = nil
      probe.showLibrary()
      XCTAssertNotNil(try read()["gameHero"])
      probe.showDetail(gameID: "two")
      probe.beginLaunchMotion(gameID: "two", duration: 0.32)
      XCTAssertNil(try read()["gameHero"])
    }
  }
}
