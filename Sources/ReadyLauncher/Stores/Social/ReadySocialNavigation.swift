// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore

/// Everything of Social is below the header, which stays the one of Home and
/// Browse. The first tab of the page starts under the first of the header.
struct SocialPageGeometry {
  let inset: CGFloat
  /// Top of the row with the sections and the online state.
  let top: CGFloat
  /// From the top of the window to the page's content.
  let header: CGRect
  let body: CGRect
  /// The online state has a line of its own.
  let compact: Bool

  init(_ bounds: CGRect) {
    inset = max(20, (bounds.width * 0.048).rounded())
    compact = bounds.width < 760
    top = max(88, min(127, (bounds.height * 0.14).rounded(.down) - 5))
    let heading = top + (compact ? 101 : 60)
    let bottom = min(40, max(16, (bounds.height * 0.042).rounded()))
    header = CGRect(x:0, y:0, width:bounds.width, height:heading)
    body = CGRect(x:inset, y:heading, width:max(0,bounds.width - 2*inset),
                  height:max(0,bounds.height - heading - bottom))
  }
}

@MainActor final class SocialTabButton: NSButton, DisplayButtonAppearance {
  private(set) var chosen = false
  private var hover = false
  var invoke: (() -> Void)?

  init(_ id: String, _ label: String, active: Bool = false) {
    super.init(frame:.zero)
    identifier = .init("social.nav." + id)
    title = label
    chosen = active
    isBordered = false
    focusRingType = .none
    setButtonType(.momentaryPushIn)
    setAccessibilitySelected(active)
    target = self
    action = #selector(press)
  }
  required init?(coder:NSCoder) { fatalError("init(coder:) is not used") }
  @objc private func press() { if isEnabled { invoke?() } }
  override var acceptsFirstResponder: Bool { isEnabled }
  // Refresh reuses this button outside the underlined tab row.
  private var strip: ReadySocialNavigation? { superview as? ReadySocialNavigation }

  override func becomeFirstResponder() -> Bool {
    guard super.becomeFirstResponder() else { return false }
    if let strip { strip.aim(at:self) } else { needsDisplay = true }
    return true
  }
  override func resignFirstResponder() -> Bool {
    guard super.resignFirstResponder() else { return false }
    if let strip { strip.leave(self) } else { needsDisplay = true }
    return true
  }
  override func resetCursorRects() { super.resetCursorRects(); addCursorRect(bounds,cursor:.pointingHand) }
  override func updateTrackingAreas() {
    trackingAreas.forEach(removeTrackingArea)
    if strip == nil {
      addTrackingArea(NSTrackingArea(rect:bounds, options:[.activeInKeyWindow,.mouseEnteredAndExited,.inVisibleRect],
                                     owner:self,userInfo:nil))
    }
    super.updateTrackingAreas()
  }
  override func mouseEntered(with event:NSEvent) { hover = true; needsDisplay = true }
  override func mouseExited(with event:NSEvent) { hover = false; needsDisplay = true }
  var displayButtonColors: (fill: NSColor, text: NSColor, radius: Double) {
    (.clear, NSColor(white:1,alpha:chosen ? 1 : 0.74), 8)
  }
  override func draw(_ dirtyRect: NSRect) {
    let focused = strip == nil && window?.firstResponder === self
    if strip == nil && (hover || focused) {
      let path = NSBezierPath(roundedRect:bounds.insetBy(dx:0.5,dy:0.5),xRadius:8,yRadius:8)
      NSColor(white:1,alpha:isHighlighted ? 0.2 : 0.1).setFill()
      path.fill()
      if focused { NSColor(white:1,alpha:0.58).setStroke(); path.stroke() }
    }
    let style = NSMutableParagraphStyle()
    style.alignment = .center
    style.lineBreakMode = .byTruncatingTail
    let label = NSAttributedString(string:title, attributes:[
      .font:font ?? NSFont.systemFont(ofSize:16),
      .foregroundColor: hover || focused ? NSColor.white : displayButtonColors.text,
      .paragraphStyle:style
    ])
    label.draw(in:NSRect(x:0,y:floor(bounds.midY-label.size().height/2),width:bounds.width,
                         height:ceil(label.size().height)+1))
  }
}

/// The sections of Social, below the header and outside the scrolling
/// content. Qt receives the same measured buttons and routes their
/// identifiers to their AppKit owners.
@MainActor final class ReadySocialNavigation: NSView {
  let buttons: [SocialTabButton]
  private let accessory: NSView?
  private let indicator = TabUnderline()
  private weak var preview: SocialTabButton?
  private var projected = false
  private var startingFrame: CGRect?
  private let separator = NSView()
  override var acceptsFirstResponder: Bool { true }
  var current: SocialTabButton? { buttons.first(where:\.chosen) }
  override var isFlipped: Bool { true }

