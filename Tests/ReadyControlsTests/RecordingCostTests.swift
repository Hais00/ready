// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import Metal
import QuartzCore
import XCTest
@testable import ReadyLauncher

/// What a recording costs, printed and not judged: READY_RECORDING_COST=1, with
/// `swift test -c release -Xswiftc -enable-testing --filter RecordingCostTests`.
/// READY_RECORDING_COST=screen also records a window of the test that stands mostly outside the screen.
@MainActor final class RecordingCostTests: XCTestCase {
  private var mode: String { ProcessInfo.processInfo.environment["READY_RECORDING_COST"] ?? "" }
  override func setUp() async throws { try XCTSkipUnless(!mode.isEmpty, "a measurement") }

  private struct Load {
    var own = 0.0, encoder = 0.0, windowServer = 0.0, time = CACurrentMediaTime()
    static func seconds(_ name: String) -> Double {
      let ps = Process(), out = Pipe()
      ps.executableURL = URL(fileURLWithPath: "/bin/ps")
      ps.arguments = ["-Axo", "time=,comm="]
      ps.standardOutput = out
      try? ps.run()
      let text = String(decoding: out.fileHandleForReading.readDataToEndOfFile(), as: UTF8.self)
      return text.split(separator: "\n").filter { $0.hasSuffix(name) }.reduce(0) { sum, line in
        let parts = line.split(separator: " ")[0].split(separator: ":").compactMap { Double($0) }
        return sum + parts.reduce(0) { $0 * 60 + $1 }
      }
    }
    init() {
      var usage = rusage()
      getrusage(RUSAGE_SELF, &usage)
      own = Double(usage.ru_utime.tv_sec + usage.ru_stime.tv_sec) + Double(usage.ru_utime.tv_usec + usage.ru_stime.tv_usec) / 1e6
      encoder = Self.seconds("VTEncoderXPCService")
      windowServer = Self.seconds("WindowServer")
      time = CACurrentMediaTime()
    }
    func text(since old: Load) -> String {
      let span = time - old.time
      func part(_ now: Double, _ before: Double) -> String { String(format: "%.1f%%", (now - before) / span * 100) }
      return "test=\(part(own, old.own)) VTEncoderXPCService=\(part(encoder, old.encoder)) WindowServer=\(part(windowServer, old.windowServer)) of one core over \(String(format: "%.1f", span)) s"
    }
  }

