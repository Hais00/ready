// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import CoreImage
import LauncherCore
import QuartzCore

/// The title and back target sit on the same baseline as Home and Browse.
/// Leave enough space for the actual controls, including the media player.
struct SectionHeaderLayout {
  let back: CGRect
  let title: CGRect
  let controls: CGRect
  let fontSize: CGFloat

  init(width: CGFloat, playback: Bool) {
    let stacked = width < 590
    let inset = round(width * 0.048)
    let center: CGFloat = stacked ? 23 : 40
    let tools = HeaderTools(width: width, playback: playback)
    // The time of a recording can come at any moment.
    let timer = tools.holdsTimer ? RecordingTimerLayout.room : 0, limit: CGFloat
    if stacked { limit = width - inset }
    else if tools.player {
      let right = tools.playerRight - timer
      limit = right - min(MediaWidgetLayout.maximumWidth, right - inset - LibraryTabs.room)
    } else { limit = tools.left - timer }
    back = CGRect(x:inset - 10,y:center - 22,width:44,height:44)
    let left = inset + 45
    title = CGRect(x:left,y:center - 22,width:max(0,min(320,limit - left - 12)),height:44)
    fontSize = min(32,max(24,round(width * 0.024)))
    let x = stacked ? 0 : limit - 4
    controls = CGRect(x:x,y:stacked ? 44 : 0,width:max(0,width-x),height:stacked ? 40 : 63)
  }

  static func drawBack(in bounds:CGRect,context:CGContext) {
    context.setStrokeColor(ReadySettingsDrawing.text)
    context.setLineWidth(2.5)
    context.setLineCap(.round)
    context.setLineJoin(.round)
    let x = bounds.midX, y = bounds.midY
    context.move(to:CGPoint(x:x-1,y:y-10))
    context.addLine(to:CGPoint(x:x-11,y:y))
    context.addLine(to:CGPoint(x:x-1,y:y+10))
    context.move(to:CGPoint(x:x-11,y:y))
    context.addLine(to:CGPoint(x:x+12,y:y))
    context.strokePath()
  }

  func caption() -> NSAttributedString {
    let text = loc("Impostazioni")
    var size = fontSize
    while size > 16 && (text as NSString).size(withAttributes:[.font:NSFont.systemFont(ofSize:size,weight:.semibold)]).width > title.width {
      size -= 1
    }
    let style = NSMutableParagraphStyle()
    style.lineBreakMode = .byTruncatingTail
    return NSAttributedString(string:text,attributes:[
      .font:NSFont.systemFont(ofSize:size,weight:.semibold),
      .foregroundColor:NSColor.white, .paragraphStyle:style])
  }

  func drawCaption() {
    let label = caption()
    let h = ceil(label.size().height)
    label.draw(in:CGRect(x:title.minX,y:title.midY-h/2,width:title.width,height:h+1))
  }
}

struct SettingsTransition {
  static let duration: Double = 0.32
  let from: CGFloat
  let to: CGFloat
  var start: CFTimeInterval?

  func phase(at time:CFTimeInterval) -> CGFloat {
    guard let start else { return from }
    let distance = min(abs(to-from),max(0,time-start)/Self.duration)
    if distance == abs(to-from) { return to }
    return from + (to > from ? distance : -distance)
  }

  static func arrival(_ phase:CGFloat, index:Int) -> CGFloat {
    let delay = 0.30 + 0.012 * CGFloat(min(10,max(0,index)))
    return smooth((phase-delay)/0.56)
  }

  static func smooth(_ value:CGFloat) -> CGFloat {
    let t = min(1,max(0,value))
    return t*t*(3-2*t)
  }

  static func titleOpacity(_ phase:CGFloat) -> CGFloat {
    smooth((phase-0.125)/0.875)
  }

  static func contentOpacity(_ phase:CGFloat) -> CGFloat {
    smooth((phase-0.38)/0.52)
  }

  /// Back and title must sample the same phase, including the last frame.
  @MainActor static func title(_ layer: CALayer, opacity:CGFloat, chrome:CGFloat = 1, travel:CGFloat = 84) {
    layer.opacity = Float(opacity * chrome)
    layer.setAffineTransform(CGAffineTransform(translationX:0,y:-3*(1-opacity)-travel*(1-chrome)))
    // Both a page change and a departing header dissolve into a blur.
    let clarity = opacity * (0.35 + 0.65 * chrome)
    layer.setGaussianBlur(opacity > 0 && clarity < 1 ? 8 * (1-clarity*clarity) : 0)
  }
}

/// A pair of weights is enough for the three library destinations. Changing
/// between menus keeps the same backdrop and can reverse from a partial frame.
struct LibrarySectionBlend: Equatable {
  let settings: CGFloat
  let social: CGFloat
  static let home = Self(settings:0,social:0)
  static let preferences = Self(settings:1,social:0)
  static let friends = Self(settings:0,social:1)

  var depth: CGFloat { min(1,settings + social) }
  var homeContent: CGFloat { 1 - SettingsTransition.smooth((depth - 0.02) / 0.51) }
  var homeOpacity: CGFloat { 1 - SettingsTransition.smooth(depth / 0.74) }

