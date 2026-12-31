// SPDX-License-Identifier: GPL-3.0-only
import CoreImage
import QuartzCore

/// Only the arc moves. Both displays use the same obscured bitmap.
@MainActor final class ReadyQRProgress {
  private let arc = CAShapeLayer()
  private static let context = CIContext(options: [
    .useSoftwareRenderer: true, .cacheIntermediates: false,
    .workingColorSpace: CGColorSpace(name: CGColorSpace.sRGB)!
  ])

  init() {
    arc.fillColor = nil
    arc.strokeColor = CGColor(gray: 1, alpha: 1)
    arc.lineCap = .round
    arc.strokeEnd = 0.7
  }

  /// Average away the module grid before blurring. Even a high-resolution
  /// display gets only a 9-by-9 approximation of the original QR code.
  static func blurred(_ image: CGImage) -> CGImage? {
    let source = CIImage(cgImage: image)
    let scale = CGAffineTransform(scaleX: 9 / source.extent.width, y: 9 / source.extent.height)
    let backdrop = source.composited(over: CIImage(color: .white)).cropped(to: source.extent)
      .transformed(by: scale, highQualityDownsample: true)
      .clampedToExtent()
      .applyingFilter("CIGaussianBlur", parameters: [kCIInputRadiusKey: 0.85])
      .applyingFilter("CIColorControls", parameters: [
        kCIInputSaturationKey: 0, kCIInputContrastKey: 0.42, kCIInputBrightnessKey: -0.17
      ])
      .transformed(by: scale.inverted())
    return context.createCGImage(backdrop, from: source.extent)
  }

  func present(in parent: CALayer, rect: CGRect?, animate: Bool) {
    guard let rect, !rect.isEmpty, !rect.isInfinite else { reset(); return }
    CATransaction.begin()
    CATransaction.setDisableActions(true)
    defer { CATransaction.commit() }
    if arc.superlayer !== parent { parent.addSublayer(arc) }
    arc.contentsScale = parent.contentsScale
    arc.position = CGPoint(x: rect.midX, y: rect.midY)
    let side = min(rect.width, rect.height) * 0.22
    if arc.bounds.width != side {
      arc.bounds = CGRect(x: 0, y: 0, width: side, height: side)
      arc.lineWidth = side / 10
      let path = CGMutablePath()
      path.addArc(center: CGPoint(x: side / 2, y: side / 2), radius: side * 0.45,
                  startAngle: -.pi / 2, endAngle: 1.5 * .pi, clockwise: false)
      arc.path = path
    }
    guard animate else { arc.removeAllAnimations(); return }
    guard arc.animation(forKey: "progress") == nil else { return }

    // The head advances first, then the tail. The 270° stroke advance
    // and 450° rotation complete exactly two turns with no jump on repeat.
    let duration = 1.334
    let ease = CAMediaTimingFunction(controlPoints: 0.4, 0, 0.2, 1)
    func sweep(_ key: String, _ points: [Double]) -> CAKeyframeAnimation {
      let motion = CAKeyframeAnimation(keyPath: key)
      motion.duration = duration
      motion.keyTimes = [0, 0.5, 1]
      motion.values = points
      motion.timingFunctions = [ease, ease]
      return motion
    }
    let rotation = CABasicAnimation(keyPath: "transform.rotation.z")
    rotation.fromValue = 0
    rotation.toValue = 2.5 * Double.pi
    rotation.duration = duration
    rotation.timingFunction = CAMediaTimingFunction(name: .linear)
    let group = CAAnimationGroup()
    group.duration = duration
    group.animations = [rotation, sweep("strokeEnd", [0.05, 0.8, 0.8]), sweep("strokeStart", [0, 0, 0.75])]
    group.repeatCount = .infinity
    arc.add(group, forKey: "progress")
  }

  func reset() {
    arc.removeAllAnimations()
    arc.removeFromSuperlayer()
  }
}
