// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import AVFoundation
import ReadyHostedView
import XCTest
@testable import ReadyLauncher

/// The recorder with pictures made here, in real time, instead of the screen.
@MainActor final class ScreenRecorderTests: XCTestCase {
  private final class Host: ScreenRecorderHost {
    var recordingWindow: NSWindow?
    var gameOwnsItsWindow = false
    var pictureIsOnExternalMonitor = false
  }

  /// Numbered pictures at 60 per second through the media engine.
  private final class Pictures: RecordingPictureSource, @unchecked Sendable {
    private let first: Int
    private let queue = DispatchQueue(label: "test.pictures")
    private var timer: DispatchSourceTimer?
    private var encoder: PictureEncoder?
    private var deliver: ((RecordingSourceEvent) -> Void)?
    private var number = 0
    var failsAtOnce = false
    /// Every so many pictures the encoder is found busy.
    var losesOneIn = 0
    init(from first: Int) { self.first = first; number = first }

    func start(_ request: RecordingRequest, deliver: @escaping (RecordingSourceEvent) -> Void) {
      if failsAtOnce { deliver(.ended(.failed("refused"))); return }
      queue.async { [self] in
        self.deliver = deliver
        encoder = try! PictureEncoder(request, frameRate: 60, deliver: { deliver(.picture($0)) }, failed: { _ in })
        let timer = DispatchSource.makeTimerSource(queue: queue)
        timer.schedule(deadline: .now(), repeating: 1.0 / 60)
        timer.setEventHandler { [self] in
          if losesOneIn > 0, number % losesOneIn == 1 { deliver(.dropped(1)) }
          else { _ = encoder?.encode(NumberedPicture.make(number, width: request.width, height: request.height), time: RecordingClock.now) }
          number += 1
        }
        timer.resume()
        self.timer = timer
      }
    }
    func fail() { queue.async { [self] in timer?.cancel(); encoder?.finish(); deliver?(.ended(.failed("display gone"))) } }
    func stop(completion: @escaping () -> Void) {
      queue.async { [self] in timer?.cancel(); encoder?.finish(); encoder = nil; completion() }
    }
  }

  private final class Tone: RecordingSoundSource {
    private let queue = DispatchQueue(label: "test.tone")
    private var timer: DispatchSourceTimer?
    func start(deliver: @escaping (RecordingSound) -> Void) throws {
      let begin = RecordingClock.now
      var frame: Int64 = 0
      let timer = DispatchSource.makeTimerSource(queue: queue)
      timer.schedule(deadline: .now(), repeating: 0.01)
      timer.setEventHandler {
        while UInt64(frame + 480) * 1_000_000_000 / 48000 < RecordingClock.now - begin {
          deliver(.init(samples: RecordingTest.tone(480, from: frame), rate: 48000, time: begin + UInt64(frame) * 1_000_000_000 / 48000))
          frame += 480
        }
      }
      timer.resume()
      self.timer = timer
    }
    func stop() { queue.sync { timer?.cancel() } }
  }

  private var folder: URL!
  private var host: Host!
  private var free: Int64 = .max

  private func recorder(_ windows: [Pictures]) throws -> ScreenRecorder {
    folder = try RecordingTest.folder(self)
    host = Host()
    let recorder = ScreenRecorder(host: host)
    var settings = RecordingSettings()
    settings.folder = folder.path
    recorder.settings = { settings }
    recorder.fileOptions = { [unowned self] settings in
      .init(folder: settings.directory, sound: settings.sound, available: { _ in self.free })
    }
    recorder.retryDelay = 0.2
    var left = windows
    recorder.factory = .init(window: { _ in left.isEmpty ? Pictures(from: 0) : left.removeFirst() }, sound: { Tone() }, size: (640, 360, 60))
    return recorder
  }

  private func wait(_ seconds: TimeInterval = 10, _ done: () -> Bool) async throws {
    let limit = Date().addingTimeInterval(seconds)
    while !done(), Date() < limit { try await Task.sleep(nanoseconds: 5_000_000) }
    XCTAssertTrue(done())
  }
  private func sleep(_ seconds: Double) async throws { try await Task.sleep(nanoseconds: UInt64(seconds * 1e9)) }
  private func isRecording(_ recorder: ScreenRecorder) -> Bool { if case .recording = recorder.state { true } else { false } }

