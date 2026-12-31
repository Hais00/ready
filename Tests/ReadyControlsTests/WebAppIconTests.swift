// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import ImageIO
import LauncherCore
import Network
import UniformTypeIdentifiers
import XCTest
@testable import ReadyLauncher

final class WebAppIconTests: XCTestCase {
  private func image(_ side: Int, height: Int? = nil, opaque: Bool, color: CGColor = CGColor(srgbRed: 0.9, green: 0.2, blue: 0.1, alpha: 1)) -> CGImage {
    let h = height ?? side
    let context = CGContext(data: nil, width: side, height: h, bitsPerComponent: 8, bytesPerRow: 0,
                            space: CGColorSpace(name: CGColorSpace.sRGB)!,
                            bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue)!
    context.setFillColor(color)
    if opaque { context.fill(CGRect(x: 0, y: 0, width: side, height: h)) }
    else { context.fillEllipse(in: CGRect(x: side / 4, y: h / 4, width: side / 2, height: h / 2)) }
    return context.makeImage()!
  }

  private func encode(_ images: [CGImage], as type: UTType = .png) -> Data {
    let data = NSMutableData()
    let destination = CGImageDestinationCreateWithData(data, type.identifier as CFString, images.count, nil)!
    for image in images { CGImageDestinationAddImage(destination, image, nil) }
    XCTAssertTrue(CGImageDestinationFinalize(destination))
    return data as Data
  }

  func testPageLinksAndManifestAreParsed() throws {
    let html = """
      <!doctype html><html><head>
      <base href="https://cdn.example.com/static/">
      <link rel="icon" href="favicon-32.png" sizes="32x32" type="image/png">
      <link REL='shortcut icon' href='/favicon.ico'>
      <link rel="apple-touch-icon" href="touch.png?v=1&amp;x=2">
      <link rel="icon" type="image/svg+xml" href="logo.svg">
      <link rel="mask-icon" href="pinned.svg" color="#000">
      <link rel="manifest" href="/site.webmanifest">
      </head><body><link rel="icon" href="ignored.png" sizes="512x512"></body></html>
      """
    let found = WebAppIconSearch.links(html: html, base: URL(string: "https://example.com/app")!)
    XCTAssertEqual(found.manifest?.absoluteString, "https://cdn.example.com/site.webmanifest")
    XCTAssertEqual(found.icons.map(\.url.absoluteString), [
      "https://cdn.example.com/static/favicon-32.png", "https://cdn.example.com/favicon.ico",
      "https://cdn.example.com/static/touch.png?v=1&x=2", "https://cdn.example.com/static/logo.svg"])
    XCTAssertEqual(found.icons.map(\.size), [32, nil, 180, Int.max])
    XCTAssertEqual(found.icons[2].origin, .appleTouch)
    XCTAssertTrue(found.icons[3].vector)

    let manifest = Data("""
      {"icons":[{"src":"icons/192.png","sizes":"192x192","type":"image/png"},
                {"src":"icons/512.png","sizes":"512x512","purpose":"any maskable"},
                {"src":"icons/mono.png","sizes":"512x512","purpose":"monochrome"},
                {"src":"icons/mask.png","sizes":"512x512","purpose":"maskable"}]}
      """.utf8)
    let icons = WebAppIconSearch.manifest(manifest, base: URL(string: "https://example.com/site.webmanifest")!)
    XCTAssertEqual(icons.map(\.url.lastPathComponent), ["192.png", "512.png", "mask.png"])
    XCTAssertEqual(icons.map(\.maskable), [false, false, true])
    XCTAssertNil(WebAppIconSearch.size("garbage"))
    XCTAssertEqual(WebAppIconSearch.size("16x16 48x48  32x32"), 48)
    XCTAssertEqual(WebAppIconSearch.size("any"), Int.max)
  }

  func testRankingPrefersLargeDeclaredIcons() {
    let base = URL(string: "https://example.com/")!
    func c(_ name: String, _ size: Int?, _ origin: WebAppIconSearch.Candidate.Origin, maskable: Bool = false) -> WebAppIconSearch.Candidate {
      .init(url: base.appendingPathComponent(name), size: size, origin: origin, maskable: maskable)
    }
    let ranked = WebAppIconSearch.rank([
      c("favicon.ico", nil, .favicon), c("touch.png", 180, .appleTouch), c("huge.png", 2048, .manifest),
      c("small.png", 32, .link), c("mask512.png", 512, .manifest, maskable: true), c("any512.png", 512, .manifest),
      c("256.png", 256, .link), c("1024.png", 1024, .manifest), c("logo.svg", Int.max, .link),
      c("any512.png", 512, .manifest)])
    XCTAssertEqual(ranked.map(\.url.lastPathComponent),
                   ["any512.png", "mask512.png", "256.png", "1024.png", "logo.svg", "huge.png", "touch.png",
                    "small.png", "favicon.ico"])
  }

