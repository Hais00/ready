// SPDX-License-Identifier: GPL-3.0-only
import AVFoundation
import CoreMedia
import ReadyHostedView
import VideoToolbox
import XCTest
@testable import ReadyLauncher

/// Pictures that carry their number, so that a file can be checked picture by picture.
enum NumberedPicture {
  static let bits = 16

  static func make(_ number: Int, width: Int, height: Int, flash: Bool = false) -> CVPixelBuffer {
    var buffer: CVPixelBuffer?
    CVPixelBufferCreate(nil, width, height, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
      [kCVPixelBufferIOSurfacePropertiesKey: [:]] as CFDictionary, &buffer)
    let image = buffer!
    CVPixelBufferLockBaseAddress(image, [])
    defer { CVPixelBufferUnlockBaseAddress(image, []) }
    let luma = CVPixelBufferGetBaseAddressOfPlane(image, 0)!.assumingMemoryBound(to: UInt8.self)
    let stride = CVPixelBufferGetBytesPerRowOfPlane(image, 0)
    // Whole rows are copied: a loop over every pixel is too slow for real time in a debug build.
    let digits = (0..<width).map { number >> ($0 * bits / width) & 1 == 1 ? UInt8(220) : 30 }
    // Something that moves, so that the pictures depend on each other.
    let texture = (0..<(width + 128)).map { flash ? UInt8(235) : UInt8(40 + $0 % 128) }
    digits.withUnsafeBufferPointer { digits in
      texture.withUnsafeBufferPointer { texture in
        for y in 0..<height {
          memcpy(luma + y * stride, y < height / 2 ? digits.baseAddress! : texture.baseAddress! + (y + number * 4) % 128, width)
        }
      }
    }
    memset(CVPixelBufferGetBaseAddressOfPlane(image, 1)!, 128,
           CVPixelBufferGetBytesPerRowOfPlane(image, 1) * CVPixelBufferGetHeightOfPlane(image, 1))
    return image
  }

  static func number(of image: CVPixelBuffer) -> Int {
    CVPixelBufferLockBaseAddress(image, .readOnly)
    defer { CVPixelBufferUnlockBaseAddress(image, .readOnly) }
    let width = CVPixelBufferGetWidth(image), height = CVPixelBufferGetHeight(image)
    let luma = CVPixelBufferGetBaseAddressOfPlane(image, 0)!.assumingMemoryBound(to: UInt8.self)
    let stride = CVPixelBufferGetBytesPerRowOfPlane(image, 0)
    return (0..<bits).reduce(0) { value, bit in
      value | (luma[height / 4 * stride + width * (2 * bit + 1) / (2 * bits)] > 128 ? 1 << bit : 0)
    }
  }
}

struct RecordedMovie {
  struct Picture { let number: Int, time: Double, width: Int, height: Int }
  var pictures = [Picture]()
  var samples = [Float]() // left channel at 48 kHz
  var soundStart = 0.0
  var duration = 0.0
  var codecs = Set<FourCharCode>()
  var descriptions = 0
  var tracks = 0

  static func read(_ url: URL) async throws -> RecordedMovie {
    var movie = RecordedMovie()
    let asset = AVURLAsset(url: url)
    movie.duration = try await asset.load(.duration).seconds
    movie.tracks = try await asset.load(.tracks).count
    if let track = try await asset.loadTracks(withMediaType: .video).first {
      for format in try await track.load(.formatDescriptions) {
        movie.codecs.insert(format.mediaSubType.rawValue)
        movie.descriptions += 1
      }
      let reader = try AVAssetReader(asset: asset)
      let output = AVAssetReaderTrackOutput(track: track, outputSettings: [
        kCVPixelBufferPixelFormatTypeKey as String: kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange])
      reader.add(output)
      reader.startReading()
      while let sample = output.copyNextSampleBuffer() {
        guard let image = sample.imageBuffer else { continue }
        movie.pictures.append(.init(number: NumberedPicture.number(of: image), time: sample.presentationTimeStamp.seconds,
          width: CVPixelBufferGetWidth(image), height: CVPixelBufferGetHeight(image)))
      }
      if reader.status == .failed { throw reader.error! }
    }
    if let track = try await asset.loadTracks(withMediaType: .audio).first {
      let reader = try AVAssetReader(asset: asset)
      let output = AVAssetReaderTrackOutput(track: track, outputSettings: [
        AVFormatIDKey: kAudioFormatLinearPCM, AVLinearPCMIsFloatKey: true, AVLinearPCMBitDepthKey: 32,
        AVLinearPCMIsNonInterleaved: false, AVLinearPCMIsBigEndianKey: false, AVNumberOfChannelsKey: 2, AVSampleRateKey: 48000])
      reader.add(output)
      reader.startReading()
      var first = true
      while let sample = output.copyNextSampleBuffer() {
        guard let block = sample.dataBuffer else { continue }
        if first { movie.soundStart = sample.presentationTimeStamp.seconds; first = false }
        var values = [Float](repeating: 0, count: CMBlockBufferGetDataLength(block) / 4)
        CMBlockBufferCopyDataBytes(block, atOffset: 0, dataLength: values.count * 4, destination: &values)
        movie.samples += stride(from: 0, to: values.count, by: 2).map { values[$0] }
      }
      if reader.status == .failed { throw reader.error! }
    }
    return movie
  }
}

