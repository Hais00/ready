// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import CoreImage
import ReadyHostedView

/// The last frame of a web page, kept in memory while its app is open. Home
/// shows the blurred copy behind the app's tile. The page itself stays
/// detached: nothing renders or captures it while Home is visible.
struct WebBackdrop: @unchecked Sendable {
  /// The whole window at the moment of leaving, for the transition only.
  let sharp: CGImage
  let blurred: CGImage

  static let maximumWidth: CGFloat = 960
  /// Standard deviation in pixels of a 960 pixel wide picture.
  static let sigma = 24.0
  /// Bright pages need the same contrast as dark ones behind white text.
  static let shade = 0.36
  private static let context = CIContext(options: [.cacheIntermediates: false])

  /// `image` covers `frame` in a window of `size`, both with a top-left
  /// origin. The rest is the browser's bar.
  static func make(_ image: CGImage, frame: CGRect, size: CGSize) -> Self? {
    guard size.width > 0, size.height > 0, frame.width > 0, frame.height > 0 else { return nil }
    let scale = max(1, min(CGFloat(image.width) / frame.width, 2))
    guard let whole = draw(image, frame: frame, size: size, scale: min(scale, 2560 / size.width)),
          let small = draw(image, frame: frame, size: size, scale: min(1, maximumWidth / size.width)) else { return nil }
    let input = CIImage(cgImage: small)
    // Extend the borders first, or a dark frame would bleed into the page.
    let soft = input.clampedToExtent()
      .applyingFilter("CIGaussianBlur", parameters: [kCIInputRadiusKey: sigma * Double(small.width) / Double(maximumWidth)])
      .cropped(to: input.extent)
    guard let filtered = context.createCGImage(soft, from: input.extent, format: .BGRA8,
                                               colorSpace: CGColorSpace(name: CGColorSpace.sRGB)!),
          let raster = CanvasRaster(width: small.width, height: small.height) else { return nil }
    let bounds = CGRect(x: 0, y: 0, width: small.width, height: small.height)
    raster.context.draw(filtered, in: bounds)
    raster.context.setFillColor(CGColor(gray: 0, alpha: shade))
    raster.context.fill(bounds)
    return raster.context.makeImage().map { Self(sharp: whole, blurred: $0) }
  }

  private static func draw(_ image: CGImage, frame: CGRect, size: CGSize, scale: CGFloat) -> CGImage? {
    let width = Int((size.width * scale).rounded()), height = Int((size.height * scale).rounded())
    guard let raster = CanvasRaster(width: width, height: height) else { return nil }
    let cg = raster.context
    cg.setFillColor(CGColor(gray: 0.085, alpha: 1))
    cg.fill(CGRect(x: 0, y: 0, width: width, height: height))
    cg.interpolationQuality = .high
    cg.draw(image, in: CGRect(x: frame.minX * scale, y: (size.height - frame.maxY) * scale,
                              width: frame.width * scale, height: frame.height * scale))
    return cg.makeImage()
  }

  /// Copy WebKit's last frame from the external display's shared surface.
  static func copy(_ surface: String, width: Int, height: Int) -> CGImage? {
    guard width > 0, height > 0, let frame = ReadyWebFrameMap(surface, UInt32(width), UInt32(height)) else { return nil }
    let bytes = ReadyWebFrameBytes(UInt32(width), UInt32(height))
    defer { munmap(UnsafeMutableRawPointer(mutating: UnsafeRawPointer(frame)), bytes) }
    let pixels = width * height * 4
    var stream: UInt64 = 0, serial: UInt64 = 0
    guard ReadyWebFrameImage(frame, &stream, &serial) != 1 else { return nil } // only on the card
    // The producer can be halfway through a frame. Retry a few times.
    for _ in 0..<4 {
      let sequence = ReadyWebFrameSequence(frame)
      guard sequence != 0 else { return nil }
      let data = Data(bytes: UnsafeRawPointer(frame) + (bytes - pixels), count: pixels)
      guard sequence & 1 == 0, ReadyWebFrameSequence(frame) == sequence else { usleep(1000); continue }
      return image(data, width: width, height: height)
    }
    return nil
  }

  /// Tight BGRA rows.
  static func image(_ data: Data, width: Int, height: Int) -> CGImage? {
    guard width > 0, height > 0, data.count == width * height * 4 else { return nil }
    let info = CGBitmapInfo.byteOrder32Little.rawValue | CGImageAlphaInfo.noneSkipFirst.rawValue
    return CGDataProvider(data: data as CFData).flatMap {
      CGImage(width: width, height: height, bitsPerComponent: 8, bitsPerPixel: 32, bytesPerRow: width * 4,
              space: CGColorSpace(name: CGColorSpace.sRGB)!, bitmapInfo: CGBitmapInfo(rawValue: info), provider: $0,
              decode: nil, shouldInterpolate: true, intent: .defaultIntent)
    }
  }
}
