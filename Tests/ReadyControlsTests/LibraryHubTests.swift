// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore
import Metal
import XCTest

@testable import ReadyLauncher

final class LibraryHubTests: XCTestCase {
  private func game(_ id: String, _ store: Store = .local, installed: Bool = true, title: String? = nil) -> Game {
    Game(id: id, store: store, storeID: id, title: title ?? id,
         variants: [GameVariant(id: "win", platform: .windows, installed: installed)])
  }

  @MainActor private func canvas(width: Int = 1440, height: Int = 810, cache: ArtworkCache? = nil) throws -> MetalCanvas {
    _ = NSApplication.shared
    guard let device = MTLCreateSystemDefaultDevice() else { throw XCTSkip("No Metal device") }
    let desc = MTLTextureDescriptor.texture2DDescriptor(pixelFormat:.bgra8Unorm, width:width, height:height, mipmapped:false)
    desc.usage = [.renderTarget, .shaderRead]
    let texture = try XCTUnwrap(device.makeTexture(descriptor:desc))
    return MetalCanvas(frame:CGRect(x:0,y:0,width:width,height:height), device:device,
      artworkCache:cache ?? ArtworkCache(directory:nil, networkEnabled:false), offscreenShellTarget:texture)
  }

  func testHomeSeparatesAppsAndInstallsFromStoreCatalogue() {
    let games = [game("U", .steam, installed:false, title:"Uninstalled"), game("B",.epic), game("Local"),
                 game("C", .gog), game("D", .amazon)]
    let active = [ReadyShellRunningGame(id:"C",title:"C")]
    let site = InstalledWebApp(id: UUID(), name: "Chat", url: URL(string: "https://chat.example/")!)
    let saved = ReadyWebApp.installed(site)
    let home = LibraryHubItem.list(tab:.home, games:games, running:active, open:[saved, .browser],
                                  loading:nil, preferred:saved.dockID, query:"", webApps:[site])
    XCTAssertEqual(home.prefix(3).map(\.id), [saved.dockID,"game.C","nav.browser"])
    XCTAssertTrue(home.prefix(3).allSatisfy(\.active))
    XCTAssertEqual(home.compactMap(\.gameIndex), [3,1,2,4])
    XCTAssertTrue(home.allSatisfy(\.installed))
    guard case .closeWebApp(let entry)? = home.first?.secondaryAction else { return XCTFail("Missing close") }
    XCTAssertEqual(entry, saved)
    guard case .resumeGame("C") = home[1].primaryAction else { return XCTFail("Missing resume") }
    let all = LibraryHubItem.list(tab:.browse, games:games, running:active, open:[.browser],
                                 loading:nil, preferred:"game.C", query:"")
    // The running game keeps its place in the alphabet.
    XCTAssertEqual(all.compactMap(\.gameID), ["B","C","D","Local","U"])
    XCTAssertEqual(all.compactMap(\.gameIndex), [1,3,4,2,0])
    XCTAssertFalse(all.contains { $0.web != nil })
    XCTAssertEqual(all[1].active, true)
    XCTAssertFalse(all[4].installed)
    XCTAssertEqual(all[4].primary,loc("Installa"))
  }

  @MainActor func testMergedEditionRetainsIdentityAndRespectsActiveProfile() throws {
    let canvas = try canvas()
    defer { canvas.releaseGraphics() }
    let epic = game("e",.epic,title:"Sample")
    let steam = game("s",.steam,title:"Sample")
    var other = game("private",.epic,title:"Uninstalled")
    other.profileIDs = [UUID()]
    canvas.state.games = [steam, epic, other, game("owned",.gog,installed:false,title:"Uninstalled")]
    XCTAssertEqual(canvas.libraryItems.compactMap(\.gameID), ["s"])
    canvas.loadingGameID = epic.id
    XCTAssertEqual(canvas.selectedLibraryItem?.id, "game.e")
    guard case .cancelGameLaunch("e")? = canvas.selectedLibraryItem?.primaryAction else {
      return XCTFail("An in-flight Epic launch must cancel the Epic edition")
    }
    canvas.runningGames = [.init(id:epic.id,title:epic.title)]
    XCTAssertEqual(canvas.selectedLibraryItem?.loading, true)
    canvas.loadingGameID = nil
    canvas.currentGameID = epic.id
    canvas.gameInterfaceMode = true
    canvas.showHome(gameID:epic.id)
    XCTAssertTrue(canvas.showingSessionWidgets)
    guard case .resumeGame("e")? = canvas.selectedLibraryItem?.primaryAction else { return XCTFail("Wrong session") }
    canvas.switchLibrary(to:.browse, sound:false)
    XCTAssertFalse(canvas.showingSessionWidgets)
    XCTAssertEqual(canvas.libraryItems.map(\.installed), [true,false])
    XCTAssertNil(canvas.libraryItems.first(where:{ $0.gameID == other.id }))
  }

