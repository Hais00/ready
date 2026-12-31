// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import AVFoundation
import Metal
import QuartzCore
import XCTest
@testable import ReadyLauncher

/// The real capture, of a small window of this test and nothing else. It appears on the screen for
/// some seconds, so it runs only when asked: READY_RECORDING_SCREEN_TEST=1.
@MainActor final class RecordingScreenTests: XCTestCase {
  private final class Host: ScreenRecorderHost {
    var recordingWindow: NSWindow?
    var gameOwnsItsWindow = false
    var pictureIsOnExternalMonitor = false
  }

  override func setUp() async throws {
    try XCTSkipUnless(ProcessInfo.processInfo.environment["READY_RECORDING_SCREEN_TEST"] == "1", "opens a window")
  }

  /// AppKit draws and moves windows only while its events are taken.
  private func pump(_ seconds: TimeInterval, until done: () -> Bool = { false }) {
    let limit = Date().addingTimeInterval(seconds)
    while !done(), Date() < limit {
      while let event = NSApp.nextEvent(matching: .any, until: nil, inMode: .default, dequeue: true) { NSApp.sendEvent(event) }
      RunLoop.main.run(until: Date().addingTimeInterval(0.004))
    }
  }

  private func read(_ url: URL) throws -> RecordedMovie {
    var result: Result<RecordedMovie, Error>?
    Task.detached { let movie = await Result { try await RecordedMovie.read(url) }; await MainActor.run { result = movie } }
    pump(20) { result != nil }
    return try XCTUnwrap(result).get()
  }

  /// Draws a gray that brightens for one period of six pictures every half second.
  private final class Flasher: @unchecked Sendable {
    let layer = CAMetalLayer()
    private let queue: MTLCommandQueue
    private let lock = NSLock()
    private(set) var exact = true
    private var shown = [(bright: Bool, time: CFTimeInterval)]()
    init() {
      let device = MTLCreateSystemDefaultDevice()!
      queue = device.makeCommandQueue()!
      layer.device = device
      layer.pixelFormat = .bgra8Unorm
      layer.maximumDrawableCount = 3
    }
    func draw(bright: Bool) {
      guard let drawable = layer.nextDrawable(), let commands = queue.makeCommandBuffer() else { return }
      let pass = MTLRenderPassDescriptor()
      pass.colorAttachments[0].texture = drawable.texture
      pass.colorAttachments[0].loadAction = .clear
      pass.colorAttachments[0].storeAction = .store
      let value = bright ? 0.95 : 0.2
      pass.colorAttachments[0].clearColor = MTLClearColor(red: value, green: value, blue: value, alpha: 1)
      commands.makeRenderCommandEncoder(descriptor: pass)!.endEncoding()
      drawable.addPresentedHandler { [self] drawable in
        // A display without a panel, such as Screen Sharing's, tells no time: the handler's is close.
        let time = drawable.presentedTime > 0 ? drawable.presentedTime : CACurrentMediaTime()
        lock.withLock { shown.append((bright, time)); exact = exact && drawable.presentedTime > 0 }
      }
      commands.present(drawable)
      commands.commit()
    }
    /// The moments the screen turned bright.
    var flashes: [CFTimeInterval] {
      let list = lock.withLock { shown }.sorted { $0.time < $1.time }
      return zip(list, list.dropFirst()).compactMap { !$0.bright && $1.bright ? $1.time : nil }
    }
  }

