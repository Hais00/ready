// SPDX-License-Identifier: GPL-3.0-only
import AVFoundation
import XCTest
@testable import ReadyLauncher

/// The sound of another process of the family. macOS asks for consent the first time, for the app
/// the test was started from, so it runs only when asked: READY_RECORDING_TAP_TEST=1.
final class RecordingTapTests: XCTestCase {
  func testTheSoundOfAChildProcessIsTaken() throws {
    guard ProcessInfo.processInfo.environment["READY_RECORDING_TAP_TEST"] == "1" else { throw XCTSkip("asks for consent") }
    guard #available(macOS 14.2, *) else { throw XCTSkip("needs macOS 14.2") }
    let file = try RecordingTest.folder(self).appendingPathComponent("tone.caf")
    let format = try XCTUnwrap(AVAudioFormat(standardFormatWithSampleRate: 48000, channels: 1))
    let buffer = try XCTUnwrap(AVAudioPCMBuffer(pcmFormat: format, frameCapacity: 48000 * 6))
    buffer.frameLength = buffer.frameCapacity
    // Quiet, but far above the zero of a source without sound.
    for index in 0..<Int(buffer.frameLength) { buffer.floatChannelData![0][index] = 0.01 * sinf(Float(index) * 2 * .pi * 440 / 48000) }
    do { let output = try AVAudioFile(forWriting: file, settings: format.settings); try output.write(from: buffer) }
    let source = ProcessTapSoundSource(), sounds = Collected<RecordingSound>()
    try source.start { sounds.add($0) }
    defer { source.stop() }
    let child = Process()
    child.executableURL = URL(fileURLWithPath: "/usr/bin/afplay")
    child.arguments = [file.path]
    try child.run()
    defer { if child.isRunning { child.terminate() } }
    Thread.sleep(forTimeInterval: 4)
    let heard = sounds.values.flatMap(\.samples).map(abs).max() ?? 0
    print("READY_RECORDING_TAP blocks=\(sounds.values.count) loudest=\(heard)")
    XCTAssertGreaterThan(heard, 0.001, "silence: no consent, or the child was not taken")
  }
}
