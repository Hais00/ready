// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import ReadyHostedView
import WebKit
import XCTest
@testable import ReadyLauncher

final class WebBackdropTests: XCTestCase {
  private func pixel(_ image: CGImage, _ x: Int, _ y: Int) throws -> (r: Int, g: Int, b: Int) {
    let raster = try XCTUnwrap(CanvasRaster(width: image.width, height: image.height))
    raster.context.draw(image, in: CGRect(x: 0, y: 0, width: image.width, height: image.height))
    let p = raster.data.advanced(by: y * raster.bytesPerRow + x * 4).assumingMemoryBound(to: UInt8.self)
    return (Int(p[2]), Int(p[1]), Int(p[0]))
  }

  /// Left half red, right half white, below a 60 point browser bar.
  func testPictureKeepsThePagePlaceAndBlursIt() throws {
    let raster = try XCTUnwrap(CanvasRaster(width: 1440, height: 840))
    raster.context.setFillColor(CGColor(gray: 1, alpha: 1))
    raster.context.fill(CGRect(x: 0, y: 0, width: 1440, height: 840))
    raster.context.setFillColor(CGColor(srgbRed: 1, green: 0, blue: 0, alpha: 1))
    raster.context.fill(CGRect(x: 0, y: 0, width: 720, height: 840))
    let picture = try XCTUnwrap(WebBackdrop.make(try XCTUnwrap(raster.context.makeImage()),
      frame: CGRect(x: 0, y: 60, width: 1440, height: 840), size: CGSize(width: 1440, height: 900)))
    XCTAssertEqual(picture.sharp.width, 1440)
    XCTAssertEqual(try pixel(picture.sharp, 700, 500).g, 0)
    XCTAssertEqual(try pixel(picture.sharp, 740, 500).g, 255)
    XCTAssertLessThan(try pixel(picture.sharp, 740, 20).g, 40, "the bar stays dark")
    XCTAssertEqual(picture.blurred.width, 960)
    let left = try pixel(picture.blurred, 100, 400), middle = try pixel(picture.blurred, 480, 400)
    let right = try pixel(picture.blurred, 860, 400)
    XCTAssertLessThan(left.g, 8)
    XCTAssertGreaterThan(middle.g, left.g + 30, "the edge is spread by the Gaussian")
    XCTAssertGreaterThan(right.g, middle.g + 20)
    XCTAssertLessThan(right.g, 180, "a white page is shaded for white text")
    XCTAssertEqual(try pixel(picture.blurred, 959, 400).g, right.g, accuracy: 3, "no dark frame at the borders")
    XCTAssertNil(WebBackdrop.make(picture.sharp, frame: .zero, size: CGSize(width: 10, height: 10)))
  }

  func testExternalSurfaceIsCopiedWhole() throws {
    let name = "/rw-" + UUID().uuidString.replacingOccurrences(of: "-", with: "").prefix(24).lowercased()
    let writer = try XCTUnwrap(ReadyWebFrameCreate(name, 200, 100))
    defer { ReadyWebFrameClose(writer) }
    XCTAssertNil(WebBackdrop.copy(name, width: 200, height: 100), "nothing was published yet")
    var input = [UInt32](repeating: 0xff112233, count: 200 * 100)
    input[99 * 200 + 199] = 0xffaabbcc
    _ = input.withUnsafeBytes { ReadyWebFramePublish(writer, $0.baseAddress, 800, $0.count) }
    let image = try XCTUnwrap(WebBackdrop.copy(name, width: 200, height: 100))
    XCTAssertEqual(try pixel(image, 0, 0).b, 0x33)
    XCTAssertEqual(try pixel(image, 199, 99).r, 0xaa)
    XCTAssertNil(WebBackdrop.copy(name, width: 201, height: 100))
    XCTAssertNil(WebBackdrop.copy("/other", width: 200, height: 100))
  }

  /// The real path: a visible page, the user's command, then Home with the
  /// page's own blurred picture instead of the library's shader.
  @MainActor func testHomeShowsTheBlurredPageAndDropsItWithTheApp() throws {
    _ = NSApplication.shared
    guard let device = MTLCreateSystemDefaultDevice() else { throw XCTSkip("No Metal device") }
    let (app, saved) = try launcherWithSavedSite()
    let rect = CGRect(x: 0, y: 0, width: 1100, height: 700)
    app.window = ReadyWindow(contentRect: rect, styleMask: .borderless, backing: .buffered, defer: false)
    app.canvas = MetalCanvas(frame: rect, device: device, artworkCache: ArtworkCache(directory: nil, networkEnabled: false))
    app.window.contentView = app.canvas
    app.webApps = WebApps(app: app, dataStore: { _ in .nonPersistent() }, searchIcon: { _ in nil }) { tab in
      tab.view.loadHTMLString("<body style='background:#00c040'>", baseURL: tab.service.home)
    }
    defer {
      app.webApps.reset()
      app.window.contentView = nil
      app.canvas.releaseGraphics()
    }
    func until(_ seconds: TimeInterval = 8, _ done: () -> Bool) -> Bool {
      let end = Date().addingTimeInterval(seconds)
      while !done() && Date() < end { RunLoop.main.run(until: Date().addingTimeInterval(0.02)) }
      return done()
    }
    app.action(.webApp(saved))
    let page = try XCTUnwrap(app.pages.displayContent.view as? WebAppPage)
    XCTAssertTrue(until { !page.tab.loading && page.tab.view.url != nil })
    var picture: WebBackdrop?
    var answered = false
    page.captureBackdrop { picture = $0; answered = true }
    XCTAssertTrue(until { answered })
    let still = try XCTUnwrap(picture)
    app.webApps.returnToHome(picture: still)
    XCTAssertNil(page.tab.view.window)
    XCTAssertTrue(app.canvas.selectedLibraryArtwork() === still.blurred)
    let green = try pixel(still.blurred, still.blurred.width / 2, still.blurred.height / 2)
    XCTAssertGreaterThan(green.g, green.r + 60)
    app.canvas.selectLibraryItem(ReadyWebApp.browser.dockID, sound: false)
    XCTAssertNil(app.canvas.selectedLibraryArtwork(), "another app keeps the shader")
    app.canvas.selectLibraryItem(saved.dockID, sound: false)
    XCTAssertNotNil(app.canvas.selectedLibraryArtwork())
    app.webApps.close(saved)
    XCTAssertTrue(app.canvas.webBackdrops.isEmpty)
    XCTAssertNil(app.canvas.selectedLibraryArtwork())
  }
}