  func testDecodingKeepsResolutionTransparencyAndProportions() throws {
    let transparent = try XCTUnwrap(WebAppIcon.decode(encode([image(512, opaque: false)])))
    XCTAssertEqual(transparent.image.width, 512)
    XCTAssertTrue([.premultipliedLast, .premultipliedFirst, .last, .first].contains(transparent.image.alphaInfo))
    XCTAssertFalse(transparent.traits.fullBleed)
    XCTAssertTrue(transparent.displayable)

    let opaque = try XCTUnwrap(WebAppIcon.decode(encode([image(256, opaque: true)])))
    XCTAssertTrue(opaque.traits.fullBleed)
    XCTAssertEqual(opaque.traits.accent.0, 0.9, accuracy: 0.03)

    // A multi-resolution favicon gives its largest frame.
    let ico = try XCTUnwrap(WebAppIcon.decode(encode([image(16, opaque: true), image(256, opaque: false),
                                                       image(48, opaque: true)], as: .ico)))
    XCTAssertEqual(ico.pixels, 256)

    // Only pictures above 1024 pixels are reduced, keeping their aspect.
    let wide = try XCTUnwrap(WebAppIcon.decode(encode([image(2048, height: 1536, opaque: true)])))
    XCTAssertEqual(wide.image.width, 1024)
    XCTAssertEqual(wide.image.height, 768)
    XCTAssertNil(WebAppIcon.decode(encode([image(600, height: 100, opaque: true)])), "a banner is not an icon")

    let dark = try XCTUnwrap(WebAppIcon.decode(encode([image(128, opaque: false, color: CGColor(gray: 0.05, alpha: 1))])))
    XCTAssertTrue(dark.traits.dark)
    XCTAssertGreaterThan(dark.background.0, 0.8, "a dark glyph is shown on a light tile")

    let favicon = try XCTUnwrap(WebAppIcon.decode(encode([image(32, opaque: true)])))
    XCTAssertFalse(favicon.displayable, "a 32 pixel favicon becomes a monogram on its own color")

    let svg = Data(##"<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 20 10"><rect width="20" height="10" fill="#08f"/></svg>"##.utf8)
    let vector = try XCTUnwrap(WebAppIcon.decode(svg))
    XCTAssertEqual(vector.image.width, 512)
    XCTAssertEqual(vector.image.height, 256)
    XCTAssertNil(WebAppIcon.decode(Data("<html>not an image</html>".utf8)))
    XCTAssertNil(WebAppIcon.decode(Data(count: WebAppIcon.fileLimit + 1)))
  }

  func testAddressPolicyKeepsPublicSitesOffTheLocalNetwork() {
    for host in ["localhost", "printer.local", "127.0.0.1", "10.1.2.3", "192.168.1.1", "172.20.0.1",
                 "169.254.1.1", "[::1]", "fe80::1", "fd00::5", "app.localhost"] {
      XCTAssertTrue(WebAppIconSearch.local(host), host)
    }
    for host in ["example.com", "8.8.8.8", "172.32.0.1", "2001:4860::8888"] {
      XCTAssertFalse(WebAppIconSearch.local(host), host)
    }
    let site = URL(string: "https://example.com/")!
    XCTAssertTrue(WebAppIconSearch.permitted(URL(string: "https://cdn.example.net/a.png")!, site: site))
    XCTAssertFalse(WebAppIconSearch.permitted(URL(string: "http://example.com/a.png")!, site: site))
    XCTAssertFalse(WebAppIconSearch.permitted(URL(string: "https://192.168.0.2/a.png")!, site: site))
    XCTAssertFalse(WebAppIconSearch.permitted(URL(string: "file:///etc/hosts")!, site: site))
    XCTAssertTrue(WebAppIconSearch.permitted(URL(string: "http://127.0.0.1:8080/a.png")!,
                                             site: URL(string: "http://127.0.0.1:8080/")!))
  }

  func testRecordsRefreshOldAndPoorIcons() {
    let now = Date()
    XCTAssertTrue(WebAppIconRecord(version: 1, pixels: 512, checked: now).needsRefresh(now: now))
    XCTAssertFalse(WebAppIconRecord(version: WebAppIcon.searchVersion, pixels: 512,
                                    checked: now.addingTimeInterval(-86_400 * 20)).needsRefresh(now: now))
    XCTAssertTrue(WebAppIconRecord(version: WebAppIcon.searchVersion, pixels: 512,
                                   checked: now.addingTimeInterval(-86_400 * 31)).needsRefresh(now: now))
    XCTAssertTrue(WebAppIconRecord(version: WebAppIcon.searchVersion, pixels: 32,
                                   checked: now.addingTimeInterval(-86_400 * 8)).needsRefresh(now: now))
    XCTAssertTrue(WebAppIconRecord(version: WebAppIcon.searchVersion, pixels: 512,
                                   checked: now.addingTimeInterval(3600)).needsRefresh(now: now))
  }

  /// A site saved by an older Ready has a 128 pixel favicon and no record.
  /// The search replaces it with the manifest's 512 pixel icon.
  func testInstalledSiteIconIsUpgradedFromItsManifest() async throws {
    let large = encode([image(512, opaque: true, color: CGColor(srgbRed: 0.1, green: 0.4, blue: 0.9, alpha: 1))])
    let server = try IconServer([
      "/": ("text/html", Data(#"<html><head><link rel="icon" href="/fav.ico"><link rel="manifest" href="/m.json"></head></html>"#.utf8)),
      "/m.json": ("application/manifest+json", Data(#"{"icons":[{"src":"/i512.png","sizes":"512x512"},{"src":"/i192.png","sizes":"192x192"}]}"#.utf8)),
      "/i512.png": ("image/png", large),
      "/i192.png": ("image/png", encode([image(192, opaque: true)])),
      "/fav.ico": ("image/x-icon", encode([image(16, opaque: true)], as: .ico)),
    ])
    defer { server.stop() }
    let root = FileManager.default.temporaryDirectory.appendingPathComponent("ready-icons-" + UUID().uuidString)
    defer { try? FileManager.default.removeItem(at: root) }
    let paths = LauncherPaths(root: root)
    let profile = UUID()
    var library = try WebAppLibrary(paths: paths, profile: profile)
    let site = try library.install(URL(string: "http://127.0.0.1:\(server.port)/")!, name: "Local")
    try AtomicFile.writePrivate(encode([image(128, opaque: true)]), to: library.iconURL(site.id))
    XCTAssertNil(library.iconRecord(site.id))

    let fetched = await WebAppIconSearch.fetch(site.url)
    let found = try XCTUnwrap(fetched)
    XCTAssertEqual(found.pixels, 512)
    XCTAssertEqual(server.requests.filter { $0.hasSuffix(".png") }, ["/i512.png"], "stops at the first 512 pixel icon")
    try library.storeIcon(found, for: site.id)
    let record = try XCTUnwrap(library.iconRecord(site.id))
    XCTAssertEqual(record.pixels, 512)
    XCTAssertFalse(record.needsRefresh())
    let stored = try XCTUnwrap(WebAppIcon.decode(Data(contentsOf: library.iconURL(site.id))))
    XCTAssertEqual(stored.revision, found.revision)

    // A failed search keeps the picture and only dates the attempt.
    try library.storeIcon(nil, for: site.id, now: Date().addingTimeInterval(60))
    XCTAssertEqual(try WebAppIcon.decode(Data(contentsOf: library.iconURL(site.id)))?.revision, found.revision)
    try library.remove(id: site.id)
    XCTAssertFalse(FileManager.default.fileExists(atPath: library.iconRecordURL(site.id).path))
    XCTAssertFalse(FileManager.default.fileExists(atPath: library.iconURL(site.id).path))
  }
}

/// Serves fixed files on 127.0.0.1 for one test.
final class IconServer: @unchecked Sendable {
  private let listener: NWListener
  private let queue = DispatchQueue(label: "ready.test.icons")
  private let lock = NSLock()
  private var log = [String]()
  var port: UInt16 { listener.port?.rawValue ?? 0 }
  var requests: [String] { lock.lock(); defer { lock.unlock() }; return log }

  init(_ files: [String: (String, Data)]) throws {
    let parameters = NWParameters.tcp
    parameters.requiredLocalEndpoint = .hostPort(host: "127.0.0.1", port: .any)
    listener = try NWListener(using: parameters)
    let ready = DispatchSemaphore(value: 0)
    listener.stateUpdateHandler = { if case .ready = $0 { ready.signal() } }
    listener.newConnectionHandler = { [weak self] connection in
      guard let self else { return }
      connection.start(queue: self.queue)
      connection.receive(minimumIncompleteLength: 1, maximumLength: 65536) { data, _, _, _ in
        let line = String(decoding: data ?? Data(), as: UTF8.self).split(separator: "\r\n").first ?? ""
        let path = String(line.split(separator: " ").dropFirst().first ?? "/")
        self.lock.lock(); self.log.append(path); self.lock.unlock()
        let (type, body) = files[path] ?? ("text/plain", Data())
        let status = files[path] == nil ? "404 Not Found" : "200 OK"
        let head = "HTTP/1.1 \(status)\r\nContent-Type: \(type)\r\nContent-Length: \(body.count)\r\nConnection: close\r\n\r\n"
        connection.send(content: Data(head.utf8) + body, completion: .contentProcessed { _ in connection.cancel() })
      }
    }
    listener.start(queue: queue)
    _ = ready.wait(timeout: .now() + 5)
  }

  func stop() { listener.cancel() }
}
