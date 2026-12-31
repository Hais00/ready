// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import QuartzCore

/// The playback widget in the header: the site's icon, one title centered
/// above its elapsed time, transport controls and an optional source picker.
/// The widget is as wide as the title needs: its right edge and the controls
/// stay in place from one track to the next. Each part is centered on the
/// toolbar's own line; title and time count as one block, as tall as the
/// icon. No background or border. The Qt header (ReadyHeader.qml) uses the
/// same measurements.
struct MediaWidgetLayout: Equatable {
  static let center = HeaderTools.center
  static let iconSide: CGFloat = 22
  static let gap: CGFloat = 10
  /// Same height as the other tools, so hover and focus align.
  static let toolHeight: CGFloat = 38
  static let buttons: [(WebMediaAction, CGFloat)] = [(.previous, 32), (.toggle, 32), (.next, 32)]
  static let pickerWidth: CGFloat = 24
  static let minimumText: CGFloat = 64
  /// With the button of the source picker.
  static let minimumWidth = iconSide + gap + minimumText + 8 + buttons.reduce(0) { $0 + $1.1 } + pickerWidth
  /// The shortest elapsed time line, when there is room: enough to seek.
  static let minimumLine: CGFloat = 120
  /// Longer titles end with an ellipsis. The title of Settings leaves this
  /// much for the widget.
  static let maximumWidth: CGFloat = 420
  static let font = NSFont.systemFont(ofSize: 14, weight: .semibold)
  /// Room for a title. The extra point keeps rounding from cutting it.
  static func width(of title: String) -> CGFloat {
    ceil((title as NSString).size(withAttributes: [.font: font]).width) + 1
  }

  let frame: CGRect
  let icon: CGRect
  let text: CGRect
  let progress: CGRect
  let controls: [WebMediaAction: CGRect]
  let picker: CGRect?

  /// `right` is the widget's right edge, `available` the room between it
  /// and the section tabs, `title` the width of the whole title. Nil when
  /// even the shortest title does not fit.
  init?(right: CGFloat, available: CGFloat, title: CGFloat, picker hasPicker: Bool, progress hasProgress: Bool = true) {
    let controlWidth = Self.buttons.reduce(0) { $0 + $1.1 } + (hasPicker ? Self.pickerWidth : 0)
    let textX = Self.iconSide + Self.gap, rest = textX + 8 + controlWidth
    let most = min(Self.maximumWidth, available) - rest
    guard most >= Self.minimumText else { return nil }
    let textWidth = min(most, max(hasProgress ? Self.minimumLine : Self.minimumText, title))
    let room = rest + textWidth
    let top = Self.center - Self.toolHeight / 2
    frame = CGRect(x: right - room, y: top, width: room, height: Self.toolHeight)
    icon = CGRect(x: frame.minX, y: Self.center - Self.iconSide / 2, width: Self.iconSide, height: Self.iconSide)
    // From the top of the capitals to the bottom of the line: 22 points.
    text = CGRect(x: frame.minX + textX, y: Self.center - (hasProgress ? 14 : 9), width: textWidth, height: 18)
    progress = CGRect(x: text.minX, y: Self.center + 8, width: textWidth, height: hasProgress ? 3 : 0)
    var x = text.maxX + 8
    var controls = [WebMediaAction: CGRect]()
    for (action, side) in Self.buttons {
      controls[action] = CGRect(x: x, y: top, width: side, height: Self.toolHeight)
      x += side
    }
    self.controls = controls
    picker = hasPicker ? CGRect(x: x, y: top, width: Self.pickerWidth, height: Self.toolHeight) : nil
  }

  /// The icon and the title return to the page that is playing.
  var open: CGRect {
    CGRect(x: frame.minX, y: frame.minY, width: text.maxX - frame.minX, height: progress.height > 0 ? 23 : frame.height)
  }
  /// A taller target than the visible line.
  var seek: CGRect { CGRect(x: progress.minX - 2, y: frame.minY + 23, width: progress.width + 4, height: 15) }

  func fraction(at x: CGFloat) -> Double {
    guard progress.width > 0 else { return 0 }
    return Double(min(1, max(0, (x - progress.minX) / progress.width)))
  }

  /// Rows of the source picker, below the widget's right edge.
  static let rowHeight: CGFloat = 44
  static func pickerRows(count: Int, right: CGFloat) -> [CGRect] {
    let width: CGFloat = 288
    return (0..<count).map {
      CGRect(x: right - width + 6, y: 78 + 6 + CGFloat($0) * rowHeight, width: width - 12, height: rowHeight)
    }
  }

  static func pickerPanel(count: Int, right: CGFloat) -> CGRect {
    CGRect(x: right - 288, y: 78, width: 288, height: CGFloat(count) * rowHeight + 12)
  }
}

/// The elapsed time line. A compositor layer moves only the fill, once per
/// visible pixel, so the header raster is never redrawn for progress.
@MainActor final class MediaProgressLayer {
  let layer = CALayer()
  private let fill = CALayer()
  private var timer: Timer?
  private var playback: WebPlayback?
  private var frame: CGRect = .zero
  private var emphasized = false

  init() {
    layer.name = "Ready.mediaProgress"
    layer.zPosition = 101
    layer.backgroundColor = NSColor(white: 1, alpha: 0.22).cgColor
    layer.masksToBounds = true
    fill.backgroundColor = NSColor(white: 1, alpha: 0.92).cgColor
    fill.anchorPoint = .zero
    layer.addSublayer(fill)
    layer.isHidden = true
  }

  func reset() {
    timer?.invalidate()
    timer = nil
    playback = nil
    layer.removeFromSuperlayer()
    layer.isHidden = true
  }

  /// `frame` is in the parent layer's coordinates, already offset for the
  /// header's slide. Hidden while the widget is not drawn.
  func present(_ playback: WebPlayback?, frame: CGRect?, in parent: CALayer, emphasized: Bool, opacity: Float) {
    guard let playback, let frame, playback.duration > 0, opacity > 0 else { reset(); return }
    CATransaction.begin()
    CATransaction.setDisableActions(true)
    if layer.superlayer !== parent { parent.addSublayer(layer) }
    let height = frame.height + (emphasized ? 2 : 0)
    let line = CGRect(x: frame.minX, y: frame.midY - height / 2, width: frame.width, height: height)
    if self.frame != line { layer.frame = line; layer.cornerRadius = height / 2 }
    layer.opacity = opacity
    layer.isHidden = false
    CATransaction.commit()
    let changed = self.playback != playback || self.frame != line || self.emphasized != emphasized
    self.playback = playback
    self.frame = line
    self.emphasized = emphasized
    if changed { update() }
  }

  private func update() {
    timer?.invalidate()
    timer = nil
    guard let playback else { return }
    CATransaction.begin()
    CATransaction.setDisableActions(true)
    let fraction = playback.duration > 0 ? playback.elapsed() / playback.duration : 0
    fill.frame = CGRect(x: 0, y: 0, width: (frame.width * fraction).rounded(), height: frame.height)
    CATransaction.commit()
    guard let interval = playback.tick(width: frame.width), fraction < 1 else { return }
    let next = Timer(timeInterval: interval, repeats: false) { [weak self] _ in
      MainActor.assumeIsolated { self?.update() }
    }
    next.tolerance = interval * 0.2
    RunLoop.main.add(next, forMode: .common)
    timer = next
  }
}
