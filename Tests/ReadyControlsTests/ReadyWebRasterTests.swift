// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import ReadyHostedView
import WebKit
import XCTest
@testable import ReadyLauncher

private final class DrawingView: WKWebView {
  var requests: [(NSData?) -> Void] = []

  @objc(readyDrawWidth:height:completionHandler:)
  func drawCommands(_ width: Int, height: Int, completionHandler: @escaping (NSData?) -> Void) {
    requests.append(completionHandler)
  }
}

final class ReadyWebRasterTests: XCTestCase {
  private static func peer(_ response: String = "") -> ReadyWebRaster {
    let source = """
      import os, struct, sys
      n = 0
      while True:
          header = sys.stdin.buffer.read(12)
          if not header: break
          width, height, size = struct.unpack('<3I', header)
          data = sys.stdin.buffer.read(size)
          if data not in (bytes([42])*64, bytes([43])*64) or (width, height) != (4, 2): break
          n += 1
          \(response)
          os.write(1, struct.pack('<Q', 78))
          os.write(1, struct.pack('<Q', n))
      """
    return ReadyWebRaster(launch: .init(executable: URL(fileURLWithPath: "/usr/bin/python3"), arguments: ["-c", source]))
  }

  @MainActor private func waitFor(_ predicate: () -> Bool, file: StaticString = #filePath, line: UInt = #line) throws {
    let end = Date().addingTimeInterval(6)
    while !predicate() && Date() < end { RunLoop.main.run(until: Date().addingTimeInterval(0.01)) }
    _ = try XCTUnwrap(predicate() ? true : nil, "Timed out waiting for a frame", file: file, line: line)
  }

  @MainActor func testSharedImageAndLibraryRefusal() throws {
    _ = NSApplication.shared
    let view = DrawingView(frame: CGRect(x: 0, y: 0, width: 320, height: 240))
    let context = try XCTUnwrap(CGContext(data: nil, width: 4, height: 2, bitsPerComponent: 8, bytesPerRow: 16,
                                         space: CGColorSpaceCreateDeviceRGB(), bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue))
    context.setFillColor(NSColor.blue.cgColor)
    context.fill(CGRect(x: 0, y: 0, width: 4, height: 2))
    let image = try XCTUnwrap(context.makeImage())
    var fallbacks = 0
    let capture = WebAppCapture(compositor: { _, _, _, reply in
      fallbacks += 1
      reply(image)
      return true
    }, makeRaster: { _ in Self.peer() })
    defer { capture.stop() }
    capture.mayCapture = { true }
    var frames = 0
    capture.onFrame = { _, _ in frames += 1 }
    capture.select(socket: "owner")
    capture.start(view: view, width: 4, height: 2)
    let name = try XCTUnwrap(capture.surface?.name)
    let mapping = try XCTUnwrap(ReadyWebFrameMap(name, 4, 2))
    defer { munmap(UnsafeMutableRawPointer(mutating: mapping), ReadyWebFrameBytes(4, 2)) }
    var stream: UInt64 = 0, serial: UInt64 = 0
    for i in 0..<2 {
      try waitFor { view.requests.count > i }
      view.requests[i](Data(repeating: UInt8(42+i), count: 64) as NSData)
      try waitFor { frames == i + 1 }
      XCTAssertEqual(ReadyWebFrameImage(mapping, &stream, &serial), 1)
      XCTAssertEqual(stream, 78)
      XCTAssertEqual(serial, UInt64(i + 1))
      capture.useMemory(for: "/rw-other")
      XCTAssertEqual(fallbacks, 0)
    }
    try waitFor { view.requests.count >= 3 }
    view.requests[2](Data(repeating: 43, count: 64) as NSData)
    // With three slots, request six is possible only once the third
    // completion has actually been retired.
    try waitFor { view.requests.count == 6 }
    XCTAssertEqual(frames, 2, "Unchanged paint was resubmitted")
    let issued = view.requests.count
    capture.useMemory(for: name)
    for callback in view.requests.dropFirst(3) { callback(Data(repeating: 42, count: 64) as NSData) }
    try waitFor { frames == 3 }
    XCTAssertGreaterThan(fallbacks, 0)
    XCTAssertEqual(ReadyWebFrameImage(mapping, &stream, &serial), 0)
    XCTAssertNotNil(WebBackdrop.copy(name, width: 4, height: 2))
    XCTAssertEqual(capture.surface?.name, name)
    XCTAssertEqual(view.requests.count, issued)
  }

  @MainActor func testSameSizeOwnerChangeIgnoresDelayedReplyAndUsesFallback() throws {
    _ = NSApplication.shared
    let view = DrawingView(frame: CGRect(x: 0, y: 0, width: 320, height: 240))
    var fallbacks = 0
    let capture = WebAppCapture(compositor: { _, _, _, _ in fallbacks += 1; return true },
                                makeRaster: { _ in Self.peer() })
    defer { capture.stop() }
    capture.mayCapture = { true }
    capture.select(socket: "first")
    capture.start(view: view, width: 4, height: 2)
    let original = try XCTUnwrap(capture.surface?.name)
    try waitFor { view.requests.count == 3 }
    let old = view.requests
    capture.select(socket: "second")
    capture.start(view: view, width: 4, height: 2)
    XCTAssertNotEqual(capture.surface?.name, original)
    try waitFor { view.requests.count == old.count + 3 }
    for callback in old { callback(nil) }
    capture.useMemory(for: original)
    XCTAssertEqual(fallbacks, 0)
    view.requests[old.count](nil)
    XCTAssertEqual(fallbacks, 1)
    capture.stop()
    XCTAssertFalse(capture.hasFrame)
    XCTAssertNil(capture.surface)
  }

  func testMalformedRasterReplyIsRefused() {
    for count in [0, 1, 8, 15, 17, 24] {
      XCTAssertNil(ReadyWebRaster.Image.decode(Data(repeating: 1, count: count)))
    }
    XCTAssertNil(ReadyWebRaster.Image.decode(Data(count: 16)))
    let valid = [UInt64(45), UInt64(5)].withUnsafeBytes { Data($0) }
    XCTAssertEqual(ReadyWebRaster.Image.decode(valid), .init(stream: 45, serial: 5))
  }

  func testTimeoutAndFailedImage() {
    for command in ["os.write(1, bytes(16)); break", "sys.stdin.buffer.read(1); break"] {
      let raster = Self.peer(command)
      let done = expectation(description: "Peer refusal")
      raster.render(Data(repeating: 42, count: 64), width: 4, height: 2) {
        XCTAssertTrue(Thread.isMainThread)
        XCTAssertNil($0)
        done.fulfill()
      }
      withExtendedLifetime(raster) { wait(for: [done], timeout: 5) }
      raster.stop()
    }
  }
}
