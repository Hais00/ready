// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore
import Metal
import XCTest

@testable import ReadyLauncher

/// A server that never answers.
private final class SilentServer: URLProtocol {
  override class func canInit(with request: URLRequest) -> Bool { true }
  override class func canonicalRequest(for request: URLRequest) -> URLRequest { request }
  override func startLoading() {}
  override func stopLoading() {}
}

/// The picture behind Home while the selection moves.
final class LibraryBackdropTests: XCTestCase {
  private var folder: URL!

  override func setUpWithError() throws {
    folder = FileManager.default.temporaryDirectory.resolvingSymlinksInPath()
      .appendingPathComponent("ready-backdrop-" + UUID().uuidString, isDirectory: true)
    try FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true, attributes: [.posixPermissions: 0o700])
  }
  override func tearDown() { try? FileManager.default.removeItem(at: folder) }

  private func png(_ width: Int, _ height: Int, hue: CGFloat) throws -> Data {
    let context = try XCTUnwrap(CGContext(data: nil, width: width, height: height, bitsPerComponent: 8, bytesPerRow: 0,
      space: CGColorSpaceCreateDeviceRGB(), bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue))
    context.setFillColor(NSColor(hue: hue, saturation: 1, brightness: 1, alpha: 1).cgColor)
    context.fill(CGRect(x: 0, y: 0, width: width, height: height))
    return try XCTUnwrap(NSBitmapImageRep(cgImage: try XCTUnwrap(context.makeImage())).representation(using: .png, properties: [:]))
  }

  /// Games with an upright cover, and a wide picture unless named otherwise.
  private func library(_ ids: [String], coverOnly: Set<String> = []) throws -> [Game] {
    let store = ArtworkIndexStore(folder)
    var index = ArtworkDiskIndex()
    let games = try ids.enumerated().map { number, id -> Game in
      var game = Game(id: id, store: .local, storeID: id, title: id,
                      variants: [GameVariant(id: "win", platform: .windows, installed: true)])
      var metadata = [String: JSONValue]()
      for (key, width, height) in [("capsuleURL", 300, 450), ("heroURL", 1920, 620)] {
        if key == "heroURL", coverOnly.contains(id) { continue }
        let data = try png(width, height, hue: CGFloat(number) / CGFloat(ids.count) + (key == "heroURL" ? 0.03 : 0))
        let hash = ArtworkIndexStore.hash(data), address = "https://example.invalid/\(id)/\(key).png"
        XCTAssertTrue(store.saveObject(data, hash: hash))
        index.urls[address] = ArtworkURLRecord(hash: hash)
        metadata[key] = .string(address)
      }
      game.metadata = metadata
      return game
    }
    XCTAssertTrue(store.save(index))
    return games
  }

  @MainActor private func canvas(_ games: [Game], online: Bool = false) throws -> MetalCanvas {
    _ = NSApplication.shared
    let device = try XCTUnwrap(MTLCreateSystemDefaultDevice())
    let desc = MTLTextureDescriptor.texture2DDescriptor(pixelFormat: .bgra8Unorm, width: 1440, height: 810, mipmapped: false)
    desc.usage = [.renderTarget, .shaderRead]
    let network = URLSessionConfiguration.ephemeral
    network.protocolClasses = [SilentServer.self]
    let canvas = MetalCanvas(frame: CGRect(x: 0, y: 0, width: 1440, height: 810), device: device,
      artworkCache: ArtworkCache(directory: folder, session: URLSession(configuration: network), networkEnabled: online),
      offscreenShellTarget: try XCTUnwrap(device.makeTexture(descriptor: desc)))
    canvas.state.games = games
    canvas.showHome(gameID: games[0].id)
    return canvas
  }

  /// Every different picture seen until nothing changes any more.
  @MainActor private func watch(_ canvas: MetalCanvas, seconds: Double = 0.6) -> [CGSize?] {
    var seen = [CGSize?]()
    let end = Date(timeIntervalSinceNow: seconds)
    while Date() < end {
      canvas.prepareLibraryArtwork()
      let size = canvas.selectedLibraryArtwork().map { CGSize(width: $0.width, height: $0.height) }
      if seen.isEmpty || seen.last! != size { seen.append(size) }
      RunLoop.main.run(until: Date(timeIntervalSinceNow: 0.002))
    }
    return seen
  }

  private func upright(_ size: CGSize?) -> Bool { (size?.height ?? 0) > (size?.width ?? 1) }

  @MainActor func testSetupWarmsOnlyTwelveCoversFromDisk() throws {
    let ids = (0..<18).map { "cover-\($0)" }
    let games = try library(ids, coverOnly: Set(ids))
    let cache = ArtworkCache(directory: folder, networkEnabled: false)
    cache.startupActive = true
    cache.prepare(games: games)
    cache.warmStartupCards(games)
    let deadline = Date().addingTimeInterval(4)
    while cache.pendingStartupCards(games) > 0 && Date() < deadline {
      RunLoop.main.run(until: Date().addingTimeInterval(0.01))
    }
    XCTAssertEqual(cache.pendingStartupCards(games), 0)
    XCTAssertEqual(ids.filter { cache.hasResidentImage(gameID: $0, role: .card) }, Array(ids.prefix(12)))
  }

  @MainActor func testTheCoverNeverStandsInForTheWidePicture() throws {
    let canvas = try canvas(library(["A", "B", "C", "D"]))
    defer { canvas.releaseGraphics() }
    for id in ["A", "B", "C", "D", "A"] {
      canvas.selectLibraryItem("game." + id, sound: false)
      let seen = watch(canvas)
      XCTAssertFalse(seen.contains(where: upright), "\(id) showed its cover first: \(seen)")
      XCTAssertEqual(seen.last??.width, 1920)
    }
  }

  @MainActor func testTheNextStepsAreReadAhead() throws {
    let canvas = try canvas(library(["A", "B", "C", "D"]))
    defer { canvas.releaseGraphics() }
    _ = watch(canvas)
    canvas.selectLibraryItem("game.B", sound: false)
    XCTAssertNotNil(canvas.selectedLibraryArtwork(), "the neighbour was ready before the step")
    _ = watch(canvas)
    for id in ["C", "A"] { XCTAssertTrue(canvas.artworkCache.hasResidentImage(gameID: id, role: .banner), id) }
  }

  @MainActor func testTheCoverServesAGameWithoutAWidePicture() throws {
    let canvas = try canvas(library(["A", "B"], coverOnly: ["B"]))
    defer { canvas.releaseGraphics() }
    _ = watch(canvas)
    canvas.selectLibraryItem("game.B", sound: false)
    XCTAssertTrue(upright(watch(canvas).last ?? nil))
    // Its address exists but nothing answers, as without a network.
    var games = canvas.state.games
    games[1].metadata?["heroURL"] = .string("https://example.invalid/missing.png")
    canvas.state.games = games
    canvas.refresh()
    canvas.selectLibraryItem("game.A", sound: false)
    canvas.selectLibraryItem("game.B", sound: false)
    XCTAssertTrue(upright(watch(canvas).last ?? nil), "a picture that cannot be read does not block the cover")
  }

  /// The decoded pictures have a memory limit. What is on screen stays.
  @MainActor func testTheShownPictureSurvivesTheMemoryLimit() throws {
    let ids = (0..<24).map { "G\($0)" }, games = try library(ids)
    let canvas = try canvas(games)
    defer { canvas.releaseGraphics() }
    _ = watch(canvas)
    let shown = try XCTUnwrap(canvas.selectedLibraryArtwork())
    var loaded = 0
    for game in games.dropFirst() where canvas.artworkCache.image(for: game, role: .banner, refresh: { loaded += 1 }) == nil {}
    let end = Date(timeIntervalSinceNow: 8)
    while loaded < 21, Date() < end {
      XCTAssertTrue(canvas.selectedLibraryArtwork() === shown)
      RunLoop.main.run(until: Date(timeIntervalSinceNow: 0.01))
    }
    XCTAssertGreaterThanOrEqual(loaded, 21)
    XCTAssertTrue(canvas.selectedLibraryArtwork() === shown)
    canvas.artworkCache.beginGameplay()
    XCTAssertNil(canvas.artworkCache.backdrop.image, "a game gets the memory back")
  }

  @MainActor func testALongRunDoesNotWaitForThePlacesItPassed() throws {
    let ids = (0..<30).map { "G\($0)" }
    let canvas = try canvas(library(ids))
    defer { canvas.releaseGraphics() }
    _ = watch(canvas)
    for id in ids.dropFirst() {
      canvas.selectLibraryItem("game." + id, sound: false)
      canvas.prepareLibraryArtwork()
      _ = canvas.libraryBackdrop()
    }
    let began = Date()
    while canvas.selectedLibraryArtwork() == nil, Date().timeIntervalSince(began) < 4 {
      RunLoop.main.run(until: Date(timeIntervalSinceNow: 0.002))
    }
    XCTAssertEqual(canvas.selectedLibraryArtwork()?.width, 1920)
    let skipped = ids[4..<26].filter { canvas.artworkCache.hasResidentImage(gameID: $0, role: .banner) }
    XCTAssertLessThan(skipped.count, 6, "read \(skipped)")
    print("BACKDROP long run", Date().timeIntervalSince(began))
  }

  @MainActor func testTheMonitorGetsTheRightFileAndKnowsWhenThereIsNone() throws {
    let canvas = try canvas(library(["A", "B", "C"], coverOnly: ["C"]))
    canvas.externalLibraryActive = true
    let model = try DisplayLibraryState(canvas: canvas)
    defer { model.close(); canvas.releaseGraphics() }
    var writes = [[String: Any]]()
    func write() throws -> [String: Any] {
      try model.write(page: "library", activeGame: "")
      let now = try XCTUnwrap(JSONSerialization.jsonObject(with: Data(contentsOf: model.model)) as? [String: Any])
      writes.append(now)
      return now
    }
    model.onArtworkChange = { _ = try? write() }
    canvas.onHubChange = { _ = try? write() }
    func settle(_ id: String, width: Int) throws {
      writes = []
      canvas.selectLibraryItem("game." + id, sound: false)
      let end = Date(timeIntervalSinceNow: 5)
      while (writes.last?["libraryHeroID"] as? String) != "game." + id, Date() < end {
        RunLoop.main.run(until: Date(timeIntervalSinceNow: 0.005))
      }
      XCTAssertEqual((writes.last?["libraryHero"] as? [String: Any])?["width"] as? Int, width, id)
      for state in writes {
        XCTAssertNil(state["libraryHeroAbsent"], id)
        if let hero = state["libraryHero"] as? [String: Any] { XCTAssertEqual(hero["width"] as? Int, width, id) }
      }
    }
    try settle("A", width: 1920)
    RunLoop.main.run(until: Date(timeIntervalSinceNow: 0.5))
    canvas.selectLibraryItem("game.B", sound: false)
    XCTAssertEqual(try write()["libraryHeroID"] as? String, "game.B", "the next file was written ahead")
    try settle("C", width: 300)
    canvas.selectLibraryItem("nav.browser", sound: false)
    let none = try write()
    XCTAssertEqual(none["libraryHeroAbsent"] as? String, canvas.selectedLibraryItem?.id)
    XCTAssertNil(none["libraryHero"])
  }

  /// The Mac's scene holds the last picture for the next one, but not for long.
  @MainActor func testTheSceneHoldsTheLastPictureOnlyForAMoment() throws {
    var games = try library(["A", "B", "C"], coverOnly: ["C"])
    games[2].metadata?["heroURL"] = .string("https://example.invalid/slow.png")
    let canvas = try canvas(games, online: true)
    defer { canvas.releaseGraphics() }
    let scene = LibraryScene(), parent = CALayer()
    parent.frame = canvas.bounds
    var finished = 0
    scene.onArtworkTransitionFinished = { finished += 1 }
    func update() { scene.update(parent: parent, canvas: canvas, animate: true) }
    func run(_ seconds: Double) {
      let end = Date(timeIntervalSinceNow: seconds)
      while Date() < end { update(); RunLoop.main.run(until: Date(timeIntervalSinceNow: 0.01)) }
    }
    let art = scene.artworkLayer, pictures = try XCTUnwrap(art.sublayers?.first as? PictureStack)
    run(0.8)
    XCTAssertTrue(scene.coversBackdrop)
    XCTAssertEqual(pictures.image?.width, 1920)
    canvas.selectLibraryItem("game.B", sound: false)
    for _ in 0..<40 {
      update()
      XCTAssertTrue(scene.coversBackdrop, "no shader between two pictures")
      XCTAssertEqual(art.opacity, 1)
      RunLoop.main.run(until: Date(timeIntervalSinceNow: 0.01))
    }
    XCTAssertEqual(pictures.sublayers?.count, 1)
    let second = pictures.key
    canvas.selectLibraryItem("game.C", sound: false)
    update()
    XCTAssertTrue(canvas.libraryBackdrop().waiting)
    XCTAssertEqual(pictures.key, second)
    XCTAssertTrue(scene.coversBackdrop, "a short wait is not visible")
    run(0.4)
    XCTAssertFalse(scene.coversBackdrop, "somebody else's picture leaves")
    XCTAssertEqual(art.opacity, 0)
    run(0.5)
    XCTAssertNil(pictures.image)
    finished = 0
    canvas.selectLibraryItem("game.A", sound: false)
    run(0.8)
    XCTAssertTrue(scene.coversBackdrop)
    XCTAssertGreaterThan(finished, 0, "the shader rests again")
  }

  /// The layers themselves: one opaque picture below, the next above it.
  @MainActor func testPicturesDissolveWithoutAGap() throws {
    let stack = PictureStack()
    stack.fit(CGRect(x: 0, y: 0, width: 100, height: 50))
    func image(_ hue: CGFloat) throws -> CGImage {
      try XCTUnwrap(NSBitmapImageRep(data: png(8, 4, hue: hue))?.cgImage)
    }
    stack.show(try image(0), key: "a", fade: 0.34)
    XCTAssertTrue(stack.solid, "the first one needs no picture below")
    for (n, key) in ["b", "c", "d", "e", "f"].enumerated() {
      stack.show(try image(CGFloat(n) / 6), key: key, fade: 0.34)
      XCTAssertTrue(stack.solid)
      XCTAssertLessThanOrEqual(stack.sublayers?.count ?? 0, 5)
    }
    XCTAssertEqual(stack.key, "f")
    stack.show(try image(0.9), key: "g", fade: 0)
    XCTAssertEqual(stack.sublayers?.count, 1)
    stack.clear()
    XCTAssertFalse(stack.solid)
    XCTAssertNil(stack.image)
  }
}
