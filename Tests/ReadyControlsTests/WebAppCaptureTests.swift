// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import WebKit
import XCTest
@testable import ReadyLauncher

final class WebAppCaptureTests: XCTestCase {
  @MainActor private func waitFor(_ predicate: () -> Bool, file: StaticString = #filePath, line: UInt = #line) throws {
    let end = Date().addingTimeInterval(8)
    while !predicate() && Date() < end { RunLoop.main.run(until: Date().addingTimeInterval(0.01)) }
    _ = try XCTUnwrap(predicate() ? true : nil, "Timed out waiting for a frame", file: file, line: line)
  }

  @MainActor func testColorSpaceChangeRetiresSameSizeStream() throws {
    let capture = WebAppCapture()
    let view = WKWebView()
    capture.select(socket: "unused")
    capture.start(view: view, width: 4, height: 4)
    defer { capture.stop() }
    let old = try XCTUnwrap(capture.surface?.name)
    capture.select(socket: "unused")
    XCTAssertEqual(capture.surface?.name, old)
    capture.select(socket: "unused", display: .hdr10)
    XCTAssertNil(capture.surface)
    capture.start(view: view, width: 4, height: 4)
    XCTAssertNotEqual(try XCTUnwrap(capture.surface?.name), old)
    capture.select(socket: "unused", display: .init(depth: 10, space: 1, hdr: false))
    XCTAssertNil(capture.surface)
  }

  /// A pending request from an old monitor must never block the next one,
  /// unlock a second request or overwrite a frame in the new mapping.
  @MainActor func testLateCompositorFrameAfterReconnect() throws {
    _ = NSApplication.shared
    let view = WKWebView(frame: CGRect(x: 0, y: 0, width: 320, height: 240))
    var requests: [@MainActor (CGImage?) -> Void] = []
    let capture = WebAppCapture { _, _, _, reply in requests.append(reply); return true }
    defer { capture.stop() }
    capture.mayCapture = { true }
    var bytes = [Int]()
    capture.onFrame = { _, count in bytes.append(count) }
    capture.start(view: view, width: 2, height: 2)
    try waitFor { requests.count == 1 }
    let old = try XCTUnwrap(capture.surface?.name)
    capture.stop()
    capture.start(view: view, width: 2, height: 2)
    try waitFor { requests.count == 2 }
    let current = try XCTUnwrap(capture.surface?.name)
    XCTAssertNotEqual(current, old)
    // Two pixels per row and four bytes of padding.
    let top: [UInt8] = [1, 2, 3, 255, 4, 5, 6, 255]
    let bottom: [UInt8] = [7, 8, 9, 255, 10, 11, 12, 255]
    let data = Data(top + [0, 0, 0, 0] + bottom + [0, 0, 0, 0])
    let info = CGBitmapInfo.byteOrder32Little.rawValue | CGImageAlphaInfo.premultipliedFirst.rawValue
    let image = try XCTUnwrap(CGImage(width: 2, height: 2, bitsPerComponent: 8, bitsPerPixel: 32, bytesPerRow: 12,
      space: CGColorSpace(name: CGColorSpace.sRGB)!, bitmapInfo: .init(rawValue: info),
      provider: CGDataProvider(data: data as CFData)!, decode: nil, shouldInterpolate: false, intent: .defaultIntent))
    requests[0](image)
    capture.wake()
    RunLoop.main.run(until: Date().addingTimeInterval(0.06))
    XCTAssertEqual(requests.count, 2)
    XCTAssertFalse(capture.hasFrame)
    requests[1](image)
    try waitFor { capture.hasFrame }
    XCTAssertEqual(bytes, [16])
    let pixels = try XCTUnwrap(WebBackdrop.copy(current, width: 2, height: 2)?.dataProvider?.data)
    XCTAssertEqual(pixels as Data, Data(top + bottom))
  }

  @MainActor func testUnavailableCompositorUsesWebKitSnapshot() throws {
    _ = NSApplication.shared
    let view = WKWebView(frame: CGRect(x: 0, y: 0, width: 320, height: 240))
    let window = NSWindow(contentRect: view.bounds, styleMask: .borderless, backing: .buffered, defer: false)
    window.contentView = view
    view.loadHTMLString("<title>Loaded</title><body style='background:#336699'>Ready</body>", baseURL: nil)
    try waitFor { view.title == "Loaded" && !view.isLoading }
    for accepted in [false, true] {
      var called = false
      let capture = WebAppCapture { _, _, _, reply in
        called = true
        if accepted { reply(nil) }
        return accepted
      }
      defer { capture.stop() }
      capture.mayCapture = { true }
      capture.start(view: view, width: 320, height: 240)
      try waitFor { capture.hasFrame }
      XCTAssertTrue(called)
      XCTAssertTrue(view.window === window)
      XCTAssertEqual(view.title, "Loaded")
    }
  }
}
