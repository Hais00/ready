// SPDX-License-Identifier: GPL-3.0-only
import CoreGraphics
import Foundation
import Metal

/// DIRECTORY PHASE OUTPUT [MOOD]: one picture for the comparison with Vulkan.
/// DIRECTORY sweep: no phase and no mood may leave the background empty.
@main @MainActor struct ReadyColorBackdropProbe {
  static let space = CGColorSpace(name: CGColorSpace.sRGB)!

  static func pixels(_ device: MTLDevice, _ size: CGSize, _ phase: Float, _ mood: [Double], _ directory: String) throws -> Data {
    guard let image = CanvasColorBackdrop.previewImage(device: device, size: size, phase: phase, mood: mood,
            resourceDirectory: URL(fileURLWithPath: directory)) else { throw CocoaError(.fileReadUnknown) }
    let context = CGContext(data: nil, width: Int(size.width), height: Int(size.height), bitsPerComponent: 8,
                            bytesPerRow: Int(size.width) * 4, space: space,
                            bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue)!
    context.draw(image, in: CGRect(origin: .zero, size: size))
    return Data(bytes: context.data!, count: Int(size.width * size.height) * 4)
  }

  static func main() throws {
    let args = CommandLine.arguments
    guard args.count >= 3, let device = MTLCreateSystemDefaultDevice() else { throw CocoaError(.fileReadUnknown) }
    if args[2] == "sweep" { return try sweep(device, args[1]) }
    guard args.count == 4 || args.count == 5, let phase = Float(args[2]) else { throw CocoaError(.fileReadUnknown) }
    let mood = args.count == 5 ? args[4].split(separator: ",").compactMap { Double($0) } : [0, 0, 0, 0]
    try pixels(device, CGSize(width: 960, height: 540), phase, mood, args[1]).write(to: URL(fileURLWithPath: args[3]))
  }

  private static func sweep(_ device: MTLDevice, _ directory: String) throws {
    let size = CGSize(width: 160, height: 90)
    var moods = [[0.0, 0, 0, 0]]
    for index in 0..<16 { moods.append((0..<4).map { index >> $0 & 1 == 0 ? -1 : 1 }) }
    var least = 1.0, dimmest = 1.0, reference = [Double]()
    for mood in moods {
      // One swing of the clock lasts 42 seconds; the later phases prove
      // that hours of drift return to the same range.
      for phase in Array(stride(from: Float(0), to: 42, by: 3)) + [3600, 20_011] {
        let data = try pixels(device, size, phase, mood, directory)
        var lit = 0, sum = 0.0
        for offset in stride(from: 0, to: data.count, by: 4) {
          let light = (0.2126 * Double(data[offset]) + 0.7152 * Double(data[offset + 1]) + 0.0722 * Double(data[offset + 2])) / 255
          sum += light
          if light > 0.08 { lit += 1 }
        }
        let share = Double(lit) / Double(data.count / 4), mean = sum / Double(data.count / 4)
        if mood == moods[0] { reference.append(share) }
        least = min(least, share); dimmest = min(dimmest, mean)
      }
    }
    print(String(format: "sweep: %d pictures, at least %.0f %% lit, mean light at least %.2f", moods.count * reference.count, least * 100, dimmest))
    guard least >= 0.4, dimmest >= 0.15 else { throw CocoaError(.validationNumberTooSmall) }
  }
}