/// Collects what the threads of the code under test deliver.
final class Collected<Value>: @unchecked Sendable {
  private let lock = NSLock()
  private var list = [Value]()
  func add(_ value: Value) { lock.withLock { list.append(value) } }
  var values: [Value] { lock.withLock { list } }
}

enum RecordingTest {
  static func folder(_ test: XCTestCase) throws -> URL {
    // Foundation ignores TMPDIR here, and the internal disk may be nearly full.
    let root = ProcessInfo.processInfo.environment["TMPDIR"].map { URL(fileURLWithPath: $0, isDirectory: true) }
      ?? FileManager.default.temporaryDirectory
    let url = root.appendingPathComponent("ready-recording-" + UUID().uuidString)
    try FileManager.default.createDirectory(at: url, withIntermediateDirectories: true)
    test.addTeardownBlock { try? FileManager.default.removeItem(at: url) }
    return url
  }

  /// Encodes COUNT numbered pictures in the media engine.
  static func encode(_ numbers: Range<Int>, width: Int = 640, height: Int = 360, codec: RecordingSettings.Codec = .hevc,
                     rate: Double = 60, bits: Int = 8_000_000, from start: UInt64 = 1_000_000_000_000,
                     time: ((Int) -> UInt64)? = nil) throws -> [RecordingPicture] {
    let pictures = Collected<RecordingPicture>(), failures = Collected<OSStatus>()
    let request = RecordingRequest(width: width, height: height, codec: codec, interval: 0, bitsPerSecond: bits)
    let encoder = try PictureEncoder(request, frameRate: rate, limit: 8, deliver: { pictures.add($0) }, failed: { failures.add($0) })
    XCTAssertTrue(encoder.isHardware)
    for number in numbers {
      let at = time?(number) ?? start + UInt64((Double(number) * 1e9 / rate).rounded())
      let image = NumberedPicture.make(number, width: width, height: height)
      while encoder.encode(image, time: at) == .busy { usleep(500) }
    }
    encoder.finish()
    XCTAssertEqual(failures.values, [])
    return pictures.values
  }

  /// What an encoder of a card would send: start codes, and the parameter sets by themselves.
  static func annexB(_ picture: RecordingPicture) -> Data {
    var bytes = [UInt8](repeating: 0, count: picture.bytes)
    CMBlockBufferCopyDataBytes(picture.data, atOffset: 0, dataLength: bytes.count, destination: &bytes)
    var data = Data(), offset = 0
    while offset + 4 <= bytes.count {
      let size = bytes[offset..<offset + 4].reduce(0) { $0 << 8 | Int($1) }
      data += [0, 0, 0, 1] + bytes[(offset + 4)..<(offset + 4 + size)]
      offset += 4 + size
    }
    return data
  }

  static func parameterSets(_ format: CMVideoFormatDescription) -> Data {
    let hevc = format.mediaSubType == .hevc
    var data = Data(), count = 0, index = 0
    repeat {
      var set: UnsafePointer<UInt8>?, size = 0
      if hevc {
        CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(format, parameterSetIndex: index, parameterSetPointerOut: &set,
          parameterSetSizeOut: &size, parameterSetCountOut: &count, nalUnitHeaderLengthOut: nil)
      } else {
        CMVideoFormatDescriptionGetH264ParameterSetAtIndex(format, parameterSetIndex: index, parameterSetPointerOut: &set,
          parameterSetSizeOut: &size, parameterSetCountOut: &count, nalUnitHeaderLengthOut: nil)
      }
      if let set { data += [0, 0, 0, 1] + UnsafeBufferPointer(start: set, count: size) }
      index += 1
    } while index < count
    return data
  }

