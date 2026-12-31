// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import QuartzCore

/// A tab has one stable centre for its text, hit area and underline. Reserve
/// the larger of the two text widths so switching weight cannot move its peer.
struct LibraryTabs {
  struct Tab {
    let section: HeaderTab
    let active: NSAttributedString
    let normal: NSAttributedString
    let target: CGRect
    let underline: CGRect

    func label(active selected: Bool) -> NSAttributedString { selected ? active : normal }
    func origin(active selected: Bool) -> CGPoint {
      let size = label(active:selected).size()
      return CGPoint(x:target.midX - size.width / 2, y:target.midY - size.height / 2)
    }
  }

  /// Kept for the tabs when the media widget shares a narrow row.
  static let room: CGFloat = 320

  let width: CGFloat
  let fontSize: CGFloat
  let padding: CGFloat
  let tabs: [Tab]
  init(width: CGFloat, titles: [String] = HeaderTab.allCases.map(\.title)) {
    self.width = width
    let inset = round(width * 0.048)
    let size = round(min(30, max(19, width * 0.02)))
    fontSize = size
    let centerY: CGFloat = width < 590 ? 23 : 40
    func label(_ text: String, selected: Bool) -> NSAttributedString {
      NSAttributedString(string:text, attributes:[
        .font: NSFont.systemFont(ofSize:size, weight:selected ? .semibold : .regular),
        .kern: selected ? 0.0 : 0.45,
        .foregroundColor: NSColor(white:1, alpha:selected ? 1 : 0.76)
      ])
    }
    let names = titles.map { (label($0, selected:true), label($0, selected:false)) }
    let widths = names.map { ceil(max($0.0.size().width, $0.1.size().width)) }
    let gap = max(28, min(48, round(width * 0.031)))
    let padding = min(12, gap / 2 - 2)
    self.padding = padding
    var x = inset
    tabs = HeaderTab.allCases.enumerated().map { index, section in
      let (active, normal) = names[index]
      let area = CGRect(x:x-padding, y:centerY-20, width:widths[index]+2*padding, height:40)
      x += widths[index] + gap
      let lineWidth = ceil(active.size().width)
      let bottom = width < 590 ? 37 : centerY + max(22, (size * 0.63).rounded() + 4)
      let line = CGRect(x:area.midX - lineWidth/2, y:bottom, width:lineWidth, height:2.5)
      return Tab(section:section, active:active, normal:normal, target:area, underline:line)
    }
  }

  func indicator(for section: HeaderTab) -> CGRect {
    tabs.first { $0.section == section }?.underline ?? .zero
  }

  /// Beside the word, where neither its weight nor the count moves anything.
  func badge(count: Int) -> CGRect {
    guard let social = tabs.first(where: { $0.section == .social }) else { return .zero }
    return ReadySocialBadge.frame(count: count, edge: social.target.maxX - padding,
                                  middle: social.target.midY, fontSize: fontSize)
  }

  func draw(current: HeaderTab?, unread: Int, context: CGContext) {
    for tab in tabs {
      let active = tab.section == current
      tab.label(active: active).draw(at: tab.origin(active: active))
    }
    ReadySocialBadge.draw(count: unread, in: badge(count: unread), context: context)
  }

  /// Every control of the header, from left to right.
  static let controls = HeaderTab.allCases.map(\.id)
    + ["media.open", "media.previous", "media.toggle", "media.next", "media.sources"]
    + HeaderTools.Tool.allCases.reversed().map(\.id)

  func containsPointer(_ point: CGPoint?, hits: [CanvasHit]) -> Bool {
    guard let point, point.y >= 0, point.y < 84 else { return false }
    if tabs.reduce(CGRect.null, { $0.union($1.target) }).contains(point) { return true }
    guard let last = hits.first(where: { $0.id == "toolbar.wifi" }),
          let first = hits.first(where: { $0.id == "media.open" }) ??
            hits.filter({ hit in HeaderTools.Tool.allCases.contains { $0.id == hit.id } }).min(by: { $0.rect.minX < $1.rect.minX })
    else { return false }
    return first.rect.union(last.rect).contains(point)
  }

  func indicator(at hit: CanvasHit) -> CGRect? {
    guard Self.controls.contains(hit.id) else { return nil }
    if let tab = tabs.first(where:{ $0.section.id == hit.id }) { return tab.underline }
    let length: CGFloat
    switch hit.id {
    case "media.open": length = max(16, hit.rect.width - 24)
    case "media.previous", "media.next": length = 16
    case "media.toggle": length = 20
    case "media.sources": length = 12
    default: length = HeaderTools.pitch(width: width) < 38 ? 18 : 22
    }
    let y: CGFloat = width < 590 ? 79 : tabs[0].underline.minY
    return CGRect(x:hit.rect.midX - length/2, y:y, width:length, height:2.5)
  }

  /// The arrow of Settings stands in the row of the tabs that it replaces.
  func indicator(back target: CGRect) -> CGRect {
    CGRect(x:target.midX - 11, y:tabs[0].underline.minY, width:23, height:2.5)
  }
}

