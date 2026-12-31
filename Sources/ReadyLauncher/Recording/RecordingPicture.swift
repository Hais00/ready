// SPDX-License-Identifier: GPL-3.0-only
import CoreMedia
import Foundation
import LauncherCore

/// The clock of every picture and sound of a recording: CLOCK_UPTIME_RAW, which is
/// mach_absolute_time in nanoseconds and the host time of Core Audio and ScreenCaptureKit.
enum RecordingClock {
  static var now: UInt64 { clock_gettime_nsec_np(CLOCK_UPTIME_RAW) }
  static func nanoseconds(_ time: CMTime) -> UInt64? {
    guard time.isNumeric else { return nil }
    let value = CMTimeConvertScale(time, timescale: 1_000_000_000, method: .roundHalfAwayFromZero).value
    return value > 0 ? UInt64(value) : nil
  }
}

/// One encoded picture, in decode order. No picture refers to a later one.
struct RecordingPicture {
  let data: CMBlockBuffer
  let format: CMVideoFormatDescription
  let time: UInt64
  let isKey: Bool
  let bytes: Int
}

struct RecordingRequest {
  var width: Int
  var height: Int
  var codec: RecordingSettings.Codec
  /// The shortest time between two pictures; zero for the display's rate.
  var interval: UInt64
  var bitsPerSecond: Int
}

enum RecordingSourceEvent {
  case picture(RecordingPicture)
  /// Pictures were skipped because the encoder was busy.
  case dropped(Int)
  /// The source stopped by itself. The text is for the log.
  case ended(RecordingEnd)
}

enum RecordingEnd: Equatable {
  /// The other side finished on its own.
  case closed
  /// The user stopped the capture from the menu bar.
  case byUser
  case failed(String)
}

/// Where the pictures come from: Ready's window on the Mac, or the external card's encoder.
protocol RecordingPictureSource: AnyObject {
  /// Events arrive in order on threads of the source, never after `stop` completed.
  func start(_ request: RecordingRequest, deliver: @escaping (RecordingSourceEvent) -> Void)
  /// Delivers what was already captured, then completes on any queue.
  func stop(completion: @escaping () -> Void)
}

struct RecordingError: LocalizedError, Equatable {
  let errorDescription: String?
  init(_ message: String) { errorDescription = message }
  /// For what only a developer can act on: the words are ours, the detail is not translated.
  init(detail: String) { errorDescription = Self.text(detail) }
  static func text(_ detail: String) -> String { loc("il codificatore video si è fermato (dettaglio tecnico: %1$@)", detail) }
}

/// Annex B, as encoders write it, to the length-prefixed form of a movie file.
enum AnnexB {
  /// Ranges of the units without their start codes.
  static func units(_ data: UnsafeRawBufferPointer) -> [Range<Int>] {
    guard let base = data.baseAddress else { return [] }
    var result = [Range<Int>](), begin: Int?, index = 2
    while index < data.count, let found = memchr(base + index, 1, data.count - index) {
      let one = base.distance(to: UnsafeRawPointer(found))
      index = one + 1
      guard data[one - 1] == 0, data[one - 2] == 0 else { continue }
      // A longer start code, and padding before it, are zero bytes of no unit.
      if let begin { append(begin..<(one - 2), data, &result) }
      begin = index
      index += 2
    }
    if let begin { append(begin..<data.count, data, &result) }
    return result
  }

  private static func append(_ range: Range<Int>, _ data: UnsafeRawBufferPointer, _ result: inout [Range<Int>]) {
    var end = range.upperBound
    while end > range.lowerBound, data[end - 1] == 0 { end -= 1 }
    if end > range.lowerBound { result.append(range.lowerBound..<end) }
  }

  static func isParameterSet(_ first: UInt8, _ codec: RecordingSettings.Codec) -> Bool {
    codec == .hevc ? (32...34).contains(first >> 1 & 0x3f) : [7, 8].contains(first & 0x1f)
  }

  static func format(_ data: Data, codec: RecordingSettings.Codec) throws -> CMVideoFormatDescription {
    let sets = data.withUnsafeBytes { bytes in
      units(bytes).filter { isParameterSet(bytes[$0.lowerBound], codec) }.map { [UInt8](bytes[$0]) }
    }
    var result: CMFormatDescription?
    let pointers = sets.map { set in
      let copy = UnsafeMutablePointer<UInt8>.allocate(capacity: set.count)
      copy.initialize(from: set, count: set.count)
      return UnsafePointer(copy)
    }
    defer { pointers.forEach { $0.deallocate() } }
    let sizes = sets.map(\.count)
    let status = codec == .hevc
      ? CMVideoFormatDescriptionCreateFromHEVCParameterSets(allocator: nil, parameterSetCount: sets.count,
          parameterSetPointers: pointers, parameterSetSizes: sizes, nalUnitHeaderLength: 4, extensions: nil,
          formatDescriptionOut: &result)
      : CMVideoFormatDescriptionCreateFromH264ParameterSets(allocator: nil, parameterSetCount: sets.count,
          parameterSetPointers: pointers, parameterSetSizes: sizes, nalUnitHeaderLength: 4, formatDescriptionOut: &result)
    guard status == noErr, let result else { throw RecordingError(detail: "parameter sets refused (\(status), \(sets.count) sets)") }
    return result
  }

  /// The parameter sets live in the file's description; repeated ones are left out.
  static func sample(_ data: UnsafeRawBufferPointer, codec: RecordingSettings.Codec) throws -> (CMBlockBuffer, Int) {
    guard let base = data.baseAddress else { throw RecordingError(detail: "empty picture") }
    let kept = units(data).filter { !isParameterSet(data[$0.lowerBound], codec) }
    let size = kept.reduce(0) { $0 + 4 + $1.count }
    guard size > 0, let memory = malloc(size) else { throw RecordingError(detail: "picture without slices") }
    var offset = 0
    for unit in kept {
      memory.storeBytes(of: UInt32(unit.count).bigEndian, toByteOffset: offset, as: UInt32.self)
      memcpy(memory + offset + 4, base + unit.lowerBound, unit.count)
      offset += 4 + unit.count
    }
    return (try block(memory, size), size)
  }

  /// Takes MEMORY over.
  static func block(_ memory: UnsafeMutableRawPointer, _ size: Int) throws -> CMBlockBuffer {
    var block: CMBlockBuffer?
    let status = CMBlockBufferCreateWithMemoryBlock(allocator: nil, memoryBlock: memory, blockLength: size,
      blockAllocator: kCFAllocatorMalloc, customBlockSource: nil, offsetToData: 0, dataLength: size, flags: 0,
      blockBufferOut: &block)
    guard status == noErr, let block else {
      free(memory)
      throw RecordingError(detail: "no memory for a picture (\(status))")
    }
    return block
  }
}
