// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import QuartzCore

/// A document supplies geometry only. Pointing must never select a table
/// row, change a preference, or send an action to the display owner.
@MainActor protocol ReadyListSurface: NSView {
  func listRow(at point: CGPoint) -> CGRect?
  func listRow(for responder: NSView) -> CGRect?
}

@MainActor protocol ReadyListItem: NSView {
  var isEnabled: Bool { get }
  var isVerticalRow: Bool { get }
}

extension ReadyListItem {
  var isVerticalRow: Bool { true }
}

/// One pair of compositor layers per window, attached to the active scroll
/// document so that scrolling and clipping don't need a separate frame loop.
@MainActor final class ReadyListFocus {
  private let surfaces = NSHashTable<NSView>.weakObjects()
  private weak var document: NSView?
  private var indicator = ReadyListIndicator()
  private var pointerLocation: CGPoint?
  private weak var focusItem: NSView?
  private(set) var row: CGRect?

  /// Keep the last drawn marker on the fading document. Keyboard focus can
  /// already move to the new page without pulling it off the previous one.
  func leaveMarker(in page:NSView) -> ReadyListIndicator? {
    guard let document, document.isDescendant(of:page) else { return nil }
    let old = indicator
    indicator = ReadyListIndicator()
    clear()
    return old
  }

  func attach(_ view: NSView) { surfaces.add(view) }
  func detach(_ view: NSView) {
    surfaces.remove(view)
    if document === view { clear() }
  }

  func clear() {
    indicator.clear()
    document = nil
    focusItem = nil
    pointerLocation = nil
    row = nil
  }

  private func container(_ view: NSView?) -> (any ReadyListSurface)? {
    var next = view
    while let candidate = next {
      if let list = candidate as? any ReadyListSurface { return list }
      next = candidate.superview
    }
    return nil
  }

  func point(_ position: CGPoint, in window: ReadyWindow) {
    guard surfaces.count > 0 else { return }
    pointerLocation = position
    focusItem = nil
    guard let root = window.contentView, (root as? MetalCanvas)?.drawsListFocus != false,
          let list = container(root.hitTest(root.superview?.convert(position,from:nil) ?? position)),
          let target = list.listRow(at:list.convert(position,from:nil)) else { clear(); return }
    show(target,in:list)
  }

  func focus(_ responder: NSResponder?) {
    guard surfaces.count > 0 else { return }
    pointerLocation = nil
    guard let view = responder as? NSView, let list = container(view),
          let target = list.listRow(for:view) else { clear(); return }
    focusItem = view
    show(target,in:list)
  }

  func relayout(_ list: any ReadyListSurface) {
    guard document === list, let window = list.window as? ReadyWindow else { return }
    if let pointerLocation { point(pointerLocation,in:window) }
    else { focus(focusItem) }
  }

  private func show(_ target: CGRect, in list: NSView) {
    guard let window = list.window, !list.isHiddenOrHasHiddenAncestor,
          (window.contentView as? MetalCanvas)?.drawsListFocus != false,
          target.width > 4, target.height > 4 else { clear(); return }
    if !list.wantsLayer { list.wantsLayer = true }
    guard let parent = list.layer else { clear(); return }
    let animate = window.isVisible && !NSWorkspace.shared.accessibilityDisplayShouldReduceMotion
    let onSelection = (list as? ReadyListDocument)?.selectedRow?.frame == target
    indicator.show(list.convertToLayer(target),in:parent,animate:animate,style:onSelection ? .barOnly : .focus)
    document = list
    row = target
  }
}

