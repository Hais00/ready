// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore
@preconcurrency import ScreenCaptureKit
import XCTest
import VideoToolbox
@testable import ReadyLauncher

private final class MirrorProbe: NSObject, SCStreamOutput, @unchecked Sendable {
  @MainActor var image: CGImage?

  func stream(_ stream: SCStream, didOutputSampleBuffer sample: CMSampleBuffer, of type: SCStreamOutputType) {
    guard type == .screen, sample.isValid, let pixels = sample.imageBuffer else { return }
    var result: CGImage?
    guard VTCreateCGImageFromCVPixelBuffer(pixels, options: nil, imageOut: &result) == noErr,
          let result else { return }
    DispatchQueue.main.async { self.image = result }
  }
}

final class ReadyShareSurfaceTests: XCTestCase {
  @MainActor private func fixture() -> AppDelegate {
    _ = NSApplication.shared
    let root = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
    let app = AppDelegate(project: root, paths: LauncherPaths(root: root))
    let left = NSScreen.screens.map(\.frame.minX).min() ?? 0
    app.window = ReadyWindow(contentRect: CGRect(x: left - 3000, y: 0, width: 320, height: 180),
                             styleMask: .borderless, backing: .buffered, defer: false)
    app.window.isReleasedWhenClosed = false
    app.window.backgroundColor = .red
    app.window.ignoresMouseEvents = true
    app.window.hasShadow = false
    return app
  }

  @MainActor func testVideoOnlyConfigurationAndLimits() throws {
    guard #available(macOS 14.4, *) else { throw XCTSkip("Current process capture requires macOS 14.4") }
    let config = try ReadyShareSurface.configuration(size: CGSize(width: 3840, height: 2160), scale: 2)
    XCTAssertEqual(config.width, 1920)
    XCTAssertEqual(config.height, 1080)
    XCTAssertFalse(config.capturesAudio)
    if #available(macOS 15, *) { XCTAssertFalse(config.captureMicrophone) }
    XCTAssertFalse(config.includeChildWindows)
    XCTAssertFalse(config.showsCursor)
    XCTAssertThrowsError(try ReadyShareSurface.configuration(size: .zero, scale: 1))
  }

  @MainActor func testNoGameOrPickerCanSelectAWindow() async throws {
    let app = fixture()
    defer { app.window.close() }
    let game = await ReadyShareSurface.gameSource(app: app)
    XCTAssertNil(game)
    let invalid: [ReadyShareSurface.Source] = [
      .game(windowID: 1, pid: getpid(), isCurrent: { true }),
      .game(windowID: 1, pid: 12345, isCurrent: { false }),
      .game(windowID: 0, pid: 12345, isCurrent: { true })
    ]
    for source in invalid {
      let surface = ReadyShareSurface(app: app, source: source)
      do { _ = try await surface.start(); XCTFail("Accepted invalid game") }
      catch ReadyShareSurface.Failure.unavailable {}
      surface.stop()
    }
    let selection = app.dialogs.present(title: "Selection", message: "", content: nil, actions: []) { _ in }
    defer { app.dialogs.dismiss(selection) }
    let surface = ReadyShareSurface(app: app, source: .ready)
    do { _ = try await surface.start(); XCTFail("Captured selection dialog") }
    catch ReadyShareSurface.Failure.unavailable {}
    surface.stop()
  }

  /// Both windows belong to the test process and are outside every display.
  @MainActor func testLauncherOnlyAndProfileRevocation() async throws {
    guard #available(macOS 14.4, *), !NSScreen.screens.isEmpty else { throw XCTSkip("No WindowServer") }
    let app = fixture()
    app.window.orderBack(nil)
    defer { app.window.close() }
    XCTAssertFalse(NSScreen.screens.contains { $0.frame.intersects(app.window.frame) })
    let surface = ReadyShareSurface(app: app, source: .ready)
    var ended = 0
    surface.onStop = { ended += 1 }
    defer { surface.stop() }
    let panel = try await surface.start()
    XCTAssertNotEqual(panel.windowNumber, app.window.windowNumber)
    XCTAssertEqual(panel.identifier?.rawValue, "app.ready.share.surface")
    XCTAssertFalse(NSScreen.screens.contains { $0.frame.intersects(panel.frame) })
    XCTAssertTrue(panel.ignoresMouseEvents)
    XCTAssertFalse(panel.canBecomeKey)
    let content = try await SCShareableContent.currentProcess
    let window = try XCTUnwrap(content.windows.first { $0.windowID == CGWindowID(panel.windowNumber) })
    XCTAssertEqual(window.owningApplication?.processID, getpid())
    let config = try ReadyShareSurface.configuration(size: CGSize(width: 160, height: 90), scale: 1)
    let reader = MirrorProbe()
    let stream = SCStream(filter: SCContentFilter(desktopIndependentWindow: window), configuration: config, delegate: nil)
    try stream.addStreamOutput(reader, type: .screen, sampleHandlerQueue: DispatchQueue(label: "ready.tests.share"))
    try await stream.startCapture()
    for _ in 0..<100 where reader.image == nil { try await Task.sleep(nanoseconds: 20_000_000) }
    try await stream.stopCapture()
    let image = try XCTUnwrap(reader.image)
    let sample = try XCTUnwrap(NSBitmapImageRep(cgImage: image).colorAt(x: 80, y: 45)?.usingColorSpace(.sRGB))
    XCTAssertGreaterThan(sample.redComponent, 0.8)
    XCTAssertLessThan(sample.greenComponent, 0.2)
    app.state.activeProfile = UUID()
    for _ in 0..<50 where ended == 0 { try await Task.sleep(nanoseconds: 20_000_000) }
    XCTAssertFalse(panel.isVisible)
    surface.stop()
    surface.stop()
    XCTAssertEqual(ended, 1)
  }
}