  @MainActor func testBackgroundPreparationAllowsNavigationAndReturnsToTheRunningItem() throws {
    let canvas = try canvas()
    defer { canvas.releaseGraphics() }
    canvas.state.games = [game("A"),game("B"),game("C",.gog,installed:false)]
    canvas.loadingGameID = "B"
    XCTAssertEqual(canvas.selectedLibraryItem?.gameID,"B")
    XCTAssertEqual(canvas.libraryItems.filter(\.loading).count,1)
    XCTAssertTrue(canvas.handleHomeNavigation(.move(.right)))
    XCTAssertEqual(canvas.selectedLibraryItem?.gameID, "A")
    XCTAssertTrue(canvas.handleHomeNavigation(.nextStore))
    XCTAssertEqual(canvas.libraryTab, .browse)
    XCTAssertTrue(canvas.handleHomeNavigation(.move(.right)))
    XCTAssertEqual(canvas.selectedLibraryItem?.loading,true)
    XCTAssertTrue(canvas.handleHomeNavigation(.previousStore))
    XCTAssertEqual(canvas.libraryTab, .home)
    canvas.webApps.running = [.browser]
    canvas.showHome(webApp:.browser)
    XCTAssertEqual(canvas.libraryItems.first?.web,.browser)
    XCTAssertEqual(canvas.selectedLibraryItem?.active,true)
    XCTAssertFalse(canvas.showingSessionWidgets)
    canvas.runningGames = [.init(id:"B", title:"B")]
    canvas.loadingGameID = nil
    canvas.gameInterfaceMode = true
    canvas.currentGameID = "B"
    canvas.showHome(gameID:"B")
    XCTAssertEqual(canvas.libraryItems.prefix(2).map(\.id), ["game.B","nav.browser"])
    XCTAssertTrue(canvas.showingSessionWidgets)
    var widgets = 0
    canvas.onHomeWidgets = { widgets += 1 }
    XCTAssertTrue(canvas.handleHomeNavigation(.move(.down)))
    XCTAssertEqual(widgets,1)
    XCTAssertTrue(canvas.handleHomeNavigation(.move(.right)))
    XCTAssertFalse(canvas.showingSessionWidgets)
    XCTAssertTrue(canvas.handleHomeNavigation(.move(.left)))
    XCTAssertTrue(canvas.showingSessionWidgets)
  }

  func testGamesAreBookCoversAndAppsAreSquares() {
    let layout = LibraryGeometry(size: CGSize(width: 1440, height: 810))
    let game = layout.tile(0, selected: 0, square: false), app = layout.tile(1, selected: 0, square: true)
    let last = layout.tile(2, selected: 0, square: false)
    XCTAssertEqual(game.size, CGSize(width: 168, height: 252))
    XCTAssertEqual(app.size, CGSize(width: 108, height: 108))
    XCTAssertEqual(last.size, CGSize(width: 108, height: 162))
    XCTAssertEqual(layout.tile(1, selected: 1, square: true).size, CGSize(width: 168, height: 168))
    // Different heights hang from one top edge.
    XCTAssertEqual(Set([game, app, last].map(\.minY)), [layout.rowY])
    XCTAssertEqual(app.minX, game.maxX + layout.gap)
    XCTAssertEqual(last.minX, app.maxX + layout.gap)
    // The selected tile always starts at the margin, whatever precedes it.
    XCTAssertEqual(layout.tile(2, selected: 2, square: false).minX, layout.margin)
    XCTAssertEqual(layout.tile(1, selected: 2, square: true).maxX, layout.margin - layout.gap)
    XCTAssertEqual(layout.rowHeight, game.height)
    // Even the smallest window keeps the title below the tallest cover.
    for size in [CGSize(width: 900, height: 620), CGSize(width: 1280, height: 720), CGSize(width: 2560, height: 1080)] {
      let layout = LibraryGeometry(size: size)
      XCTAssertGreaterThan(layout.titleY, layout.rowY + layout.rowHeight + 23)
    }
  }

