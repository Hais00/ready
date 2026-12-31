// SPDX-License-Identifier: GPL-3.0-only
import CoreMedia
import Foundation

/// AV1 as a movie file stores it. AVAssetWriter copies `av01` but takes its description only
/// ready-made, so the few fields of `av1C` are read here from the sequence header
/// (AV1 bitstream specification 5.5, AV1 in ISO-BMFF 2.3).
enum AV1Stream {
  static let sequenceHeader = 1, temporalDelimiter = 2, tileList = 8, padding = 15

  /// Units with their header, and where their payload begins.
  static func units(_ data: UnsafeRawBufferPointer) throws -> [(type: Int, range: Range<Int>, payload: Int)] {
    var result = [(type: Int, range: Range<Int>, payload: Int)](), index = 0
    while index < data.count {
      let begin = index, header = data[index]
      guard header & 0x80 == 0 else { throw RecordingError(detail: "invalid AV1 unit") }
      index += header & 4 != 0 ? 2 : 1
      // Every unit but the last one needs its size, and a file wants it in all of them.
      guard header & 2 != 0 else { throw RecordingError(detail: "AV1 unit without a size") }
      var size = 0, shift = 0
      while true {
        guard index < data.count, shift < 32 else { throw RecordingError(detail: "invalid AV1 unit size") }
        size |= Int(data[index] & 0x7f) << shift
        shift += 7
        index += 1
        if data[index - 1] & 0x80 == 0 { break }
      }
      guard size <= data.count - index else { throw RecordingError(detail: "AV1 unit longer than its packet") }
      result.append((Int(header >> 3 & 15), begin..<(index + size), index))
      index += size
    }
    return result
  }

  static func sample(_ data: UnsafeRawBufferPointer) throws -> (CMBlockBuffer, Int) {
    let kept = try units(data).filter { ![temporalDelimiter, tileList, padding].contains($0.type) }.map(\.range)
    let size = kept.reduce(0) { $0 + $1.count }
    guard size > 0, let memory = malloc(size) else { throw RecordingError(detail: "AV1 picture without a frame") }
    var offset = 0
    for range in kept {
      memcpy(memory + offset, data.baseAddress! + range.lowerBound, range.count)
      offset += range.count
    }
    return (try AnnexB.block(memory, size), size)
  }

  static func format(_ data: Data) throws -> CMVideoFormatDescription {
    let header: [UInt8] = try data.withUnsafeBytes { bytes in
      guard let unit = try units(bytes).first(where: { $0.type == sequenceHeader }) else {
        throw RecordingError(detail: "AV1 format without a sequence header")
      }
      return [UInt8](bytes[unit.range])
    }
    let fields = try header.withUnsafeBytes { bytes in
      try SequenceHeader(UnsafeRawBufferPointer(rebasing: bytes[units(bytes)[0].payload...]))
    }
    let configuration = Data([0x81, UInt8(fields.profile << 5 | fields.level), fields.formatBits, 0] + header)
    let extensions: [CFString: Any] = [
      kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms: ["av1C": configuration],
    ]
    var format: CMVideoFormatDescription?
    let status = CMVideoFormatDescriptionCreate(allocator: nil, codecType: kCMVideoCodecType_AV1,
      width: Int32(fields.width), height: Int32(fields.height), extensions: extensions as CFDictionary,
      formatDescriptionOut: &format)
    guard status == noErr, let format else { throw RecordingError(detail: "AV1 format refused (\(status))") }
    return format
  }

  struct SequenceHeader {
    var profile = 0, level = 0, width = 0, height = 0
    var formatBits: UInt8 = 0

    init(_ data: UnsafeRawBufferPointer) throws {
      var bits = Bits(data: data)
      profile = try bits.read(3)
      _ = try bits.read(1)
      var tier = 0
      if try bits.flag() {
        level = try bits.read(5)
      } else {
        var decoderModel = false, delayBits = 0
        if try bits.flag() { // timing_info
          _ = try bits.read(32); _ = try bits.read(32)
          if try bits.flag() { try bits.skipVariable() }
          decoderModel = try bits.flag()
          if decoderModel {
            delayBits = try bits.read(5) + 1
            _ = try bits.read(32); _ = try bits.read(10)
          }
        }
        let displayDelay = try bits.flag(), points = try bits.read(5) + 1
        for point in 0..<points {
          _ = try bits.read(12)
          let pointLevel = try bits.read(5), pointTier = pointLevel > 7 ? try bits.read(1) : 0
          if point == 0 { level = pointLevel; tier = pointTier }
          if decoderModel, try bits.flag() { _ = try bits.read(delayBits); _ = try bits.read(delayBits); _ = try bits.read(1) }
          if displayDelay, try bits.flag() { _ = try bits.read(4) }
        }
      }
      let widthBits = try bits.read(4) + 1, heightBits = try bits.read(4) + 1
      width = try bits.read(widthBits) + 1
      height = try bits.read(heightBits) + 1
      try bits.skipTools(reduced: data[0] & 0x08 != 0)
      let high = try bits.flag()
      let twelve = profile == 2 && high ? try bits.flag() : false
      let depth = twelve ? 12 : high ? 10 : 8
      let mono = profile == 1 ? false : try bits.flag()
      var primaries = 2, transfer = 2, matrix = 2
      if try bits.flag() { primaries = try bits.read(8); transfer = try bits.read(8); matrix = try bits.read(8) }
      var x = true, y = true, position = 0
      if !mono {
        if primaries == 1, transfer == 13, matrix == 0 { x = false; y = false }
        else {
          _ = try bits.read(1)
          if profile == 1 { x = false; y = false }
          else if profile == 2 {
            if depth == 12 { x = try bits.flag(); y = x ? try bits.flag() : false } else { y = false }
          }
          if x && y { position = try bits.read(2) }
        }
      }
      formatBits = UInt8(tier << 7 | (high ? 64 : 0) | (twelve ? 32 : 0) | (mono ? 16 : 0) | (x ? 8 : 0) | (y ? 4 : 0) | position)
    }
  }

  struct Bits {
    let data: UnsafeRawBufferPointer
    private var position = 0
    init(data: UnsafeRawBufferPointer) { self.data = data }

    mutating func read(_ count: Int) throws -> Int {
      guard position + count <= data.count * 8 else { throw RecordingError(detail: "AV1 sequence header too short") }
      var value = 0
      for _ in 0..<count {
        value = value << 1 | Int(data[position >> 3] >> (7 - position & 7) & 1)
        position += 1
      }
      return value
    }
    mutating func flag() throws -> Bool { try read(1) == 1 }
    mutating func skipVariable() throws {
      var zeros = 0
      while try !flag() { zeros += 1; if zeros == 32 { return } }
      _ = try read(zeros)
    }

    /// The coding tools between the picture size and the colors.
    mutating func skipTools(reduced: Bool) throws {
      if !reduced, try flag() { _ = try read(4); _ = try read(3) } // frame ids
      _ = try read(3) // superblock, filter intra, intra edge
      if !reduced {
        _ = try read(4) // interintra, masked, warped, dual filter
        if try flag() { _ = try read(2) } // order hint: jnt_comp, ref_frame_mvs
        else { orderHint = false }
        let selected = try flag() ? 2 : try read(1)
        if selected > 0, try !flag() { _ = try read(1) }
        if orderHint { _ = try read(3) }
      }
      _ = try read(3) // superres, cdef, restoration
    }
    private var orderHint = true
  }
}
