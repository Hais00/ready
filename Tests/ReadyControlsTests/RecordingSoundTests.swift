// SPDX-License-Identifier: GPL-3.0-only
import XCTest
@testable import ReadyLauncher

/// Where captured sound ends up in the file.
final class RecordingSoundTests: XCTestCase {
  private let origin: UInt64 = 5_000_000_000_000
  private var file = [Float]() // left channel
  private var next: Int64 = 0

  override func setUp() { file = []; next = 0 }

  private func track() -> RecordingSoundTrack {
    RecordingSoundTrack(origin: origin) { [self] samples, frame in
      XCTAssertEqual(frame, next, "the file has no gaps")
      next += Int64(samples.count / 2)
      file += stride(from: 0, to: samples.count, by: 2).map { samples[$0] }
    }
  }

  private func block(_ values: [Float], rate: Double = 48000, after seconds: Double) -> RecordingSound {
    RecordingSound(samples: values.flatMap { [$0, -$0] }, rate: rate, time: UInt64(Double(origin) + seconds * 1e9))
  }

  private func peaks() -> [Int] {
    file.indices.filter { $0 > 0 && $0 + 1 < file.count && file[$0] > 0.3 && file[$0] >= file[$0 - 1] && file[$0] > file[$0 + 1] }
  }

  func testEqualClocksCopyTheSamples() {
    let track = track()
    let signal = (0..<48000).map { Float(sin(Double($0) * 0.05)) }
    for index in stride(from: 0, to: 48000, by: 480) {
      track.append(block(Array(signal[index..<index + 480]), after: Double(index) / 48000))
    }
    track.finish(at: origin + 1_000_000_000)
    XCTAssertEqual(file, signal)
  }

  func testSoundBeforeTheFirstPictureIsLeftOutAndSilenceFillsTheRest() {
    let track = track()
    track.append(block([Float](repeating: 0.5, count: 4800), after: -0.05))
    XCTAssertEqual(file.count, 2400)
    track.append(block([Float](repeating: 0.7, count: 480), after: 0.5))
    XCTAssertEqual(file.count, 24480)
    XCTAssertEqual(file[2399], 0.5)
    XCTAssertEqual(file[2401], 0)
    XCTAssertEqual(file[23999], 0)
    XCTAssertEqual(file[24000], 0.7)
    // Written as silence while it was on its way: only the end of it still fits.
    track.fill(until: origin + 1_000_000_000)
    track.append(block([Float](repeating: 0.9, count: 9600), after: 0.9))
    XCTAssertEqual(file.count, 48000 + 4800)
    XCTAssertEqual(file[47999], 0)
    XCTAssertEqual(file[48000], 0.9)
    track.finish(at: origin + 2_000_000_000)
    XCTAssertEqual(file.count, 96000)
  }

  /// A device 100 parts per million fast would be 0.36 s ahead after an hour.
  func testADriftingClockStaysWithinAMillisecond() {
    for drift in [100e-6, -100e-6] {
      setUp()
      let track = track()
      let rate = 48000 * (1 + drift), seconds = 30.0
      var clicks = [Double]()
      var device = 0
      while Double(device) / rate < seconds {
        var values = [Float](repeating: 0, count: 480)
        if device % 48000 == 24000 { values[0] = 1; clicks.append(Double(device) / rate) }
        // Core Audio's times tremble a little.
        track.append(block(values, after: Double(device) / rate + Double(device / 480 % 7 - 3) * 0.00001))
        device += 480
      }
      track.finish(at: origin + UInt64(seconds * 1e9))
      XCTAssertEqual(file.count, Int(seconds * 48000), accuracy: 500)
      let found = peaks()
      XCTAssertEqual(found.count, clicks.count)
      for (sample, time) in zip(found, clicks) {
        XCTAssertEqual(Double(sample) / 48000, time, accuracy: 0.001)
      }
    }
  }

  func testAnOutputAt44100IsConvertedWithoutChangingItsPitchOrPlace() {
    let track = track()
    let tone = (0..<44100 * 2).map { Float(0.5 * sin(2 * .pi * 1000 * Double($0) / 44100)) }
    for index in stride(from: 0, to: tone.count, by: 441) {
      track.append(block(Array(tone[index..<index + 441]), rate: 44100, after: Double(index) / 44100))
    }
    track.finish(at: origin + 2_000_000_000)
    XCTAssertEqual(file.count, 96000, accuracy: 1)
    var worst: Float = 0
    for index in 4800..<90000 { worst = max(worst, abs(file[index] - Float(0.5 * sin(2 * .pi * 1000 * Double(index) / 48000)))) }
    XCTAssertLessThan(worst, 0.002)
  }
}
