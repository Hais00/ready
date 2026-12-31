// SPDX-License-Identifier: GPL-3.0-only
import AVFoundation
import ReadyHostedView
import LauncherCore
import XCTest
@testable import ReadyLauncher

/// The picture of an external card: from its socket into the file, without encoding again.
final class RecordingStreamTests: XCTestCase {
  private let start: UInt64 = 1_000_000_000_000

  /// Runs CARD against a session and returns its files and how the source ended.
  private func record(_ card: FakeCard, until end: UInt64, stopAfter count: Int? = nil,
                      codec: RecordingSettings.Codec = .hevc) async throws -> (files: [URL], ends: [RecordingEnd], dropped: Int) {
    var options = RecordingFileSession.Options(folder: try RecordingTest.folder(self), sound: false)
    options.available = { _ in .max }
    let session = RecordingFileSession(options) { _ in }
    try session.prepare()
    session.begin(source: 1)
    let ends = Collected<RecordingEnd>(), pictures = Collected<UInt64>()
    let source = StreamPictureSource(card.endpoint, patience: 1)
    source.start(.init(width: 640, height: 360, codec: codec, interval: 0, bitsPerSecond: 12_000_000)) { event in
      switch event {
      case .picture(let picture): session.append(picture, source: 1); pictures.add(picture.time)
      case .dropped(let count): session.dropped(count)
      case .ended(let end): ends.add(end)
      }
    }
    let limit = Date().addingTimeInterval(20)
    while ends.values.isEmpty, pictures.values.count < count ?? .max, Date() < limit { try await Task.sleep(nanoseconds: 2_000_000) }
    if count != nil { await withCheckedContinuation { done in source.stop { done.resume() } } }
    let files: [URL] = try await withCheckedThrowingContinuation { done in
      session.finish(at: end) { files, error in
        if let error { done.resume(throwing: error) } else { done.resume(returning: files) }
      }
    }
    return (files, ends.values, session.droppedPictures)
  }

  func testEveryPictureOfTheCardIsInTheFileUnchanged() async throws {
    for codec in RecordingSettings.Codec.allCases {
      let pictures = try RecordingTest.encode(0..<120, codec: codec)
      let card = FakeCard { card in
        card.format(pictures[0])
        for picture in pictures { card.picture(picture) }
        while !card.isStopped { usleep(500) }
        card.send(READY_RECORDING_END)
      }
      let result = try await record(card, until: start + 2_000_000_000, stopAfter: 120, codec: codec)
      XCTAssertEqual(result.ends, [])
      XCTAssertEqual(card.request?.width, 640)
      XCTAssertEqual(card.request?.codec, UInt32(codec == .hevc ? READY_RECORDING_HEVC : READY_RECORDING_H264))
      XCTAssertEqual(card.bitRate, 12_000_000)
      XCTAssertEqual(result.files.count, 1)
      let movie = try await RecordedMovie.read(result.files[0])
      XCTAssertEqual(movie.pictures.map(\.number), Array(0..<120))
      XCTAssertEqual(movie.duration, 2, accuracy: 0.001)
      for picture in movie.pictures { XCTAssertEqual(picture.time, Double(picture.number) / 60, accuracy: 0.00001) }

      // The very bytes of the encoder, picture by picture.
      let asset = AVURLAsset(url: result.files[0])
      let track = try await asset.loadTracks(withMediaType: .video)[0]
      let reader = try AVAssetReader(asset: asset), output = AVAssetReaderTrackOutput(track: track, outputSettings: nil)
      reader.add(output)
      reader.startReading()
      var index = 0
      while let sample = output.copyNextSampleBuffer() {
        guard let data = sample.dataBuffer, sample.numSamples > 0 else { continue }
        XCTAssertEqual(try data.dataBytes(), try pictures[index].data.dataBytes(), "picture \(index)")
        index += 1
      }
      XCTAssertEqual(index, 120)
    }
  }

