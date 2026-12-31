// SPDX-License-Identifier: GPL-3.0-only
import AVFoundation
import XCTest
@testable import ReadyLauncher

/// The media engine and the file, without a screen.
final class RecordingWriterTests: XCTestCase {
  private let start: UInt64 = 1_000_000_000_000

  private func write(_ pictures: [RecordingPicture], to url: URL, sound: Bool = true) throws -> RecordingWriter {
    let writer = try RecordingWriter(url: url, first: pictures[0], sound: sound)
    var frame: Int64 = 0
    for picture in pictures.dropFirst() {
      writer.append(picture)
      while sound, Double(frame) / 48000 < Double(picture.time - start) / 1e9 {
        RecordingTest.tone(800, from: frame).withUnsafeBufferPointer { writer.append(sound: $0, frame: frame) }
        frame += 800
      }
      usleep(200)
    }
    return writer
  }

  func testTheMediaEngineWritesEveryPictureInBothCodecs() async throws {
    for codec in RecordingSettings.Codec.allCases {
      let pictures = try RecordingTest.encode(0..<180, codec: codec)
      XCTAssertEqual(pictures.count, 180)
      XCTAssertTrue(pictures[0].isKey)
      XCTAssertLessThan(pictures.filter(\.isKey).count, 10)
      let url = try RecordingTest.folder(self).appendingPathComponent("whole.mov")
      let writer = try write(pictures, to: url)
      let error = await RecordingTest.finish(writer, at: start + 3_000_000_000)
      XCTAssertNil(error)
      let movie = try await RecordedMovie.read(url)
      XCTAssertEqual(movie.pictures.map(\.number), Array(0..<180))
      XCTAssertEqual(movie.duration, 3, accuracy: 0.001)
      XCTAssertEqual(movie.codecs, [codec == .hevc ? kCMVideoCodecType_HEVC : kCMVideoCodecType_H264])
      for (index, picture) in movie.pictures.enumerated() {
        XCTAssertEqual(picture.time, Double(index) / 60, accuracy: 0.00001)
      }
      XCTAssertEqual(Double(movie.samples.count) / 48000, 3, accuracy: 0.05)
      let playable = try await AVURLAsset(url: url).load(.isPlayable)
      XCTAssertTrue(playable)
    }
  }

  /// A power cut leaves the bytes that are on the disk and nothing else.
  func testAFileCutAnywherePlaysUpToItsLastFragment() async throws {
    let pictures = try RecordingTest.encode(0..<600)
    let folder = try RecordingTest.folder(self), url = folder.appendingPathComponent("open.mov")
    let writer = try write(pictures, to: url)
    for _ in 0..<200 where writer.waiting > 0 { writer.drain(); usleep(2000) }
    try await Task.sleep(nanoseconds: 300_000_000)
    let copy = folder.appendingPathComponent("cut.mov")
    try FileManager.default.copyItem(at: url, to: copy)
    let cut = try await RecordedMovie.read(copy)
    XCTAssertGreaterThan(cut.duration, 8)
    XCTAssertEqual(cut.pictures.map(\.number), Array(0..<cut.pictures.count))
    XCTAssertGreaterThan(cut.pictures.count, 480)
    XCTAssertGreaterThan(Double(cut.samples.count) / 48000, 8)

    // Cut inside a fragment as well.
    let size = try FileManager.default.attributesOfItem(atPath: copy.path)[.size] as! Int
    let handle = try FileHandle(forWritingTo: copy)
    try handle.truncate(atOffset: UInt64(size * 6 / 10))
    try handle.close()
    let torn = try await RecordedMovie.read(copy)
    XCTAssertGreaterThan(torn.pictures.count, 240)
    XCTAssertEqual(torn.pictures.map(\.number), Array(0..<torn.pictures.count))

    let error = await RecordingTest.finish(writer, at: start + 10_000_000_000)
    XCTAssertNil(error)
    let whole = try await RecordedMovie.read(url)
    XCTAssertEqual(whole.pictures.count, 600)
    XCTAssertEqual(whole.duration, 10, accuracy: 0.001)
  }

  /// The library moves to another encoder with the same size: one track with two descriptions.
  func testANewDescriptionOfTheSameSizeContinuesTheTrack() async throws {
    let first = try RecordingTest.encode(0..<60)
    // Another level in the parameter sets, as every other encoder has.
    let start = start
    let second = try RecordingTest.encode(60..<120, rate: 240, bits: 60_000_000) { start + UInt64($0) * 1_000_000_000 / 60 }
    XCTAssertNotEqual(RecordingTest.parameterSets(first[0].format), RecordingTest.parameterSets(second[0].format))
    let url = try RecordingTest.folder(self).appendingPathComponent("two.mov")
    let writer = try write(first + second, to: url)
    let error = await RecordingTest.finish(writer, at: start + 2_000_000_000)
    XCTAssertNil(error)
    let movie = try await RecordedMovie.read(url)
    XCTAssertEqual(movie.pictures.map(\.number), Array(0..<120))
    XCTAssertEqual(movie.descriptions, 2)
  }

  func testIrregularPicturesKeepTheirOwnTimes() async throws {
    // A game at 50, 120 and 17 pictures per second, then a still picture for two seconds.
    var times = [UInt64](), now = start
    for index in 0..<90 {
      times.append(now)
      now += [20_000_000, 8_333_333, 58_823_529][index / 30]
    }
    times.append(now + 2_000_000_000)
    let pictures = try RecordingTest.encode(0..<times.count, time: { times[$0] })
    let url = try RecordingTest.folder(self).appendingPathComponent("irregular.mov")
    let writer = try write(pictures, to: url, sound: false)
    let error = await RecordingTest.finish(writer, at: times.last! + 500_000_000)
    XCTAssertNil(error)
    let movie = try await RecordedMovie.read(url)
    XCTAssertEqual(movie.tracks, 1)
    XCTAssertEqual(movie.pictures.count, times.count)
    for (picture, time) in zip(movie.pictures, times) {
      XCTAssertEqual(picture.time, Double(time - start) / 1e9, accuracy: 0.00001)
    }
    XCTAssertEqual(movie.duration, Double(times.last! - start) / 1e9 + 0.5, accuracy: 0.001)
  }
}