/// Geometry is in the host layer's coordinates. The system popover uses
/// the same animation without repeatedly redrawing its backing image.
@MainActor final class ReadyListIndicator {
  private let bar = CALayer()
  private let wash = CAGradientLayer()
  private var lastBounds: CGSize = .zero
  private var previousRect: CGRect?
  enum Style { case focus, barOnly, selection }
  private var previousStyle: Style?
  private let duration: CFTimeInterval = 0.13
  private let timing = CAMediaTimingFunction(controlPoints:0.2,0.46,0.26,1)
  private let soft = [36.0,18.0,0.0].map { NSColor(white:1,alpha:$0 / 255).cgColor }
  private let full = Array(repeating:NSColor(white:1,alpha:36.0 / 255).cgColor,count:3)
  init() {
    bar.name = "Ready.list.bar"
    bar.backgroundColor = NSColor.white.cgColor
    bar.cornerRadius = 1.5
    bar.zPosition = 12
    wash.name = "Ready.list.wash"
    wash.anchorPoint = CGPoint(x:0,y:0.5)
    wash.startPoint = CGPoint(x:0,y:0.5)
    wash.endPoint = CGPoint(x:1,y:0.5)
    wash.colors = soft
    wash.locations = [0,0.54,1]
    wash.zPosition = 11
  }

  func clear() {
    guard previousRect != nil else { return }
    for layer in [bar,wash] {
      layer.removeAllAnimations()
      layer.removeFromSuperlayer()
    }
    previousRect = nil
  }

  func show(_ target:CGRect, in parent:CALayer, animate:Bool, style:Style = .focus) {
    let fullRow = style == .selection
    let attached = wash.superlayer === parent
    if attached && previousRect == target && lastBounds == parent.bounds.size && previousStyle == style { return }
    let slide = attached && animate && lastBounds == parent.bounds.size
    let previous = slide ? (bar.presentation() ?? bar).frame : .zero
    let previousWash = slide ? (wash.presentation() ?? wash).frame : .zero
    let inset = min(10, max(5, (target.height * 0.17).rounded()))
    let strip = CGRect(x:target.minX,y:target.minY+inset,
      width:3,height:max(3,target.height-2*inset))
    let glowX = strip.maxX + 4
    let available = max(0,target.maxX-glowX)
    let previewWidth = min(340,available*0.68)
    let glow = CGRect(x:glowX,y:target.minY+2,
      width:fullRow ? available : previewWidth,height:target.height-4)
    CATransaction.begin()
    CATransaction.setDisableActions(true)
    defer { CATransaction.commit() }
    if !attached { parent.addSublayer(wash) }
    if fullRow { bar.removeFromSuperlayer() }
    else if bar.superlayer !== parent { parent.addSublayer(bar) }
    wash.name = fullRow ? "Ready.list.selection" : "Ready.list.wash"
    wash.isHidden = style == .barOnly
    bar.removeAllAnimations()
    wash.removeAllAnimations()
    bar.frame = strip
    wash.frame = glow
    previousStyle = style
    wash.colors = fullRow ? full : soft
    lastBounds = parent.bounds.size
    previousRect = target
    guard animate else { return }
    if slide && !fullRow {
      // Start both layers at the same presented centre. Changing the target
      // mid-flight should never make the gradient jump ahead of the bar.
      animateValue(bar, "position.y", from:previous.midY, to:strip.midY)
      animateValue(wash, "position.y", from:previous.midY, to:strip.midY)
      animateValue(bar, "bounds.size.height", from:previous.height, to:strip.height)
      animateValue(wash, "bounds.size.height", from:previousWash.height, to:glow.height)
    }
    guard style != .barOnly else { return }
    if fullRow {
      let fill = CABasicAnimation(keyPath:"colors")
      fill.fromValue = soft
      fill.toValue = full
      fill.duration = duration
      fill.timingFunction = timing
      wash.add(fill,forKey:"colors")
    }
    let partial = slide ? max(glow.width*0.5,min(previousWash.width,glow.width*0.76)) : glow.width*0.5
    let start = fullRow ? previewWidth : partial
    animateValue(wash, "bounds.size.width", from:start, to:glow.width)
  }