  func testSkippedPicturesLeaveTheirTimeToTheOneBefore() async throws {
    // The encoder skipped 30 to 44, before it encoded them.
    let start = start
    let pictures = try RecordingTest.encode(0..<60) { start + UInt64($0 < 30 ? $0 : $0 + 15) * 1_000_000_000 / 60 }
    let card = FakeCard { card in
      card.format(pictures[0])
      for (index, picture) in pictures.enumerated() { card.picture(picture, flags: index == 30 ? READY_RECORDING_DROPPED : 0) }
      card.send(READY_RECORDING_END)
    }
    let result = try await record(card, until: start + 1_250_000_000)
    XCTAssertEqual(result.ends, [.closed])
    XCTAssertEqual(result.dropped, 1)
    let movie = try await RecordedMovie.read(result.files[0])
    XCTAssertEqual(movie.pictures.map(\.number), Array(0..<60))
    XCTAssertEqual(movie.pictures[29].time, 29.0 / 60, accuracy: 0.0001)
    XCTAssertEqual(movie.pictures[30].time, 45.0 / 60, accuracy: 0.0001)
    XCTAssertEqual(movie.duration, 1.25, accuracy: 0.001)
  }

  func testAnotherSizeBeginsAnotherFile() async throws {
    let start = start
    let small = try RecordingTest.encode(0..<60)
    let large = try RecordingTest.encode(60..<120, width: 1280, height: 720) { start + UInt64($0) * 1_000_000_000 / 60 }
    let card = FakeCard { card in
      card.format(small[0])
      small.forEach { card.picture($0) }
      card.format(large[0])
      large.forEach { card.picture($0) }
      card.send(READY_RECORDING_END)
    }
    let result = try await record(card, until: start + 2_000_000_000)
    XCTAssertEqual(result.files.count, 2)
    let first = try await RecordedMovie.read(result.files[0]), second = try await RecordedMovie.read(result.files[1])
    XCTAssertEqual(first.pictures.map(\.number), Array(0..<60))
    XCTAssertEqual(second.pictures.map(\.number), Array(60..<120))
    XCTAssertEqual(Set(first.pictures.map(\.width)), [640])
    XCTAssertEqual(Set(second.pictures.map(\.width)), [1280])
    XCTAssertEqual(first.duration + second.duration, 2, accuracy: 0.001)
  }

  func testAnErrorOrALostCardEndsWithAPlayableFile() async throws {
    let pictures = try RecordingTest.encode(0..<60)
    for lost in [false, true] {
      let card = FakeCard { card in
        card.format(pictures[0])
        pictures.forEach { card.picture($0) }
        if !lost { card.send(READY_RECORDING_ERROR, Data("NVENC: device lost".utf8)) }
      }
      let result = try await record(card, until: start + 1_000_000_000)
      XCTAssertEqual(result.ends, [.failed(lost ? loc("la scheda ha chiuso la registrazione") : RecordingError.text("NVENC: device lost"))])
      let movie = try await RecordedMovie.read(result.files[0])
      XCTAssertEqual(movie.pictures.map(\.number), Array(0..<60))
    }
  }

  func testACardThatDoesNotAnswerStopCostsOnlyThePatience() async throws {
    let pictures = try RecordingTest.encode(0..<30)
    let card = FakeCard { card in
      card.format(pictures[0])
      pictures.forEach { card.picture($0) }
      Thread.sleep(forTimeInterval: 6)
    }
    let begin = Date()
    let result = try await record(card, until: start + 500_000_000, stopAfter: 30)
    XCTAssertLessThan(Date().timeIntervalSince(begin), 4)
    let movie = try await RecordedMovie.read(result.files[0])
    XCTAssertEqual(movie.pictures.count, 30)
  }

