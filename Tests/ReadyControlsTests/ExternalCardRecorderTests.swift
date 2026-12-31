// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import AVFoundation
import LauncherCore
import XCTest
@testable import ReadyLauncher

/// How Ready starts the external card's recorder. No card: shell scripts say what a recorder
/// says, and the last test has the real recorder with a simulated monitor.
@MainActor final class ExternalCardRecorderTests: XCTestCase {
  private func shell(_ script: String) -> ExternalCardRecorder.Launch {
    .init(executable: URL(fileURLWithPath: "/bin/sh"), arguments: ["-c", script], environment: [:])
  }

  private func reason(_ launch: ExternalCardRecorder.Launch, patience: TimeInterval = 5) async -> String? {
    do { _ = try await ExternalCardRecorder.open(launch, patience: patience); return nil } catch { return error.localizedDescription }
  }

  func testTheRecorderSaysWhatItCanDoAndGetsTheStream() async throws {
    let endpoint = try await ExternalCardRecorder.open(shell("echo LKL says something; echo ready 3840 2160 119880 VA-API H.264 High; head -c 5 >&0"))
    let stream = try XCTUnwrap(endpoint)
    XCTAssertEqual(stream.width, 3840)
    XCTAssertEqual(stream.height, 2160)
    XCTAssertEqual(stream.refresh, 119.88)
    XCTAssertEqual(Darwin.write(stream.socket, "hello", 5), 5)
    var back = [UInt8](repeating: 0, count: 8)
    XCTAssertEqual(read(stream.socket, &back, 8), 5) // both directions are the program's standard input
    XCTAssertEqual(read(stream.socket, &back, 8), 0) // and nobody else has it
    close(stream.socket)
  }

  func testNothingOnTheMonitorIsNoError() async throws {
    let none = try await ExternalCardRecorder.open(shell("echo absent"))
    XCTAssertNil(none)
  }

  func testTheReasonIsTheCards() async {
    let words = await reason(shell("echo 'error no encoder on RX 6400 (vulkan: none; va: none)'"))
    XCTAssertEqual(words, RecordingError.text("no encoder on RX 6400 (vulkan: none; va: none)"))
    let old = await reason(shell("echo usage >&2; exit 2")) // an owner that knows no recorder
    XCTAssertEqual(old, loc("il suo registratore non si è avviato"))
    let missing = await reason(.init(executable: URL(fileURLWithPath: "/nowhere/at/all"), arguments: [], environment: [:]))
    XCTAssertNotNil(missing)
  }

  func testASilentRecorderIsLeftAndEnds() async throws {
    let mark = FileManager.default.temporaryDirectory.appendingPathComponent("recorder-\(UUID().uuidString)")
    defer { try? FileManager.default.removeItem(at: mark) }
    let begin = Date()
    let words = await reason(shell("read line; echo gone > '\(mark.path)'"), patience: 0.3)
    XCTAssertEqual(words, loc("il suo registratore non risponde"))
    XCTAssertLessThan(-begin.timeIntervalSinceNow, 2)
    let limit = Date().addingTimeInterval(5)
    while !FileManager.default.fileExists(atPath: mark.path), Date() < limit { try await Task.sleep(nanoseconds: 10_000_000) }
    XCTAssertTrue(FileManager.default.fileExists(atPath: mark.path), "its stream closed")
  }

  func testAnAppWithoutTheRecorderHasNoLaunch() throws {
    let app = try RecordingTest.folder(self).appendingPathComponent("Ready.app")
    XCTAssertNil(ExternalCardRecorder.Launch(service: "/tmp/gpu.sock", app: app))
    for path in ["Helpers/ReadyGPUOwner", "MacOS/ReadyRecorder"] {
      let file = app.appendingPathComponent("Contents/" + path)
      try FileManager.default.createDirectory(at: file.deletingLastPathComponent(), withIntermediateDirectories: true)
      XCTAssertTrue(FileManager.default.createFile(atPath: file.path, contents: Data(), attributes: [.posixPermissions: 0o755]))
    }
    let launch = try XCTUnwrap(ExternalCardRecorder.Launch(service: "/tmp/gpu.sock", app: app))
    XCTAssertEqual(launch.executable.path, app.path + "/Contents/Helpers/ReadyGPUOwner")
    XCTAssertEqual(launch.arguments, ["--join", "/tmp/gpu.sock", "recorder", app.path + "/Contents/MacOS/ReadyRecorder"])
  }

  private final class Host: ScreenRecorderHost {
    var recordingWindow: NSWindow?
    var gameOwnsItsWindow = false
    var pictureIsOnExternalMonitor = true
  }