  func distance(to target: Self) -> CGFloat {
    max(abs(depth-target.depth),abs(settings-target.settings),abs(social-target.social))
  }
  func towards(_ target: Self, fraction: CGFloat) -> Self {
    if fraction >= 1 { return target }
    return Self(settings: settings + fraction * (target.settings-settings),
                social: social + fraction * (target.social-social))
  }
}

/// One display clock for the header, backdrop and the two page surfaces.
/// A departing surface stays mounted for drawing only. It never owns input.
@MainActor final class ReadySectionPresentation {
  private struct Page {
    weak var view: NSView?
    let update: (CGFloat) -> Void
    var retiring = false
  }
  private var pages: [LibraryPage:Page] = [:]
  private var source = LibrarySectionBlend.home
  private var destination = LibrarySectionBlend.home
  private(set) var current = LibrarySectionBlend.home
  private var timeline: SettingsTransition?
  var moving: Bool { timeline != nil }
  enum LibraryPage { case settings, social }

  func mount(_ page:LibraryPage, view:NSView, update:@escaping (CGFloat) -> Void) {
    if let old = pages[page]?.view, old !== view { old.removeFromSuperview() }
    pages[page] = Page(view:view,update:update)
    CATransaction.begin()
    CATransaction.setDisableActions(true)
    update(page == .settings ? current.settings : current.social)
    CATransaction.commit()
  }

  func retire(_ view:NSView) -> Bool {
    guard let key = pages.first(where:{ $0.value.view === view })?.key else { return false }
    pages[key]?.retiring = true
    return true
  }

  func reset() {
    timeline = nil
    current = destination
    for (key,page) in pages {
      if page.retiring {
        page.view?.removeFromSuperview()
        pages[key] = nil
      } else {
        page.update(1)
      }
    }
  }

  /// The first frame starts the clock, after the next model is ready.
  func present(_ next:LibrarySectionBlend, at time:CFTimeInterval, animate:Bool) {
    guard next != destination || moving || !pages.isEmpty else { return }
    if !animate {
      destination = next
      current = next
      timeline = nil
    } else if next != destination {
      source = current
      destination = next
      let length = source.distance(to:next)
      timeline = length > 0 ? SettingsTransition(from:0,to:length,start:time) : nil
    }
    if let motion = timeline {
      let phase = motion.phase(at:time)
      current = source.towards(destination,fraction:phase/motion.to)
      if phase == motion.to { timeline = nil }
    }
    CATransaction.begin()
    CATransaction.setDisableActions(true)
    defer { CATransaction.commit() }
    for (key,page) in pages {
      let weight = key == .settings ? current.settings : current.social
      if page.view == nil || (page.retiring && (weight == 0 || !moving)) {
        page.view?.removeFromSuperview()
        pages[key] = nil
      } else {
        page.update(weight)
      }
    }
  }
}

/// Rasterize the tabs and the title of Settings only on layout/selection
/// changes. Home, Browse and Social share the tabs, so only Settings, which
/// replaces them, dissolves one into the other. The display link varies just
/// these layers' opacity and blur, preserving the right-hand controls, the
/// artwork and the cached Metal toolbar texture.
@MainActor final class ReadyHeaderCaptions {
  private struct Key: Equatable {
    let width: CGFloat
    let scale: CGFloat
    let tab: HeaderTab?
    let unread: Int
    let playback: Bool
  }

  private let home = CALayer()
  private let settings = CALayer()
  private var key: Key?

  init() {
    home.name = "Ready.libraryCaptions"
    settings.name = "Ready.settingsCaption"
    for layer in [home,settings] { layer.zPosition = 101 }
  }

  func reset() {
    for layer in [home,settings] {
      layer.removeFromSuperlayer()
      layer.filters = nil
      layer.contents = nil
    }
    key = nil
  }