  /// The old code changed the filter object in place. Core Animation kept
  /// its first radius, so a departing Home never became soft.
  func testBlurRadiusFollowsEveryStep() {
    let layer = CALayer()
    layer.setGaussianBlur(0)
    XCTAssertNil(layer.filters)
    for radius in [0.5, 6, 12, 3] as [CGFloat] {
      layer.setGaussianBlur(radius)
      XCTAssertEqual((layer.value(forKeyPath: "filters.gaussian.inputRadius") as? NSNumber)?.doubleValue, Double(radius))
      XCTAssertEqual(layer.filters?.count, 1)
    }
    layer.setGaussianBlur(0)
    XCTAssertNil(layer.filters)
  }

  func testABusyMainThreadDoesNotMakeTheBackgroundJump() {
    var clock = BackdropClock()
    XCTAssertFalse(clock.running)
    XCTAssertEqual(clock.advance(to: 100), 0)
    XCTAssertEqual(clock.advance(to: 100.04), 0.04, accuracy: 1e-6)
    XCTAssertEqual(clock.advance(to: 100.9), 0.04 + BackdropClock.longestStep, accuracy: 1e-6)
    XCTAssertEqual(clock.advance(to: 100.94), 0.08 + BackdropClock.longestStep, accuracy: 1e-6)
  }

  func testBackdropMoodIsStableDistinctAndEased() {
    let a = BackdropMood("nav.browser"), b = BackdropMood("nav.web-chat")
    XCTAssertEqual(a, BackdropMood("nav.browser"))
    XCTAssertNotEqual(a, b)
    XCTAssertTrue((a.values + b.values).allSatisfy { abs($0) <= 1 })
    // Similar names must not look alike.
    let near = zip(BackdropMood("game.demo1").values, BackdropMood("game.demo2").values).map { abs($0 - $1) }
    XCTAssertGreaterThan(near.reduce(0, +), 0.3)
    var motion = BackdropMotion()
    motion.move(to: a.values, at: 10, animated: false)
    XCTAssertEqual(motion.value(at: 10).x, Float(a.values[0]))
    motion.move(to: b.values, at: 20, animated: true)
    XCTAssertEqual(motion.value(at: 20).x, Float(a.values[0]), accuracy: 0.001)
    XCTAssertTrue(motion.moving(at: 20.5))
    XCTAssertFalse(motion.moving(at: 21.2))
    XCTAssertEqual(motion.value(at: 22).x, Float(b.values[0]), accuracy: 0.001)
    // The clock belongs to the drift alone: an item never moves it, and it
    // never leaves the part of the cycle where bands fill the picture.
    for hour in stride(from: Float(0), to: 86_400, by: 977) {
      XCTAssertEqual(CanvasColorBackdrop.drift(hour), 17.75, accuracy: 6.65)
    }
    XCTAssertEqual(CanvasColorBackdrop.drift(0), 24.39, accuracy: 0.001)
  }