  init(tabs:[ReadyPageTab], selected:String?, accessory:NSView?, startingFrame:CGRect? = nil,
       onSelect:@escaping(String)->Void) {
    self.accessory = accessory
    self.startingFrame = startingFrame
    buttons = tabs.map { tab in
      let button = SocialTabButton(tab.id, tab.title, active:tab.id == selected)
      button.invoke = { onSelect(tab.id) }
      return button
    }
    super.init(frame:.zero)
    identifier = .init("ready.social.navigation")
    wantsLayer = true
    buttons.forEach(addSubview)
    if let accessory { addSubview(accessory) }
    separator.wantsLayer = true
    separator.layer?.backgroundColor = NSColor(white:1,alpha:0.14).cgColor
    addSubview(separator)
  }

  required init?(coder:NSCoder) { fatalError("init(coder:) is not used") }

  var indicatorFrame: CGRect? {
    guard indicator.layer.superlayer != nil else { return nil }
    return convertFromLayer((indicator.layer.presentation() ?? indicator.layer).frame)
  }

  override func viewWillMove(toWindow newWindow:NSWindow?) {
    if let old = window as? ReadyWindow, old.socialHeader === self { old.socialHeader = nil }
    super.viewWillMove(toWindow:newWindow)
    (newWindow as? ReadyWindow)?.socialHeader = self
  }

  // Route genuine pointer events even over the conversation. A stationary
  // cursor cannot steal controller focus when a new message changes layout.
  func trackPointer(_ windowPoint:CGPoint) {
    guard !projected, window != nil, !isHiddenOrHasHiddenAncestor else { return }
    let point = convert(windowPoint, from:nil)
    if let next = buttons.first(where:{ $0.frame.contains(point) }) { aim(at:next); return }
    guard preview != nil || indicator.crossingGap else { return }
    preview = nil
    let row = (buttons.first?.frame ?? .null).union(buttons.last?.frame ?? .null)
    updateIndicator(returning:row.contains(point))
  }

  fileprivate func aim(at button:SocialTabButton) {
    guard button !== preview, button.isEnabled, !projected else { return }
    preview = button
    updateIndicator()
  }

  fileprivate func leave(_ button:SocialTabButton) {
    guard preview === button else { return }
    preview = nil
    updateIndicator(returning:true)
  }

  private func updateIndicator(returning:Bool = false) {
    guard !projected, let layer, let tab = preview ?? current, tab.frame.width > 24 else {
      indicator.reset()
      return
    }
    let frame = CGRect(x:tab.frame.minX + 12, y:separator.frame.minY - 1.5,
                       width:tab.frame.width - 24, height:2.5)
    let animate = window?.isVisible == true && !NSWorkspace.shared.accessibilityDisplayShouldReduceMotion
    if let startingFrame {
      self.startingFrame = nil
      if animate { indicator.present(convertToLayer(startingFrame),in:layer,animate:false) }
    }
    indicator.present(convertToLayer(frame),in:layer,animate:animate,returning:returning)
  }

  func arrange(in viewport:CGRect, projected:Bool = false) {
    self.projected = projected
    if projected { preview = nil; startingFrame = nil }
    let geometry = SocialPageGeometry(viewport)
    frame = geometry.header
    let x = geometry.inset
    let usable = max(0, bounds.width - 2*x)
    let compact = geometry.compact
    let accessoryWidth = min(168,max(0,usable * 0.35))
    let baseline = bounds.height - 19
    accessory?.frame = CGRect(x:bounds.width-x-accessoryWidth, y:baseline - (compact ? 82 : 40),
                              width:accessoryWidth, height:36)
    let fontSize: CGFloat = bounds.width < 860 ? 15 : 17
    let font = NSFont.systemFont(ofSize:fontSize,weight:.semibold)
    let widths = buttons.map { ceil(($0.title as NSString).size(withAttributes:[.font:font]).width) + 24 }
    let count = CGFloat(max(1,buttons.count))
    let space = max(0,usable - (compact || accessory == nil ? 0 : accessoryWidth+8))
    let gap = max(4, min(14, (space - widths.reduce(0,+)) / count))
    let available = max(0,space - (count-1)*gap)
    let factor = min(1, available/max(1,widths.reduce(0,+)))
    var left = x - 12
    separator.frame = CGRect(x:x, y:baseline, width:usable,height:1)
    for (i, button) in buttons.enumerated() {
      button.font = .systemFont(ofSize:fontSize, weight:button.chosen ? .semibold : .medium)
      button.frame = CGRect(x:left,y:baseline-41,width:floor(widths[i]*factor),height:38)
      left = button.frame.maxX + gap
    }
    updateIndicator()
  }
}