  static func finish(_ writer: RecordingWriter, at time: UInt64) async -> Error? {
    let queue = DispatchQueue(label: "test.writer")
    return await withCheckedContinuation { done in
      queue.async { writer.finish(at: time, on: queue) { done.resume(returning: $0) } }
    }
  }

  static func tone(_ frames: Int, from first: Int64 = 0, hertz: Double = 440, rate: Double = 48000, level: Float = 0.25) -> [Float] {
    (0..<frames).flatMap { frame -> [Float] in
      let value = level * Float(sin(2 * .pi * hertz * Double(Int64(frame) + first) / rate))
      return [value, value]
    }
  }
}

/// An external card's encoder at the other end of the socket.
final class FakeCard: @unchecked Sendable {
  let ready: Int32
  private let card: Int32
  private let lock = NSLock()
  private(set) var start: ReadyRecordingPacket?
  private(set) var bitRate: UInt32 = 0
  private(set) var stopped = false
  /// Runs on its own thread once START arrived.
  private let run: (FakeCard) -> Void

  init(_ run: @escaping (FakeCard) -> Void) {
    var ends: [Int32] = [0, 0]
    socketpair(AF_UNIX, SOCK_STREAM, 0, &ends)
    ready = ends[0]
    card = ends[1]
    var yes: Int32 = 1
    setsockopt(card, SOL_SOCKET, SO_NOSIGPIPE, &yes, 4)
    self.run = run
    Thread.detachNewThread { [self] in
      guard let first = read(), first.kind == UInt16(READY_RECORDING_START) else { return }
      lock.withLock { start = first }
      Thread.detachNewThread { [self] in
        while let packet = read() { if packet.kind == UInt16(READY_RECORDING_STOP) { lock.withLock { stopped = true } } }
      }
      run(self)
      close(card)
    }
  }

  var endpoint: RecordingStreamEndpoint { .init(socket: ready, width: 640, height: 360, refresh: 60) }
  var isStopped: Bool { lock.withLock { stopped } }
  var request: ReadyRecordingPacket? { lock.withLock { start } }

  private func read() -> ReadyRecordingPacket? {
    var packet = ReadyRecordingPacket()
    guard recv(card, &packet, 48, MSG_WAITALL) == 48 else { return nil }
    if packet.bytes == 4 { withUnsafeMutableBytes(of: &bitRate) { _ = recv(card, $0.baseAddress!, 4, MSG_WAITALL) } }
    return packet
  }

  func send(_ kind: Int, flags: Int = 0, codec: Int = 0, width: Int = 0, height: Int = 0, time: UInt64 = 0, _ payload: Data = Data()) {
    var packet = ReadyRecordingPacket(magic: READY_RECORDING_MAGIC, version: UInt16(READY_RECORDING_VERSION), kind: UInt16(kind),
      flags: UInt32(flags), codec: UInt32(codec), width: UInt32(width), height: UInt32(height), bytes: UInt32(payload.count),
      reserved: 0, pts_ns: time, duration_ns: 0)
    var data = Data(bytes: &packet, count: 48)
    data += payload
    data.withUnsafeBytes { bytes in
      var offset = 0
      while offset < bytes.count {
        // Small pieces: the reader must put packets together itself.
        let count = write(card, bytes.baseAddress! + offset, min(bytes.count - offset, 4093))
        if count <= 0 { return }
        offset += count
      }
    }
  }

  func format(_ picture: RecordingPicture) {
    let size = CMVideoFormatDescriptionGetDimensions(picture.format)
    send(READY_RECORDING_FORMAT, codec: picture.format.mediaSubType == .hevc ? READY_RECORDING_HEVC : READY_RECORDING_H264,
         width: Int(size.width), height: Int(size.height), RecordingTest.parameterSets(picture.format))
  }

  func picture(_ picture: RecordingPicture, flags: Int = 0) {
    // Encoders repeat their parameter sets before key pictures.
    let sets = picture.isKey ? RecordingTest.parameterSets(picture.format) : Data()
    send(READY_RECORDING_PICTURE, flags: flags | (picture.isKey ? READY_RECORDING_KEY : 0), time: picture.time,
         sets + RecordingTest.annexB(picture))
  }
}