  func testToggleWritesAFileWithPictureAndSoundOfTheSameLength() async throws {
    let recorder = try recorder([])
    var states = [RecordingIndicator]()
    recorder.onChange = { states.append(recorder.indicator) }
    XCTAssertEqual(recorder.indicator, .init())
    recorder.toggle()
    XCTAssertEqual(recorder.state, .preparing)
    XCTAssertFalse(recorder.indicator.enabled)
    recorder.toggle() // Too early: ignored.
    try await wait { isRecording(recorder) }
    XCTAssertTrue(recorder.indicator.recording)
    XCTAssertEqual(try XCTUnwrap(recorder.indicator.since), Date().timeIntervalSince1970, accuracy: 1)
    try await sleep(2)
    XCTAssertEqual(recorder.elapsed, 2, accuracy: 0.5)
    recorder.toggle()
    XCTAssertEqual(recorder.state, .finishing)
    try await wait { recorder.state == .idle }
    let url = try XCTUnwrap(recorder.url)
    XCTAssertEqual(url.deletingLastPathComponent().path, folder.path)
    XCTAssertTrue(url.lastPathComponent.hasPrefix("Ready 20"), url.lastPathComponent)
    let movie = try await RecordedMovie.read(url)
    XCTAssertGreaterThan(movie.pictures.count, 100)
    XCTAssertEqual(movie.pictures.map(\.number), Array(0..<movie.pictures.count))
    XCTAssertEqual(movie.duration, 2, accuracy: 0.5)
    XCTAssertEqual(Double(movie.samples.count) / 48000, movie.duration, accuracy: 0.05)
    XCTAssertGreaterThan(movie.samples[24000...].map(abs).max()!, 0.2)
    XCTAssertEqual(states.map(\.busy), [true, false, true, false])
  }

  func testTheButtonCountsDownAndEverythingElseBeginsAtOnce() async throws {
    let recorder = try recorder([Pictures(from: 0), Pictures(from: 0), Pictures(from: 0)])
    XCTAssertEqual(recorder.countdown, 5)
    recorder.countdown = 0.4
    recorder.press()
    let until = try XCTUnwrap(recorder.indicator.until)
    XCTAssertEqual(until, Date().timeIntervalSince1970 + 0.4, accuracy: 0.1)
    XCTAssertTrue(recorder.indicator.enabled, "another press gives up")
    XCTAssertFalse(recorder.isActive)
    XCTAssertEqual(try FileManager.default.contentsOfDirectory(atPath: folder.path), [])
    try await sleep(0.2)
    XCTAssertEqual(recorder.indicator.until, until)
    try await wait { isRecording(recorder) }
    XCTAssertGreaterThanOrEqual(try XCTUnwrap(recorder.indicator.since), until - 0.01)
    recorder.press()
    try await wait { recorder.state == .idle }
    XCTAssertEqual(recorder.files.count, 1)

    // Whatever ends a recording also ends the seconds before it.
    for cancel in [recorder.press, recorder.toggle, recorder.stop, { recorder.finishBeforeExit() }] {
      recorder.press()
      XCTAssertNotNil(recorder.indicator.until)
      cancel()
      XCTAssertEqual(recorder.state, .idle)
    }
    recorder.press()
    var ended = false
    recorder.finish { ended = true }
    XCTAssertTrue(ended)
    try await sleep(0.6)
    XCTAssertEqual(recorder.state, .idle, "no countdown is left behind")
    XCTAssertEqual(try FileManager.default.contentsOfDirectory(atPath: folder.path).count, 1)

    recorder.toggle()
    XCTAssertEqual(recorder.state, .preparing)
    try await wait { isRecording(recorder) }
    recorder.stop()
    try await wait { recorder.state == .idle }
  }

  func testAnEncoderThatFallsBehindIsReported() async throws {
    let slow = Pictures(from: 0), quick = Pictures(from: 0)
    slow.losesOneIn = 3
    quick.losesOneIn = 60
    let recorder = try recorder([slow, quick])
    for expected in [true, false] {
      recorder.start()
      try await wait { isRecording(recorder) }
      try await sleep(2.2)
      recorder.stop()
      try await wait { recorder.state == .idle }
      XCTAssertEqual(recorder.missing != nil, expected)
      if let missing = recorder.missing {
        XCTAssertEqual(Double(missing.dropped) / Double(missing.of), 1.0 / 3, accuracy: 0.03)
        let written = try await RecordedMovie.read(try XCTUnwrap(recorder.url)).pictures.count
        XCTAssertEqual(written, missing.of - missing.dropped)
      }
    }
  }

