// SPDX-License-Identifier: GPL-3.0-only
import AppKit

/// The picture behind the selected item of Home.
struct LibraryBackdrop {
  enum Content {
    /// `key` names the stored picture. A live web page has none.
    case picture(CGImage, key: String?)
    /// The right picture is on its way.
    case waiting
    case none
  }
  /// How long the picture of the previous item may stay behind a new title
  /// before it gives way to the shader.
  static let patience = 0.3
  static let fade = 0.34

  var id: String?
  var content: Content = .none

  var image: CGImage? { if case .picture(let image, _) = content { image } else { nil } }
  var key: String? { if case .picture(_, let key) = content { key } else { nil } }
  var waiting: Bool { if case .waiting = content { true } else { false } }

  /// The same picture can be decoded again. Only its content counts.
  func shows(_ image: CGImage?, key: String?) -> Bool {
    if let key, let own = self.key { return key == own }
    return self.image === image
  }
}

/// Pictures that dissolve into one another. A new one is laid over those
/// below and takes over when it is opaque, so a quick run of changes neither
/// jumps nor lets the background through.
final class PictureStack: CALayer {
  private(set) var image: CGImage?
  private(set) var key: String?
  /// One opaque picture at least, whatever is still fading in above it.
  private(set) var solid = false
  var onSettled: (() -> Void)?

  override init() {
    super.init()
    name = "Ready.pictures"
    masksToBounds = true
  }
  override init(layer: Any) { super.init(layer: layer) }
  required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }

  func fit(_ frame: CGRect) {
    self.frame = frame
    sublayers?.forEach { $0.frame = bounds }
  }

  func show(_ picture: CGImage, key: String?, fade: Double) {
    image = picture
    self.key = key
    let layer = CALayer()
    layer.contentsGravity = .resizeAspectFill
    layer.masksToBounds = true
    layer.frame = bounds
    layer.contents = picture
    addSublayer(layer)
    guard fade > 0, solid else { settle(layer); return }
    // Four pictures cover each other almost completely.
    if let below = sublayers, below.count > 4 { below[0].removeFromSuperlayer() }
    let appear = CABasicAnimation(keyPath: "opacity")
    appear.fromValue = 0; appear.toValue = 1; appear.duration = fade
    appear.timingFunction = CAMediaTimingFunction(name: .easeInEaseOut)
    CATransaction.begin()
    CATransaction.setCompletionBlock { [weak self, weak layer] in
      DispatchQueue.main.async {
        guard let self, let layer, layer.superlayer === self else { return }
        self.settle(layer)
      }
    }
    layer.add(appear, forKey: "appear")
    CATransaction.commit()
  }

  private func settle(_ layer: CALayer) {
    solid = true
    CATransaction.begin(); CATransaction.setDisableActions(true)
    for below in sublayers ?? [] {
      if below === layer { break }
      below.removeFromSuperlayer()
    }
    CATransaction.commit()
    onSettled?()
  }

  func clear() {
    sublayers?.forEach { $0.removeFromSuperlayer() }
    image = nil; key = nil; solid = false
  }
}
