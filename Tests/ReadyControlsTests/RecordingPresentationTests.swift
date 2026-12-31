// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import Metal
import QuartzCore
import XCTest
@testable import ReadyLauncher

/// Whether recording takes a full screen layer off its direct way to the display. It covers the
/// screen for half a minute and needs a real panel, so it runs only when asked:
///   MTL_HUD_ENABLED=1 READY_RECORDING_SCANOUT=1 swift test --filter RecordingPresentationTests
/// The HUD of Metal says Direct or Composited while it runs. The test prints how long a picture takes
/// to reach the glass: composition adds about one refresh. READY_RECORDING_SCANOUT=small uses a small
/// window, which is always composited, to try the test itself.
@MainActor final class RecordingPresentationTests: XCTestCase {
  private final class Host: ScreenRecorderHost {
    var recordingWindow: NSWindow?
    var gameOwnsItsWindow = false
    var pictureIsOnExternalMonitor = false
  }

  private final class Painter: NSObject, @unchecked Sendable {
    let layer = CAMetalLayer()
    private let commands: MTLCommandQueue
    private let lock = NSLock()
    private var delays = [Double]()
    private(set) var untimed = 0
    private var number = 0
    init(_ device: MTLDevice) {
      commands = device.makeCommandQueue()!
      layer.device = device
      layer.pixelFormat = .bgra8Unorm
      layer.isOpaque = true
      layer.framebufferOnly = true
      super.init()
    }
    @objc func draw(_ link: CADisplayLink) {
      guard let drawable = layer.nextDrawable(), let buffer = commands.makeCommandBuffer() else { return }
      number += 1
      let pass = MTLRenderPassDescriptor(), gray = 0.2 + 0.1 * sin(Double(number) / 20)
      pass.colorAttachments[0].texture = drawable.texture
      pass.colorAttachments[0].loadAction = .clear
      pass.colorAttachments[0].storeAction = .store
      pass.colorAttachments[0].clearColor = MTLClearColor(red: gray, green: gray, blue: gray, alpha: 1)
      buffer.makeRenderCommandEncoder(descriptor: pass)!.endEncoding()
      let begin = CACurrentMediaTime()
      drawable.addPresentedHandler { [self] drawable in
        lock.withLock {
          if drawable.presentedTime > 0 { delays.append((drawable.presentedTime - begin) * 1000) } else { untimed += 1 }
        }
      }
      buffer.present(drawable)
      buffer.commit()
    }
    func take() -> [Double] { lock.withLock { defer { delays = [] }; return delays.sorted() } }
  }

  private func pump(_ seconds: TimeInterval, until done: () -> Bool = { false }) {
    let limit = Date().addingTimeInterval(seconds)
    while !done(), Date() < limit {
      while let event = NSApp.nextEvent(matching: .any, until: nil, inMode: .default, dequeue: true) { NSApp.sendEvent(event) }
      RunLoop.main.run(until: Date().addingTimeInterval(0.004))
    }
  }

  func testAFullScreenLayerWithAndWithoutRecording() throws {
    let mode = ProcessInfo.processInfo.environment["READY_RECORDING_SCANOUT"] ?? ""
    try XCTSkipUnless(!mode.isEmpty, "covers the screen")
    _ = NSApplication.shared
    let screen = try XCTUnwrap(NSScreen.main), small = mode == "small"
    let frame = small ? CGRect(x: screen.frame.midX, y: screen.frame.midY, width: 320, height: 180) : screen.frame
    let window = NSWindow(contentRect: frame, styleMask: .borderless, backing: .buffered, defer: false)
    window.isReleasedWhenClosed = false
    window.isOpaque = true
    window.backgroundColor = .black
    if !small { window.level = .screenSaver }
    let painter = Painter(try XCTUnwrap(MTLCreateSystemDefaultDevice()))
    let view = NSView(frame: CGRect(origin: .zero, size: frame.size))
    view.wantsLayer = true
    painter.layer.frame = view.bounds
    painter.layer.contentsScale = screen.backingScaleFactor
    painter.layer.drawableSize = CGSize(width: frame.width * screen.backingScaleFactor, height: frame.height * screen.backingScaleFactor)
    view.layer?.addSublayer(painter.layer)
    window.contentView = view
    window.orderFrontRegardless()
    let link = view.displayLink(target: painter, selector: #selector(Painter.draw(_:)))
    link.add(to: .main, forMode: .common)
    defer { link.invalidate(); window.close() }

    let host = Host()
    host.recordingWindow = window
    let recorder = ScreenRecorder(host: host)
    var settings = RecordingSettings()
    settings.folder = try RecordingTest.folder(self).path
    recorder.settings = { settings }
    recorder.factory = .init(sound: { nil })
    let refresh = 1000 / WindowPictureSource.pixels(of: screen).refresh
    func measure(_ name: String) -> Double? {
      pump(2)
      _ = painter.take()
      pump(small ? 1 : 6)
      let delays = painter.take()
      guard !delays.isEmpty else {
        print("READY_RECORDING_SCANOUT \(name): the display tells no times (\(painter.untimed) pictures), so it is no physical panel")
        return nil
      }
      let median = delays[delays.count / 2]
      print("READY_RECORDING_SCANOUT \(name): to the glass median=\(String(format: "%.2f", median)) ms p95=\(String(format: "%.2f", delays[delays.count * 95 / 100])) ms, refresh=\(String(format: "%.2f", refresh)) ms, pictures=\(delays.count)")
      return median
    }
    let before = measure("not recording")
    recorder.start()
    pump(5) { if case .recording = recorder.state { true } else { false } }
    guard case .recording = recorder.state else { return XCTFail("not recording: \(recorder.state)") }
    let during = measure("recording")
    recorder.stop()
    pump(5) { recorder.state == .idle }
    let after = measure("not recording again")
    XCTAssertGreaterThan(try FileManager.default.contentsOfDirectory(atPath: settings.folder ?? "").count, 0)
    guard let before, let during, let after else { return }
    print("READY_RECORDING_SCANOUT recording adds \(String(format: "%.2f", during - (before + after) / 2)) ms")
  }
}