  /// Percent of the Mac's GPU, of everything that runs.
  private func gpu() -> Int {
    var iterator: io_iterator_t = 0
    guard IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("AGXAccelerator"), &iterator) == KERN_SUCCESS else { return -1 }
    defer { IOObjectRelease(iterator) }
    let service = IOIteratorNext(iterator)
    defer { IOObjectRelease(service) }
    let values = IORegistryEntryCreateCFProperty(service, "PerformanceStatistics" as CFString, nil, 0)?.takeRetainedValue() as? [String: Any]
    return values?["Device Utilization %"] as? Int ?? -1
  }

  private func pump(_ seconds: TimeInterval, _ sample: () -> Void = {}) {
    let limit = Date().addingTimeInterval(seconds)
    var next = Date()
    while Date() < limit {
      while let event = NSApp.nextEvent(matching: .any, until: nil, inMode: .default, dequeue: true) { NSApp.sendEvent(event) }
      RunLoop.main.run(until: Date().addingTimeInterval(0.01))
      if Date() >= next { sample(); next = Date().addingTimeInterval(0.5) }
    }
  }

  func testEncodingAndWriting4K() async throws {
    let width = 3840, height = 2160
    // Moving detail with some grain, made before the measurement: a flat picture costs far fewer bits.
    let pictures = (0..<12).map { grain(NumberedPicture.make($0 * 3, width: width, height: height)) }
    for (codec, rate) in [(RecordingSettings.Codec.hevc, 60.0), (.h264, 60), (.hevc, 120)] {
      var settings = RecordingSettings()
      settings.codec = codec
      let bits = settings.bitsPerSecond(width: width, height: height, frameRate: rate)
      let options = RecordingFileSession.Options(folder: try RecordingTest.folder(self))
      let session = RecordingFileSession(options) { print("READY_RECORDING_COST event \($0)") }
      try session.prepare()
      session.begin(source: 1)
      let queue = DispatchQueue(label: "test.cost", qos: .userInitiated)
      let sent = Collected<(UInt64, UInt64)>(), done = Collected<(UInt64, UInt64)>()
      let encoder = try PictureEncoder(.init(width: width, height: height, codec: codec, interval: 0, bitsPerSecond: bits),
        frameRate: rate, deliver: { done.add(($0.time, RecordingClock.now)); session.append($0, source: 1) },
        failed: { print("READY_RECORDING_COST failed \($0)") })
      var number = 0, busy = 0
      var soundFrame: Int64 = 0
      let begin = RecordingClock.now
      let timer = DispatchSource.makeTimerSource(flags: .strict, queue: queue)
      timer.schedule(deadline: .now(), repeating: 1 / rate, leeway: .microseconds(200))
      timer.setEventHandler {
        let time = RecordingClock.now
        if encoder.encode(pictures[number % pictures.count], time: time) == .busy { busy += 1 } else { sent.add((time, time)) }
        number += 1
        while Double(soundFrame) / 48000 < Double(time - begin) / 1e9 {
          session.append(RecordingSound(samples: [Float](repeating: 0.01, count: 960), rate: 48000,
                                        time: begin + UInt64(soundFrame) * 1_000_000_000 / 48000))
          soundFrame += 480
        }
      }
      var before = Load(), use = [Int]()
      timer.resume()
      try await Task.sleep(nanoseconds: 2_000_000_000)
      before = Load()
      for _ in 0..<10 { try await Task.sleep(nanoseconds: 500_000_000); use.append(gpu()) }
      let after = Load()
      timer.cancel()
      queue.sync { encoder.finish() }
      let files: [URL] = try await withCheckedThrowingContinuation { result in
        session.finish { files, error in if let error { result.resume(throwing: error) } else { result.resume(returning: files) } }
      }
      let delays = done.values.map { Double($0.1 - $0.0) / 1e6 }.sorted()
      let movie = fileSize(files[0])
      print("READY_RECORDING_COST encode \(codec.rawValue) \(width)x\(height)@\(Int(rate)) \(bits / 1_000_000) Mbps: \(after.text(since: before)); gpu-all=\(use.reduce(0, +) / use.count)%; pictures=\(done.values.count) busy=\(busy); encode ms median=\(String(format: "%.1f", delays[delays.count / 2])) p99=\(String(format: "%.1f", delays[delays.count * 99 / 100])); file=\(movie / 1_000_000) MB")
    }
  }

  private func grain(_ image: CVPixelBuffer) -> CVPixelBuffer {
    CVPixelBufferLockBaseAddress(image, [])
    defer { CVPixelBufferUnlockBaseAddress(image, []) }
    let luma = CVPixelBufferGetBaseAddressOfPlane(image, 0)!.assumingMemoryBound(to: UInt8.self)
    var random: UInt32 = 12345
    for index in 0..<(CVPixelBufferGetBytesPerRowOfPlane(image, 0) * CVPixelBufferGetHeightOfPlane(image, 0)) {
      random = random &* 1_664_525 &+ 1_013_904_223
      luma[index] = luma[index] &+ UInt8(random >> 28)
    }
    return image
  }

  private func fileSize(_ url: URL) -> Int {
    (try? FileManager.default.attributesOfItem(atPath: url.path)[.size] as? Int) ?? 0
  }

  private final class Host: ScreenRecorderHost {
    var recordingWindow: NSWindow?
    var gameOwnsItsWindow = false
    var pictureIsOnExternalMonitor = false
  }

  /// Not async: the recorder's work on the main queue runs only while this pumps the run loop.
  func testRecordingAWindowOfTheScreensSize() throws {
    try XCTSkipUnless(mode == "screen", "shows a corner of a window")
    _ = NSApplication.shared
    let screen = try XCTUnwrap(NSScreen.main), size = screen.frame.size
    let window = NSWindow(contentRect: CGRect(x: screen.frame.maxX - 40, y: screen.frame.minY + 40 - size.height, width: size.width, height: size.height),
      styleMask: [.borderless], backing: .buffered, defer: false)
    window.isReleasedWhenClosed = false
    let device = try XCTUnwrap(MTLCreateSystemDefaultDevice()), commands = try XCTUnwrap(device.makeCommandQueue())
    let layer = CAMetalLayer()
    layer.device = device
    layer.framebufferOnly = false
    let pixels = WindowPictureSource.pixels(of: screen)
    layer.drawableSize = CGSize(width: pixels.width, height: pixels.height)
    let view = NSView(frame: CGRect(origin: .zero, size: size))
    layer.frame = view.bounds
    view.wantsLayer = true
    view.layer?.addSublayer(layer)
    window.contentView = view
    // Noise that moves: neither the compositor nor the encoder can skip it.
    let noise = try XCTUnwrap(device.makeBuffer(length: pixels.width * 4 * (pixels.height + 256), options: .storageModeShared))
    let words = noise.contents().assumingMemoryBound(to: UInt32.self)
    for index in 0..<(noise.length / 4) {
      let x = index % pixels.width, y = index / pixels.width
      words[index] = 0xff000000 | UInt32((x / 3 + y) & 255) << 16 | UInt32((x + y * 2) & 255) << 8 | UInt32.random(in: 0..<48)
    }
    var frame = 0
    let timer = Timer(timeInterval: 1 / 60, repeats: true) { _ in
      guard let drawable = layer.nextDrawable(), let buffer = commands.makeCommandBuffer(), let blit = buffer.makeBlitCommandEncoder() else { return }
      frame += 1
      blit.copy(from: noise, sourceOffset: pixels.width * 4 * (frame * 3 % 256), sourceBytesPerRow: pixels.width * 4,
        sourceBytesPerImage: pixels.width * 4 * pixels.height, sourceSize: MTLSize(width: pixels.width, height: pixels.height, depth: 1),
        to: drawable.texture, destinationSlice: 0, destinationLevel: 0, destinationOrigin: MTLOrigin(x: 0, y: 0, z: 0))
      blit.endEncoding()
      buffer.present(drawable)
      buffer.commit()
    }
    RunLoop.main.add(timer, forMode: .common)
    window.orderFrontRegardless()
    defer { timer.invalidate(); window.close() }
    let host = Host()
    host.recordingWindow = window
    let recorder = ScreenRecorder(host: host)
    var settings = RecordingSettings()
    settings.folder = try RecordingTest.folder(self).path
    recorder.settings = { settings }
    recorder.factory = .init(sound: { OwnSoundSource { host.recordingWindow } })
    func measure(_ name: String) {
      pump(2)
      let before = Load(), first = frame
      var use = [Int]()
      pump(5) { use.append(gpu()) }
      print("READY_RECORDING_COST screen \(name) \(pixels.width)x\(pixels.height): \(Load().text(since: before)); gpu-all=\(use.reduce(0, +) / max(1, use.count))%; drawn=\(frame - first)")
    }
    measure("off")
    recorder.start()
    pump(1)
    guard case .recording = recorder.state else { return XCTFail("not recording: \(recorder.state)") }
    measure("on")
    recorder.stop()
    pump(3)
    XCTAssertEqual(recorder.state, .idle)
    let size4 = fileSize(try XCTUnwrap(recorder.url))
    let url = try XCTUnwrap(recorder.url), read = expectation(description: "read")
    var result: Result<RecordedMovie, Error>?
    Task { @MainActor in
      do { result = .success(try await RecordedMovie.read(url)) } catch { result = .failure(error) }
      read.fulfill()
    }
    wait(for: [read], timeout: 60)
    let movie = try XCTUnwrap(result).get(), times = movie.pictures.map(\.time)
    let gaps = zip(times.dropFirst(), times).map { ($0 - $1) * 1000 }
    print("READY_RECORDING_COST screen file=\(size4 / 1_000_000) MB pictures=\(times.count) in \(String(format: "%.2f", (times.last ?? 0) - (times.first ?? 0))) s; gaps over 25 ms=\(gaps.filter { $0 > 25 }.count)")
    measure("off again")
  }
}