  func testOwnWindowWithSoundStaysInStepAcrossAResize() throws {
    _ = NSApplication.shared
    let screen = try XCTUnwrap(NSScreen.main)
    let window = NSWindow(contentRect: CGRect(x: screen.visibleFrame.maxX - 500, y: screen.visibleFrame.minY + 20, width: 480, height: 270),
      styleMask: [.borderless], backing: .buffered, defer: false)
    window.isReleasedWhenClosed = false
    let flasher = Flasher(), view = NSView(frame: CGRect(x: 0, y: 0, width: 480, height: 270))
    flasher.layer.frame = view.bounds
    flasher.layer.autoresizingMask = [.layerWidthSizable, .layerHeightSizable]
    flasher.layer.drawableSize = CGSize(width: 960, height: 540)
    view.wantsLayer = true
    view.layer?.addSublayer(flasher.layer)
    window.contentView = view
    window.orderFrontRegardless()
    defer { window.close() }

    // Clicks too quiet to hear, at known times.
    let engine = AVAudioEngine(), player = AVAudioPlayerNode()
    let format = AVAudioFormat(standardFormatWithSampleRate: 48000, channels: 2)!
    engine.attach(player)
    engine.connect(player, to: engine.mainMixerNode, format: format)
    try engine.start()
    player.play()
    let click = AVAudioPCMBuffer(pcmFormat: format, frameCapacity: 480)!
    click.frameLength = 480
    for frame in 0..<480 { for channel in 0..<2 { click.floatChannelData![channel][frame] = 0.004 * (frame < 240 ? 1 : -1) } }

    let host = Host()
    host.recordingWindow = window
    let folder = try RecordingTest.folder(self)
    let recorder = ScreenRecorder(host: host)
    var settings = RecordingSettings()
    settings.folder = folder.path
    recorder.settings = { settings }
    var notices = [ScreenRecorder.Notice]()
    recorder.onNotice = { notices.append($0) }
    // The consent for system audio would ask the user of this Mac: only the test's own sound.
    recorder.factory = .init(sound: { OwnSoundSource { host.recordingWindow } })
    var frame = 0
    let timer = Timer(timeInterval: 1.0 / 60, repeats: true) { _ in
      MainActor.assumeIsolated { frame += 1; flasher.draw(bright: frame % 30 < 6) }
    }
    RunLoop.main.add(timer, forMode: .common)
    defer { timer.invalidate() }

    recorder.start()
    pump(5) { if case .recording = recorder.state { true } else { false } }
    guard case .recording = recorder.state else { return XCTFail("\(recorder.state)") }
    var clicks = [CFTimeInterval]()
    for index in 0..<6 {
      let at = CACurrentMediaTime() + 0.25
      clicks.append(at)
      player.scheduleBuffer(click, at: AVAudioTime(hostTime: AVAudioTime.hostTime(forSeconds: at)))
      pump(0.5)
      if index == 2 { window.setFrame(CGRect(x: window.frame.minX - 100, y: window.frame.minY, width: 580, height: 200), display: true) }
    }
    recorder.stop()
    pump(5) { recorder.state == .idle }
    XCTAssertEqual(recorder.state, .idle)
    XCTAssertEqual(notices, [])
    let url = try XCTUnwrap(recorder.url)
    if let keep = ProcessInfo.processInfo.environment["READY_RECORDING_KEEP"] {
      let target = URL(fileURLWithPath: keep).appendingPathComponent("own-window.mov")
      try? FileManager.default.removeItem(at: target)
      try FileManager.default.copyItem(at: url, to: target)
    }

    let movie = try read(url)
    XCTAssertEqual(recorder.files.count, 1)
    let size = WindowPictureSource.pixels(of: screen)
    XCTAssertEqual(Set(movie.pictures.map(\.width)), [size.width])
    XCTAssertEqual(Set(movie.pictures.map(\.height)), [size.height])
    let brightness = try self.brightness(url)
    var bright = [Double]()
    for (a, b) in zip(brightness, brightness.dropFirst()) where a.value < 120 && b.value > 170 { bright.append(b.time) }
    var heard = [Double]()
    for (index, value) in movie.samples.enumerated() where value > 0.002 {
      let time = movie.soundStart + Double(index) / 48000
      if heard.last.map({ time - $0 > 0.2 }) ?? true { heard.append(time) }
    }
    XCTAssertGreaterThanOrEqual(heard.count, clicks.count - 1)
    let start = Double(try XCTUnwrap(recorder.origin)) / 1e9
    func errors(_ found: [Double], _ known: [Double]) -> [Double] {
      found.compactMap { time in known.map { start + time - $0 }.min { abs($0) < abs($1) } }
    }
    let sound = errors(heard, clicks), picture = errors(bright, flasher.flashes)
    func text(_ values: [Double]) -> String { values.map { String(format: "%.1f", $0 * 1000) }.joined(separator: " ") }
    let latency = engine.outputNode.presentationLatency
    print("READY_RECORDING_AV size=\(size) pictures=\(movie.pictures.count) duration=\(movie.duration) sound-error-ms=[\(text(sound))] picture-error-ms=[\(text(picture))] exact=\(flasher.exact) output-latency-ms=\(latency * 1000)")
    let offset = sound.sorted()[sound.count / 2] - picture.sorted()[picture.count / 2]
    // Without a panel the handler runs up to two refreshes before the picture's display time.
    XCTAssertEqual(offset, 0, accuracy: flasher.exact ? 1.0 / 60 : 0.05)
    for error in sound { XCTAssertEqual(error, 0, accuracy: 0.003) }
  }

  private func brightness(_ url: URL) throws -> [(time: Double, value: Double)] {
    let asset = AVURLAsset(url: url)
    let reader = try AVAssetReader(asset: asset)
    var track: AVAssetTrack?
    Task.detached { let first = try await asset.loadTracks(withMediaType: .video).first; await MainActor.run { track = first } }
    pump(5) { track != nil }
    let output = AVAssetReaderTrackOutput(track: try XCTUnwrap(track), outputSettings: [
      kCVPixelBufferPixelFormatTypeKey as String: kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange])
    reader.add(output)
    reader.startReading()
    var result = [(time: Double, value: Double)]()
    while let sample = output.copyNextSampleBuffer() {
      guard let image = sample.imageBuffer else { continue }
      CVPixelBufferLockBaseAddress(image, .readOnly)
      let luma = CVPixelBufferGetBaseAddressOfPlane(image, 0)!.assumingMemoryBound(to: UInt8.self)
      let row = CVPixelBufferGetHeight(image) / 2 * CVPixelBufferGetBytesPerRowOfPlane(image, 0)
      result.append((sample.presentationTimeStamp.seconds, Double(luma[row + CVPixelBufferGetWidth(image) / 2])))
      CVPixelBufferUnlockBaseAddress(image, .readOnly)
    }
    return result
  }
}

private extension Result where Failure == Error {
  init(_ body: () async throws -> Success) async {
    do { self = .success(try await body()) } catch { self = .failure(error) }
  }
}