  func testTheLibraryMovesToTheExternalMonitorAndBackInOneFile() async throws {
    let recorder = try recorder([Pictures(from: 0), Pictures(from: 2000)])
    // The card starts to encode when it is asked, at the size of the file.
    let pictures = Collected<RecordingPicture>()
    let card = FakeCard { card in
      let size = card.request!
      let encoder = try! PictureEncoder(.init(width: Int(size.width), height: Int(size.height), codec: .hevc, interval: 0,
        bitsPerSecond: 20_000_000), frameRate: 60, deliver: { pictures.add($0) }, failed: { _ in })
      var number = 1000, sent = 0
      while !card.isStopped {
        _ = encoder.encode(NumberedPicture.make(number, width: Int(size.width), height: Int(size.height)), time: RecordingClock.now)
        number += 1
        usleep(16_000)
        let list = pictures.values
        if sent == 0, let first = list.first { card.format(first) }
        for picture in list[sent...] { card.picture(picture) }
        sent = list.count
      }
      card.send(READY_RECORDING_END)
    }
    recorder.externalStream = { [unowned self] in host.pictureIsOnExternalMonitor ? card.endpoint : nil }
    recorder.start()
    try await wait { isRecording(recorder) }
    try await sleep(0.7)
    host.pictureIsOnExternalMonitor = true
    recorder.pictureSourceChanged()
    recorder.pictureSourceChanged()
    try await wait { pictures.values.count > 30 }
    host.pictureIsOnExternalMonitor = false
    recorder.pictureSourceChanged()
    try await sleep(1.2)
    recorder.stop()
    try await wait { recorder.state == .idle }
    XCTAssertTrue(card.isStopped)
    XCTAssertEqual(recorder.files.count, 1)
    let movie = try await RecordedMovie.read(recorder.files[0])
    let numbers = movie.pictures.map(\.number)
    XCTAssertEqual(numbers, numbers.sorted())
    XCTAssertGreaterThan(numbers.filter { $0 < 1000 }.count, 20)
    XCTAssertGreaterThan(numbers.filter { (1000..<2000).contains($0) }.count, 20)
    XCTAssertGreaterThan(numbers.filter { $0 >= 2000 }.count, 20)
    for (earlier, later) in zip(movie.pictures, movie.pictures.dropFirst()) {
      XCTAssertGreaterThan(later.time, earlier.time)
      XCTAssertLessThan(later.time - earlier.time, 0.6, "the hand over is short")
    }
    XCTAssertEqual(Double(movie.samples.count) / 48000, movie.duration, accuracy: 0.05)
  }

  func testALostSourceIsReplacedAndAnImpossibleOneEndsWithAMessage() async throws {
    let first = Pictures(from: 0)
    let recorder = try recorder([first, Pictures(from: 1000)])
    recorder.start()
    try await wait { isRecording(recorder) }
    try await sleep(0.5)
    first.fail()
    try await sleep(1.5)
    XCTAssertTrue(isRecording(recorder))
    recorder.stop()
    try await wait { recorder.state == .idle }
    let movie = try await RecordedMovie.read(recorder.files[0])
    XCTAssertTrue(movie.pictures.contains { $0.number >= 1000 })

    let refused = (0..<8).map { _ in let source = Pictures(from: 0); source.failsAtOnce = true; return source }
    let other = try self.recorder(refused)
    var messages = [String]()
    other.onFailure = { messages.append($0) }
    other.start()
    try await wait { if case .failed = other.state { true } else { false } }
    XCTAssertEqual(messages.count, 1)
    XCTAssertTrue(messages[0].contains("refused"), messages[0])
    XCTAssertEqual(other.files, [])
    XCTAssertEqual(try FileManager.default.contentsOfDirectory(atPath: folder.path), [])
    XCTAssertEqual(other.indicator, .init())
  }