  /// READY_TEST_RECORDER is a folder of Scripts/test_recording.py: the recorder with its
  /// stand-in encoder, which loses nothing, and the simulated monitor.
  func testAFileOfTheCardsMonitorFromTheFirstToTheLastPicture() async throws {
    let environment = ProcessInfo.processInfo.environment
    guard let work = environment["READY_TEST_RECORDER"], let driver = environment["READY_TEST_ICD"] else {
      throw XCTSkip("Set READY_TEST_RECORDER and READY_TEST_ICD (Scripts/test_recording.py --keep)")
    }
    let build = URL(fileURLWithPath: work), socket = "/tmp/ready-record-\(getpid())"
    let monitor = Process(), words = Pipe(), said = Pipe()
    monitor.executableURL = build.appendingPathComponent("monitor")
    monitor.arguments = ["serve", socket]
    monitor.environment = ["READY_TEST_ICD": driver, "READY_TEST_GAME": try String(contentsOf: build.appendingPathComponent("game.txt"), encoding: .utf8)]
    monitor.standardInput = words
    monitor.standardOutput = said
    try monitor.run()
    try said.fileHandleForWriting.close()
    let answers = Collected<String>()
    let reader = Thread {
      while let line = Self.line(said.fileHandleForReading.fileDescriptor) { answers.add(line) }
    }
    reader.start()
    defer { try? words.fileHandleForWriting.close(); monitor.waitUntilExit() }
    func show(_ word: String) async throws {
      try words.fileHandleForWriting.write(contentsOf: Data((word + "\n").utf8))
      try await wait { answers.values.contains { $0.hasPrefix("SERVE " + word) } }
    }
    try await wait { answers.values.contains("SERVE ready") }
    try await show("library")

    let folder = try RecordingTest.folder(self), host = Host()
    let recorder = ScreenRecorder(host: host)
    var settings = RecordingSettings()
    settings.folder = folder.path
    settings.sound = false
    recorder.settings = { settings }
    recorder.externalStream = {
      try await ExternalCardRecorder.open(.init(executable: build.appendingPathComponent("app/MacOS/ReadyRecorder"), arguments: [],
        environment: ["READY_TEST_SCANOUT": socket, "READY_TEST_RANK": "16", "READY_TEST_ICD": driver, "READY_RECORDER_ENCODER": "test"]))
    }
    var failures = [String]()
    recorder.onFailure = { failures.append($0) }
    recorder.start()
    try await wait { if case .recording = recorder.state { true } else { false } }
    try await Task.sleep(nanoseconds: 700_000_000)
    try await show("game")
    try await Task.sleep(nanoseconds: 700_000_000)
    try await show("menu")
    try await Task.sleep(nanoseconds: 700_000_000)
    try await show("still")
    try await Task.sleep(nanoseconds: 300_000_000)
    recorder.stop()
    try await wait { recorder.state == .idle }
    XCTAssertEqual(failures, [])
    guard recorder.files.count == 1 else { return XCTFail("files: \(recorder.files)") }

    // The last picture is the one that stayed on the monitor, sample by sample.
    let asset = AVURLAsset(url: recorder.files[0])
    let loaded = try await asset.loadTracks(withMediaType: .video)
    let track = try XCTUnwrap(loaded.first)
    let input = try AVAssetReader(asset: asset)
    let output = AVAssetReaderTrackOutput(track: track, outputSettings: [
      kCVPixelBufferPixelFormatTypeKey as String: kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange])
    input.add(output)
    input.startReading()
    var times = [Double](), last: CVPixelBuffer?
    while let sample = output.copyNextSampleBuffer() {
      guard let image = sample.imageBuffer else { continue }
      times.append(sample.presentationTimeStamp.seconds)
      last = image
    }
    XCTAssertEqual(input.status, .completed)
    XCTAssertGreaterThan(times.count, 90)
    XCTAssertEqual(times, times.sorted())
    let picture = try XCTUnwrap(last), wanted = try Data(contentsOf: URL(fileURLWithPath: socket + ".nv12"))
    try? FileManager.default.removeItem(atPath: socket + ".nv12")
    let width = CVPixelBufferGetWidth(picture), height = CVPixelBufferGetHeight(picture)
    XCTAssertEqual([width, height], [640, 360])
    CVPixelBufferLockBaseAddress(picture, .readOnly)
    defer { CVPixelBufferUnlockBaseAddress(picture, .readOnly) }
    var largest = 0
    for (plane, rows, from) in [(0, height, 0), (1, height / 2, 640 * 368)] {
      let base = CVPixelBufferGetBaseAddressOfPlane(picture, plane)!.assumingMemoryBound(to: UInt8.self)
      for y in 0..<rows { for x in 0..<width {
        largest = max(largest, abs(Int(base[y * CVPixelBufferGetBytesPerRowOfPlane(picture, plane) + x]) - Int(wanted[from + y * 640 + x])))
      } }
    }
    XCTAssertLessThanOrEqual(largest, 1)
    print("RECORDED pictures=\(times.count) seconds=\(times.last! - times[0]) largest_difference=\(largest)")
  }

  private nonisolated static func line(_ file: Int32) -> String? {
    var text = [UInt8](), byte: UInt8 = 0
    while read(file, &byte, 1) == 1 {
      if byte == 10 { return String(decoding: text, as: UTF8.self) }
      text.append(byte)
    }
    return nil
  }

  private func wait(_ seconds: TimeInterval = 20, _ done: () -> Bool) async throws {
    let limit = Date().addingTimeInterval(seconds)
    while !done(), Date() < limit { try await Task.sleep(nanoseconds: 5_000_000) }
    XCTAssertTrue(done())
  }
}