  private func animateValue(_ layer: CALayer, _ key: String, from: CGFloat, to: CGFloat) {
    guard from != to else { return }
    let animation = CABasicAnimation(keyPath:key)
    animation.fromValue = from
    animation.toValue = to
    animation.duration = duration
    animation.timingFunction = timing
    layer.add(animation,forKey:key)
  }
}

/// Explicit children of vertical menus. Headers and other controls are
/// outside the set of candidates, even when they share the document.
@MainActor class ReadyListDocument: NSView, ReadyListSurface {
  private var selection: ReadyListIndicator?
  private(set) weak var selectedRow: NSView?

  /// The confirmed category keeps its completed fill even when the pointer
  /// moves elsewhere. Only the transient focus owns the sliding white bar.
  func markSelection(_ item:NSView?) {
    let changed = selectedRow !== item
    selectedRow = item
    if changed { (window as? ReadyWindow)?.listFocus.relayout(self) }
    guard let item, let window, item.superview === self,
          (window.contentView as? MetalCanvas)?.drawsListFocus != false else {
      selection?.clear()
      return
    }
    if !wantsLayer { wantsLayer = true }
    guard let layer else { return }
    if selection == nil { selection = ReadyListIndicator() }
    selection?.show(convertToLayer(item.frame),in:layer,
      animate:window.isVisible && !NSWorkspace.shared.accessibilityDisplayShouldReduceMotion,style:.selection)
  }

  override var isFlipped: Bool { true }
  override func viewWillMove(toWindow newWindow:NSWindow?) {
    (window as? ReadyWindow)?.listFocus.detach(self)
    super.viewWillMove(toWindow:newWindow)
    (newWindow as? ReadyWindow)?.listFocus.attach(self)
  }
  override func layout() {
    super.layout()
    (window as? ReadyWindow)?.listFocus.relayout(self)
  }
  func listRow(at point: CGPoint) -> CGRect? {
    guard visibleRect.contains(point) else { return nil }
    return subviews.first(where:{ view in
      guard view.frame.insetBy(dx:0,dy:-1.5).contains(point),
            let row = view as? any ReadyListItem else { return false }
      return !row.isHidden && row.isEnabled && row.isVerticalRow
    })?.frame
  }
  func listRow(for responder: NSView) -> CGRect? {
    guard responder.superview === self, let row = responder as? any ReadyListItem,
          !row.isHidden, row.isEnabled, row.isVerticalRow else { return nil }
    return responder.frame
  }
}

/// Only materialize the one visible row rect. Keep native table semantics,
/// including multi-column file tables and nonselectable group headings.
@MainActor final class ReadyListTable: NSTableView, ReadyListSurface {
  override func viewWillMove(toWindow newWindow:NSWindow?) {
    (window as? ReadyWindow)?.listFocus.detach(self)
    super.viewWillMove(toWindow:newWindow)
    (newWindow as? ReadyWindow)?.listFocus.attach(self)
  }
  override func layout() {
    super.layout()
    (window as? ReadyWindow)?.listFocus.relayout(self)
  }
  override func selectRowIndexes(_ indexes: IndexSet, byExtendingSelection extend: Bool) {
    super.selectRowIndexes(indexes, byExtendingSelection:extend)
    if window?.firstResponder === self { (window as? ReadyWindow)?.listFocus.focus(self) }
  }
  override func deselectAll(_ sender: Any?) {
    super.deselectAll(sender)
    if window?.firstResponder === self { (window as? ReadyWindow)?.listFocus.focus(self) }
  }
  func listRow(at point:CGPoint) -> CGRect? {
    guard visibleRect.contains(point) else { return nil }
    return rectForItem(row(at:point))
  }
  func listRow(for responder:NSView) -> CGRect? {
    responder === self ? rectForItem(selectedRow) : nil
  }
  private func rectForItem(_ index:Int) -> CGRect? {
    guard isEnabled, index >= 0, index < numberOfRows,
          delegate?.tableView?(self, shouldSelectRow:index) != false else { return nil }
    return rect(ofRow:index)
  }
}