  func testAFullDiskEndsWithAPlayableFileAndAMessage() async throws {
    let recorder = try recorder([])
    free = 1 << 40
    recorder.start()
    try await wait { isRecording(recorder) }
    free = 100
    try await wait { if case .failed = recorder.state { true } else { false } }
    guard case .failed(let message) = recorder.state else { return }
    XCTAssertTrue(message.contains("spazio"), message)
    let movie = try await RecordedMovie.read(try XCTUnwrap(recorder.url))
    XCTAssertGreaterThan(movie.pictures.count, 60)
    // And no recording begins without room for it.
    recorder.start()
    guard case .failed = recorder.state else { return XCTFail() }
    XCTAssertEqual(try FileManager.default.contentsOfDirectory(atPath: folder.path).count, 1)
  }

  func testQuittingClosesTheFileWhileTheMainThreadWaits() async throws {
    let recorder = try recorder([])
    recorder.start()
    try await wait { isRecording(recorder) }
    try await sleep(1)
    let url = try XCTUnwrap(recorder.url), begin = Date()
    recorder.finishBeforeExit()
    XCTAssertLessThan(Date().timeIntervalSince(begin), 3)
    // Closed now, before the main thread runs again.
    let head = try FileHandle(forReadingFrom: url).readToEnd()!
    XCTAssertNotNil(head.range(of: Data("moov".utf8)))
    let movie = try await RecordedMovie.read(url)
    XCTAssertGreaterThan(movie.pictures.count, 40)
    XCTAssertEqual(movie.pictures.map(\.number), Array(0..<movie.pictures.count))
    try await wait { recorder.state == .idle }
  }

  func testStoppingBeforeTheFirstPictureLeavesNothing() async throws {
    let recorder = try recorder([])
    var finished = false
    recorder.start()
    recorder.finish { finished = true }
    try await wait { finished }
    XCTAssertEqual(recorder.state, .idle)
  }

  func testNamesAreLocalAndNeverReused() throws {
    let folder = try RecordingTest.folder(self)
    let zone = TimeZone(identifier: "Europe/Rome")!, date = ISO8601DateFormatter().date(from: "2026-12-22T05:28:09Z")!
    let first = RecordingFile.url(in: folder, at: date, timeZone: zone)
    XCTAssertEqual(first.lastPathComponent, "Ready 2026-12-22 alle 06.28.mov")
    try Data([1]).write(to: first)
    let second = RecordingFile.url(in: folder, at: date, timeZone: zone)
    XCTAssertEqual(second.lastPathComponent, "Ready 2026-12-22 alle 06.28 (2).mov")
    try FileManager.default.createSymbolicLink(at: second, withDestinationURL: folder.appendingPathComponent("missing"))
    XCTAssertEqual(RecordingFile.url(in: folder, at: date, timeZone: zone).lastPathComponent, "Ready 2026-12-22 alle 06.28 (3).mov")
    XCTAssertEqual(try Data(contentsOf: first), Data([1]))
  }

  func testSettingsChooseSizeAndRate() throws {
    var settings = RecordingSettings()
    XCTAssertEqual(settings.bitsPerSecond(width: 3840, height: 2160, frameRate: 60), 39_813_120, accuracy: 1000)
    XCTAssertTrue(settings.fileSize(width: 5120, height: 2880) == (5120, 2880))
    settings.codec = .h264
    // The Mac's encoder ends at 4096 pixels.
    XCTAssertTrue(settings.fileSize(width: 5120, height: 2880) == (4096, 2304))
    XCTAssertTrue(settings.fileSize(width: 1513, height: 851) == (1514, 852) || settings.fileSize(width: 1513, height: 851) == (1512, 850))
    let defaults = UserDefaults(suiteName: "ready-recording-test-" + UUID().uuidString)!
    XCTAssertEqual(RecordingSettings.load(from: defaults), .init())
    settings.folder = "/Volumes/Example"
    settings.quality = .veryHigh
    settings.save(to: defaults)
    XCTAssertEqual(RecordingSettings.load(from: defaults), settings)
    let wrong = Data(#"{"frameRate":7,"codec":"x","folder":"relative"}"#.utf8)
    XCTAssertEqual(try JSONDecoder().decode(RecordingSettings.self, from: wrong), .init())
  }
}
