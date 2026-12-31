// SPDX-License-Identifier: GPL-3.0-only
import AppKit

/// Publishes premultiplied BGRA8 regions to the renderer. The regions are in
/// physical output pixels, in the order they should be drawn.
@MainActor
final class PresentLayerPublisher {
  static let layerLimit = 8

  enum PacketError: Error {
    case invalidCanvas
    case invalidLayers
  }

  struct Layer {
    let x: Int32
    let y: Int32
    let width: UInt32
    let height: UInt32
    let pixels: Data
  }

  let file: URL
  private var previous = Data()
  private var serial: UInt32 = 0

  init(file: URL) { self.file = file }

  func invalidate() throws {
    do { try FileManager.default.removeItem(at: file) }
    catch let error as CocoaError where error.code == .fileNoSuchFile {}
    previous.removeAll()
  }

  // Wire format is also defined in Engine/Host/DirectVulkan/ReadyPresentLayers.h.
  @discardableResult
  func publish(_ layers: [Layer], width: Int, height: Int) throws -> Bool {
    guard (1...16384).contains(width), (1...16384).contains(height) else { throw PacketError.invalidCanvas }
    guard layers.count <= Self.layerLimit else { throw PacketError.invalidLayers }
    let limit = 4 * 1024 * 1024
    var pixelBytes = 0
    for layer in layers {
      guard (1...2048).contains(layer.width), (1...2048).contains(layer.height),
        layer.pixels.count == Int(layer.width) * Int(layer.height) * 4,
        layer.pixels.count <= limit - pixelBytes else { throw PacketError.invalidLayers }
      pixelBytes += layer.pixels.count
    }

    var packet = Data(capacity: 24 + layers.count * 16 + pixelBytes)
    func appendWord(_ value: UInt32) {
      withUnsafeBytes(of: value.littleEndian) { packet.append(contentsOf: $0) }
    }
    for value in [UInt32(0x594C5052), 1, UInt32(width), UInt32(height), 0, UInt32(layers.count)] {
      appendWord(value)
    }
    for layer in layers {
      appendWord(UInt32(bitPattern: layer.x))
      appendWord(UInt32(bitPattern: layer.y))
      appendWord(layer.width)
      appendWord(layer.height)
    }
    for layer in layers { packet.append(layer.pixels) }
    guard packet != previous else { return false }
    let next = serial &+ 1
    var output = packet
    withUnsafeBytes(of: next.littleEndian) { output.replaceSubrange(16..<20, with: $0) }
    try output.write(to: file, options: .atomic)
    previous = packet
    serial = next
    return true
  }
}