  @MainActor func testLiveAppKitRailUsesTopLeftCoordinatesAndPausesForExternalRendering() throws {
    let canvas = try canvas()
    let window = ReadyWindow(contentRect:canvas.bounds,styleMask:[.borderless],backing:.buffered,defer:false)
    window.contentView = canvas
    defer { canvas.releaseGraphics() }
    canvas.state.games = (0..<200).map { game("Title \($0)") }
    canvas.redraw()
    canvas.renderDisplayTick()
    let root = try XCTUnwrap(canvas.layer?.sublayers?.first { $0.name == "Ready.home" })
    XCTAssertTrue(canvas.layer?.isGeometryFlipped == true)
    XCTAssertFalse(root.isGeometryFlipped, "The flipped AppKit parent already uses top-left coordinates")
    let geometry = LibraryGeometry(size:canvas.bounds.size)
    let selected = try XCTUnwrap(canvas.selectedLibraryItem)
    let tile = try XCTUnwrap(canvas.interactionSnapshot.hits.first { $0.id == selected.id })
    XCTAssertEqual(tile.rect, geometry.tile(0,selected:0,square:false))
    XCTAssertLessThan(tile.rect.maxY,canvas.bounds.midY)
    XCTAssertLessThan(canvas.visibleLibraryIDs.count,24)
    let before = canvas.renderTicks
    canvas.externalLibraryActive = true
    canvas.selectLibraryItem("game.Title 99",sound:false)
    canvas.redraw()
    canvas.renderDisplayTick()
    XCTAssertTrue(canvas.visibleLibraryIDs.isEmpty)
    XCTAssertNil(root.superlayer)
    XCTAssertEqual(canvas.renderTicks,before)
    canvas.externalLibraryActive = false
    canvas.renderDisplayTick()
    XCTAssertTrue(canvas.visibleLibraryIDs.contains("game.Title 99"))
    XCTAssertLessThan(canvas.visibleLibraryIDs.count,24)
    XCTAssertEqual(canvas.renderTicks,before+1)
  }

  @MainActor func testProjectionUsesSparseGameIndicesAndDoesNotExportProfileData() throws {
    let canvas = try canvas()
    let model = try DisplayLibraryState(canvas:canvas)
    defer { model.close(); canvas.releaseGraphics() }
    canvas.state.games = (0..<100).map { game("Game \($0)",.epic,installed:$0 % 40 == 0) }
    canvas.webApps.running = [.browser]
    canvas.showHome(webApp:.browser)
    canvas.loadingGameID = "Game 80"
    canvas.externalLibraryActive = true
    try model.write(page:"library",activeGame:"")
    let data = try Data(contentsOf:model.model)
    let json = try XCTUnwrap(JSONSerialization.jsonObject(with:data) as? [String:Any])
    let items = try XCTUnwrap(json["libraryItems"] as? [[String:Any]])
    let games = canvas.visibleGames
    XCTAssertEqual(json["libraryTab"] as? String,"home")
    XCTAssertEqual(json["hubIndex"] as? Int,0)
    XCTAssertEqual(items.count,4)
    XCTAssertEqual(items.compactMap { $0["web"] as? String }, ["browser"])
    XCTAssertEqual(items[0]["gameIndex"] as? Int,80)
    XCTAssertEqual(items[0]["loading"] as? Bool,true)
    XCTAssertEqual(items[1]["web"] as? String,"browser")
    for item in items {
      if let index = item["gameIndex"] as? Int {
        XCTAssertEqual(item["gameID"] as? String,games[index].id)
      } else { XCTAssertNotNil(item["web"]) }
    }
    XCTAssertFalse(String(decoding:data,as:UTF8.self).contains(canvas.state.activeProfile.uuidString))
    XCTAssertEqual(canvas.renderTicks,0)
    canvas.switchLibrary(to:.browse,sound:false)
    canvas.query = "Game 9"
    canvas.selectLibraryItem("game.Game 99",sound:false)
    let snapshot = canvas.captureSnapshot()
    canvas.showHome(webApp:.browser)
    canvas.restoreSnapshot(snapshot)
    XCTAssertEqual(canvas.libraryTab,.browse)
    XCTAssertEqual(canvas.query,"Game 9")
    XCTAssertEqual(canvas.selectedLibraryItem?.gameID,"Game 99")
  }