  func present(in parent: CALayer, canvas: MetalCanvas, levels: LibrarySectionBlend, chrome: CGFloat, travel: CGFloat = 84) {
    CATransaction.begin()
    CATransaction.setDisableActions(true)
    defer { CATransaction.commit() }
    let scale = canvas.pixelScale ?? 1
    let width = canvas.bounds.width
    let playback = canvas.webApps.playback != nil
    // The departing tabs keep their selection below the title of Settings.
    let tab = canvas.headerTab ?? key?.tab ?? HeaderTab(canvas.libraryTab)
    let next = Key(width:width,scale:scale,tab:tab,unread:canvas.socialUnreadCount,playback:playback)
    if next != key || home.superlayer !== parent {
      let layout = SectionHeaderLayout(width:width,playback:playback)
      let tabs = canvas.headerTabs
      let left = max(0, floor((tabs.tabs.first?.target.minX ?? 0) - 6))
      let right = min(width,ceil(max((tabs.tabs.last?.target.maxX ?? 0)+ReadySocialBadge.room,layout.title.maxX)+12))
      let frame = CGRect(x:left,y:0,width:right-left,height:width < 590 ? 46 : 84)
      for layer in [home,settings] {
        if layer.superlayer !== parent { parent.addSublayer(layer) }
        layer.setAffineTransform(.identity)
        layer.frame = canvas.convertToLayer(frame)
        layer.contentsScale = scale
        guard let raster = CanvasRaster(width:Int(ceil(frame.width*scale)),height:Int(ceil(frame.height*scale))) else { continue }
        raster.draw(logicalSize:frame.size,scale:scale) { cg in
          cg.translateBy(x:-left,y:0)
          cg.clear(frame)
          cg.setShadow(offset:CGSize(width:0,height:2),blur:9,color:NSColor(white:0,alpha:0.45).cgColor)
          if layer === settings {
            layout.drawCaption()
          } else {
            tabs.draw(current:tab, unread:canvas.socialUnreadCount, context:cg)
          }
        }
        layer.contents = raster.context.makeImage()
      }
      key = next
    }
    func update(_ layer:CALayer, _ amount:CGFloat) {
      layer.isHidden = amount <= 0 || chrome <= 0
      SettingsTransition.title(layer,opacity:amount,chrome:chrome,travel:travel)
    }
    update(home,SettingsTransition.titleOpacity(1-levels.settings))
    update(settings,SettingsTransition.titleOpacity(levels.settings))
  }
}

/// Crossfade the two clipped viewports in the window compositor. Keep at most
/// one departing document, with the current one above it for all input.
final class SettingsDetailTransition {
  static let duration = 0.21
  private static let animationKey = "Ready.settings.detail"
  private weak var departing: NSScrollView?
  private weak var arriving: NSScrollView?

  /// Give the compositor the first half of a cold transition before AppKit
  /// constructs the new controls. Never fade to an empty panel while waiting.
  @MainActor func prepare(_ viewport:NSScrollView) {
    guard arriving == nil, departing == nil, !viewport.bounds.isEmpty else { return }
    viewport.wantsLayer = true
    guard let layer = viewport.layer else { return }
    departing = viewport
    CATransaction.begin()
    CATransaction.setDisableActions(true)
    animate(layer,from:1,to:0.42)
    CATransaction.commit()
    CATransaction.flush()
  }

  @MainActor func replace(_ previous:NSScrollView, with next:NSScrollView, animated:Bool) {
    // When several requests arrive in a single frame, keep fading the page
    // that was actually visible, not an intermediate one at zero opacity.
    let oldAlpha = previous.layer?.presentation()?.opacity ?? (arriving === previous ? 0 : 1)
    let keepFirst = oldAlpha < 0.5 && departing != nil
    let outgoing = keepFirst ? (departing ?? previous) : previous
    let alpha = keepFirst ? (outgoing.layer?.presentation()?.opacity ?? 1) : oldAlpha
    finish(keeping:outgoing)
    if outgoing !== previous { previous.removeFromSuperview() }
    guard animated, outgoing.frame == next.frame, !next.bounds.isEmpty else {
      outgoing.removeFromSuperview()
      return
    }
    outgoing.wantsLayer = true
    next.wantsLayer = true
    guard let old = outgoing.layer, let new = next.layer else {
      outgoing.removeFromSuperview()
      return
    }
    departing = outgoing
    arriving = next
    CATransaction.begin()
    CATransaction.setDisableActions(true)
    CATransaction.setCompletionBlock { [weak self, weak next] in
      MainActor.assumeIsolated {
        guard let self, let next, self.arriving === next else { return }
        self.finish()
      }
    }
    animate(old, from:CGFloat(alpha), to:0)
    animate(new, from:0, to:1)
    CATransaction.commit()
  }

  @MainActor private func animate(_ layer:CALayer, from:CGFloat, to:CGFloat) {
    let group = CAAnimationGroup()
    group.duration = Self.duration
    let opacity = CABasicAnimation(keyPath:"opacity")
    opacity.fromValue = from
    opacity.toValue = to
    opacity.timingFunction = CAMediaTimingFunction(controlPoints:0.28,0.06,0.22,1)
    var effects: [CAAnimation] = [opacity]
    if let filter = CIFilter(name:"CIGaussianBlur") {
      filter.name = "detailBlur"
      filter.setValue(8 * (1-to), forKey:kCIInputRadiusKey)
      layer.filters = [filter]
      let blur = CABasicAnimation(keyPath:"filters.detailBlur.inputRadius")
      blur.fromValue = 8 * (1-from)
      blur.toValue = 8 * (1-to)
      blur.timingFunction = opacity.timingFunction
      effects.append(blur)
    }
    layer.opacity = Float(to)
    group.animations = effects
    layer.add(group,forKey:Self.animationKey)
  }

  @MainActor func finish(keeping retained:NSScrollView? = nil) {
    let old = departing
    let current = arriving
    departing = nil
    arriving = nil
    CATransaction.begin()
    CATransaction.setDisableActions(true)
    if old !== retained { old?.removeFromSuperview() }
    for case let layer? in [old?.layer,current?.layer] {
      layer.removeAnimation(forKey:Self.animationKey)
      layer.filters = nil
      layer.opacity = 1
    }
    CATransaction.commit()
  }
}