  func testUnknownDataIsRefused() async throws {
    let garbage = FakeCard { card in card.send(READY_RECORDING_PICTURE, flags: READY_RECORDING_KEY, Data([0, 0, 1, 2, 3])) }
    let result = try await record(garbage, until: start)
    XCTAssertEqual(result.ends, [.failed(RecordingError.text("a picture arrived before its format"))])
    XCTAssertEqual(result.files, [])
    let wrong = FakeCard { card in card.send(READY_RECORDING_FORMAT, codec: READY_RECORDING_HEVC, width: 640, height: 360, Data([0, 0, 0, 1, 0x40, 1])) }
    let other = try await record(wrong, until: start)
    guard case .failed = other.ends.first else { return XCTFail("\(other.ends)") }
  }

  /// Six gray pictures of 128×128 from libaom, as AV1 units (`ffmpeg -f obu`).
  private static let av1 = Data(base64Encoded: """
    EgAKCgAAAAM3/+bXyAIyFRAAg0ACCCCIAAC0VY+ZaeYxgJru6hIAMhQwA4CA/fgGlUAmmmmKCBCAAJbPaBIAMhQwBAEFffgGlyAyyyyKDSCAAJ
    uagBIAMhMwBgIJ/fgGlwAwwwwKDRCAAJ5kEgAyEzAIBA59+AaW4DDDDAoNEIAAn7gSADITMAoIEv35BpZALLLLCg0QAACgYA==
    """, options: .ignoreUnknownCharacters)!

  func testAV1OfACardIsWrittenAsItIs() async throws {
    // A temporal delimiter begins every picture.
    var units = [Data]()
    Self.av1.withUnsafeBytes { bytes in
      for unit in try! AV1Stream.units(bytes) {
        if unit.type == AV1Stream.temporalDelimiter { units.append(Data()) }
        units[units.count - 1] += bytes[unit.range]
      }
    }
    XCTAssertEqual(units.count, 6)
    let start = start, pictures = units
    let card = FakeCard { card in
      card.send(READY_RECORDING_FORMAT, codec: READY_RECORDING_AV1, width: 128, height: 128, pictures[0])
      for (index, picture) in pictures.enumerated() {
        card.send(READY_RECORDING_PICTURE, flags: index == 0 ? READY_RECORDING_KEY : 0,
                  time: start + UInt64(index) * 1_000_000_000 / 60, picture)
      }
      card.send(READY_RECORDING_END)
    }
    let result = try await record(card, until: start + 100_000_000)
    XCTAssertEqual(result.ends, [.closed])
    let asset = AVURLAsset(url: result.files[0])
    let track = try await asset.loadTracks(withMediaType: .video)[0]
    let format = try await track.load(.formatDescriptions)[0]
    XCTAssertEqual(format.mediaSubType.rawValue, kCMVideoCodecType_AV1)
    XCTAssertEqual(format.dimensions.width, 128)
    let reader = try AVAssetReader(asset: asset), output = AVAssetReaderTrackOutput(track: track, outputSettings: nil)
    reader.add(output)
    reader.startReading()
    var count = 0
    while let sample = output.copyNextSampleBuffer() { count += sample.numSamples }
    XCTAssertEqual(count, 6)
  }

  func testStartCodesAndPaddingAreFound() {
    let data: [UInt8] = [0, 0, 0, 1, 0x40, 1, 9, 0, 0, 1, 0x26, 1, 0, 0, 3, 1, 0, 0, 0, 0, 1, 0x02, 7, 0, 0]
    let units = data.withUnsafeBytes { AnnexB.units($0).map { Array(data[$0]) } }
    XCTAssertEqual(units, [[0x40, 1, 9], [0x26, 1, 0, 0, 3, 1], [0x02, 7]])
    XCTAssertEqual([UInt8]([0, 0, 1]).withUnsafeBytes { AnnexB.units($0) }, [])
    XCTAssertEqual([UInt8]().withUnsafeBytes { AnnexB.units($0) }, [])
    XCTAssertEqual([UInt8]([1, 0, 0]).withUnsafeBytes { AnnexB.units($0) }, [])
  }
}