  @MainActor func testLargeStoreDoesNotRepublishTheEntireCatalogueOnEveryStep() throws {
    let canvas = try canvas()
    let model = try DisplayLibraryState(canvas:canvas)
    defer { model.close(); canvas.releaseGraphics() }
    canvas.externalLibraryActive = true
    canvas.state.games = (0..<2000).map { game("Title \($0)",.epic,installed:false) }
    canvas.switchLibrary(to:.browse,sound:false)
    for position in [0, 63, 64, 907, 1999, 0] {
      let id = "game.Title \(position)"
      canvas.selectLibraryItem(id,sound:false)
      try model.write(page:"library",activeGame:"")
      let data = try Data(contentsOf:model.model)
      XCTAssertLessThan(data.count,100_000)
      let json = try XCTUnwrap(JSONSerialization.jsonObject(with:data) as? [String:Any])
      let list = try XCTUnwrap(json["libraryItems"] as? [[String:Any]])
      XCTAssertLessThanOrEqual(list.count,96)
      let first = try XCTUnwrap(json["hubFirst"] as? Int)
      let index = try XCTUnwrap(json["hubIndex"] as? Int)
      XCTAssertEqual(json["hubCount"] as? Int,2000)
      XCTAssertTrue(list.indices.contains(index))
      XCTAssertEqual(list[index]["id"] as? String,id)
      XCTAssertEqual(position, first + index)
    }
  }

  @MainActor func testSlowCoverCannotPaintAnotherTileAfterNavigation() throws {
    let folder = FileManager.default.temporaryDirectory.resolvingSymlinksInPath()
      .appendingPathComponent("ready-rail-" + UUID().uuidString, isDirectory:true)
    try FileManager.default.createDirectory(at:folder, withIntermediateDirectories:true, attributes:[.posixPermissions:0o700])
    defer { try? FileManager.default.removeItem(at:folder) }
    let store = ArtworkIndexStore(folder)
    var index = ArtworkDiskIndex()
    let context = try XCTUnwrap(CGContext(data:nil, width:320, height:180, bitsPerComponent:8, bytesPerRow:0,
      space:CGColorSpaceCreateDeviceRGB(), bitmapInfo:CGImageAlphaInfo.premultipliedLast.rawValue))
    context.setFillColor(NSColor.orange.cgColor)
    context.fill(CGRect(x:0,y:0,width:320,height:180))
    let png = try XCTUnwrap(NSBitmapImageRep(cgImage:try XCTUnwrap(context.makeImage())).representation(using:.png,properties:[:]))
    let hash = ArtworkIndexStore.hash(png)
    XCTAssertTrue(store.saveObject(png,hash:hash))
    var illustrated = game("Art")
    illustrated.artworkURL = "https://example.invalid/fixture.png"
    index.urls[illustrated.artworkURL!] = ArtworkURLRecord(hash:hash)
    XCTAssertTrue(store.save(index))
    let art = ArtworkCache(directory:folder, networkEnabled:false)
    let canvas = try canvas(cache:art)
    let model = try DisplayLibraryState(canvas:canvas)
    defer { model.close(); canvas.releaseGraphics() }
    canvas.externalLibraryActive = true
    canvas.state.games = [illustrated,game("No art")]
    canvas.showHome(gameID:"Art")
    func read() throws -> [String:Any] {
      try XCTUnwrap(JSONSerialization.jsonObject(with: Data(contentsOf:model.model)) as? [String:Any])
    }
    let published = expectation(description:"Artwork encoded off the main thread")
    var ready = false
    model.onArtworkChange = {
      do {
        try model.write(page:"library",activeGame:"")
        let current = try read()
        guard !ready, current["libraryHeroID"] as? String == "game.Art",
              let art = current["libraryHero"] as? [String:Any],
              let covers = current["libraryCovers"] as? [String:Any], covers["game.Art"] != nil else { return }
        ready = true
        XCTAssertEqual(art["width"] as? Int,320)
        published.fulfill()
      } catch { XCTFail("Could not read the exported hero") }
    }
    try model.write(page:"library",activeGame:"")
    wait(for:[published],timeout:4)
    canvas.selectLibraryItem("game.No art",sound:false)
    try model.write(page:"library",activeGame:"")
    XCTAssertNil(try read()["libraryHero"])
    canvas.selectLibraryItem("game.Art",sound:false)
    try model.write(page:"library",activeGame:"")
    XCTAssertEqual(try read()["libraryHeroID"] as? String,"game.Art")
    model.pauseShelf()
    try model.write(page:"library",activeGame:"")
    canvas.selectLibraryItem("nav.browser",sound:false)
    try model.write(page:"library",activeGame:"")
    RunLoop.main.run(until:Date(timeIntervalSinceNow:0.1))
    XCTAssertNil(try read()["libraryHero"])
    XCTAssertNil(try read()["libraryHeroID"])
  }

}