/// One compositor layer moves independently of the cached labels. Passing
/// through a gap briefly keeps the current destination, so the line doesn't
/// start travelling back to the active section between adjacent controls.
@MainActor final class TabUnderline {
  let layer = CALayer()
  private var viewport: CGSize = .zero
  private var pendingReturn: DispatchWorkItem?
  private var pendingFrame: CGRect?
  var crossingGap: Bool { pendingReturn != nil }

  init() {
    layer.name = "Ready.activeTab"
    layer.backgroundColor = NSColor.white.cgColor
    layer.cornerRadius = 1.25
    layer.zPosition = 102
    layer.isHidden = true
  }

  private func cancelReturn() {
    pendingReturn?.cancel()
    pendingReturn = nil
    pendingFrame = nil
  }

  func reset() {
    cancelReturn()
    layer.removeAllAnimations()
    layer.removeFromSuperlayer()
    layer.isHidden = true
  }

  func present(_ frame: CGRect?, in parent: CALayer, progress: CGFloat = 1, travel: CGFloat = 84,
               animate: Bool, returning: Bool = false) {
    let attached = layer.superlayer === parent
    let canAnimate = animate && attached && parent.bounds.size == viewport && progress == 1 && !layer.isHidden
    let moving = canAnimate && layer.opacity == 1
    if moving && returning && layer.frame != frame {
      if pendingReturn != nil && pendingFrame == frame { return }
      cancelReturn()
      let work = DispatchWorkItem { [weak self, weak parent] in
        guard let self, let parent, self.pendingReturn != nil, self.pendingFrame == frame else { return }
        self.present(frame, in:parent, animate:true)
      }
      pendingFrame = frame
      pendingReturn = work
      DispatchQueue.main.asyncAfter(deadline:.now() + .milliseconds(70), execute:work)
      return
    }
    cancelReturn()
    guard let frame else {
      guard attached else { return }
      if moving {
        // The active section is already distinguished by its font weight.
        // Fade at the last visible position instead of moving back to it.
        let visible = layer.presentation() ?? layer
        let current = visible.frame
        let opacity = visible.opacity
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        layer.removeAllAnimations()
        layer.frame = current
        layer.opacity = 0
        let fade = CABasicAnimation(keyPath:"opacity")
        fade.fromValue = opacity
        fade.toValue = 0
        fade.duration = 0.09
        layer.add(fade,forKey:"opacity")
        CATransaction.commit()
      } else if layer.opacity > 0 || !animate || progress < 1 { reset() }
      return
    }
    if moving && layer.frame == frame { return }
    CATransaction.begin()
    CATransaction.setDisableActions(true)
    defer { CATransaction.commit() }
    // A reversal starts at the displayed position and width, even when the
    // preceding animation has not reached its model-layer destination.
    let visible = layer.presentation() ?? layer
    let current = visible.frame
    let opacity = visible.opacity
    let reappearing = canAnimate && layer.opacity == 0
    layer.removeAllAnimations()
    if !attached { parent.addSublayer(layer) }
    layer.frame = frame.offsetBy(dx:0, dy:-(1-progress)*travel)
    layer.isHidden = progress <= 0
    layer.opacity = Float(progress)
    viewport = parent.bounds.size
    guard moving || reappearing else { return }
    // A wrapped label can shift its underline by half a text line within
    // the same row. The threshold is in logical units on both displays.
    let differentRow = abs(frame.midY - current.midY) > 4 * max(frame.height,current.height)
    if reappearing && !differentRow { return }
    if differentRow && opacity > 0 {
      // Hold the displayed geometry during fade-out. Removing these holds
      // reveals the new model frame only while the line is transparent.
      for (key,value) in [("position",NSValue(point:CGPoint(x:current.midX,y:current.midY))),
                          ("bounds.size",NSValue(size:current.size))] {
        let hold = CABasicAnimation(keyPath:key)
        hold.fromValue = value
        hold.toValue = value
        hold.duration = 0.08
        layer.add(hold,forKey:key)
      }
      let fade = CAKeyframeAnimation(keyPath:"opacity")
      fade.values = [opacity,0,0,1]
      fade.keyTimes = [0,0.45,0.55,1]
      fade.duration = 0.16
      layer.add(fade,forKey:"opacity")
      return
    }
    if reappearing || opacity < 1 {
      let fade = CABasicAnimation(keyPath:"opacity")
      fade.fromValue = reappearing ? 0 : opacity
      fade.toValue = 1
      fade.duration = 0.08
      layer.add(fade,forKey:"opacity")
    }
    guard moving && !differentRow else { return }
    let duration = min(0.255, 0.165 + 0.00012 * abs(frame.midX - current.midX))
    for (property, start, end) in [("position.x",current.midX,frame.midX),
                                   ("bounds.size.width",current.width,frame.width)] where start != end {
      let motion = CABasicAnimation(keyPath:property)
      motion.fromValue = start
      motion.toValue = end
      motion.timingFunction = CAMediaTimingFunction(controlPoints:0.24,0.1,0.24,1)
      motion.duration = duration
      layer.add(motion, forKey:property)
    }
  }
}
