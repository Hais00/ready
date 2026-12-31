// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore

final class SocialInputField: MetalTextField {}

// MARK: - Social Button (Metal Layer-Backed PopupButton Subclass)
final class ReadySocialButton: PopupButton {
  override init(title: String, style: PopupButton.Style = .normal, target: AnyObject? = nil, action: Selector? = nil) {
    super.init(title: title, style: style, target: target, action: action)
  }

  required init?(coder: NSCoder) { fatalError("init(coder:) not supported") }
}

// MARK: - Social PopUp (Metal Layer-Backed Dropdown)
final class ReadySocialPopUp: MetalDropdownButton {}

// MARK: - Platform Vector Logos
enum PlatformLogos {
  // Simple Icons 14.15.0, CC0. Source hashes in THIRD_PARTY_NOTICES.md.
  static let steamIcon = NSImage(data:Data(#"""
    <svg width="256" height="256" role="img" viewBox="0 0 24 24" xmlns="http://www.w3.org/2000/svg"><title>Steam</title><path fill="#ffffff" d="M11.979 0C5.678 0 .511 4.86.022 11.037l6.432 2.658c.545-.371 1.203-.59 1.912-.59.063 0 .125.004.188.006l2.861-4.142V8.91c0-2.495 2.028-4.524 4.524-4.524 2.494 0 4.524 2.031 4.524 4.527s-2.03 4.525-4.524 4.525h-.105l-4.076 2.911c0 .052.004.105.004.159 0 1.875-1.515 3.396-3.39 3.396-1.635 0-3.016-1.173-3.331-2.727L.436 15.27C1.862 20.307 6.486 24 11.979 24c6.627 0 11.999-5.373 11.999-12S18.605 0 11.979 0zM7.54 18.21l-1.473-.61c.262.543.714.999 1.314 1.25 1.297.539 2.793-.076 3.332-1.375.263-.63.264-1.319.005-1.949s-.75-1.121-1.377-1.383c-.624-.26-1.29-.249-1.878-.03l1.523.63c.956.4 1.409 1.5 1.009 2.455-.397.957-1.497 1.41-2.454 1.012H7.54zm11.415-9.303c0-1.662-1.353-3.015-3.015-3.015-1.665 0-3.015 1.353-3.015 3.015 0 1.665 1.35 3.015 3.015 3.015 1.663 0 3.015-1.35 3.015-3.015zm-5.273-.005c0-1.252 1.013-2.266 2.265-2.266 1.249 0 2.266 1.014 2.266 2.266 0 1.251-1.017 2.265-2.266 2.265-1.253 0-2.265-1.014-2.265-2.265z"/></svg>
    """#.utf8))
  static let epicIcon = NSImage(data:Data(#"""
    <svg width="256" height="256" role="img" viewBox="0 0 24 24" xmlns="http://www.w3.org/2000/svg"><title>Epic Games</title><path fill="#ffffff" d="M3.537 0C2.165 0 1.66.506 1.66 1.879V18.44a4.262 4.262 0 0 0 .02.433c.031.3.037.59.316.92.027.033.311.245.311.245.153.075.258.13.43.2l8.335 3.491c.433.199.614.276.928.27h.002c.314.006.495-.071.928-.27l8.335-3.492c.172-.07.277-.124.43-.2 0 0 .284-.211.311-.243.28-.33.285-.621.316-.92a4.261 4.261 0 0 0 .02-.434V1.879c0-1.373-.506-1.88-1.878-1.88zm13.366 3.11h.68c1.138 0 1.688.553 1.688 1.696v1.88h-1.374v-1.8c0-.369-.17-.54-.523-.54h-.235c-.367 0-.537.17-.537.539v5.81c0 .369.17.54.537.54h.262c.353 0 .523-.171.523-.54V8.619h1.373v2.143c0 1.144-.562 1.71-1.7 1.71h-.694c-1.138 0-1.7-.566-1.7-1.71V4.82c0-1.144.562-1.709 1.7-1.709zm-12.186.08h3.114v1.274H6.117v2.603h1.648v1.275H6.117v2.774h1.74v1.275h-3.14zm3.816 0h2.198c1.138 0 1.7.564 1.7 1.708v2.445c0 1.144-.562 1.71-1.7 1.71h-.799v3.338h-1.4zm4.53 0h1.4v9.201h-1.4zm-3.13 1.235v3.392h.575c.354 0 .523-.171.523-.54V4.965c0-.368-.17-.54-.523-.54zm-3.74 10.147a1.708 1.708 0 0 1 .591.108 1.745 1.745 0 0 1 .49.299l-.452.546a1.247 1.247 0 0 0 -.308-.195.91.91 0 0 0 -.363-.068.658.658 0 0 0 -.28.06.703.703 0 0 0 -.224.163.783.783 0 0 0 -.151.243.799.799 0 0 0 -.056.299v.008a.852.852 0 0 0 .056.31.7.7 0 0 0 .157.245.736.736 0 0 0 .238.16.774.774 0 0 0 .303.058.79.79 0 0 0 .445-.116v-.339h-.548v-.565H7.37v1.255a2.019 2.019 0 0 1 -.524.307 1.789 1.789 0 0 1 -.683.123 1.642 1.642 0 0 1 -.602-.107 1.46 1.46 0 0 1 -.478-.3 1.371 1.371 0 0 1 -.318-.455 1.438 1.438 0 0 1 -.115-.58v-.008a1.426 1.426 0 0 1 .113-.57 1.449 1.449 0 0 1 .312-.46 1.418 1.418 0 0 1 .474-.309 1.58 1.58 0 0 1 .598-.111 1.708 1.708 0 0 1 .045 0zm11.963.008a2.006 2.006 0 0 1 .612.094 1.61 1.61 0 0 1 .507.277l-.386.546a1.562 1.562 0 0 0 -.39-.205 1.178 1.178 0 0 0 -.388-.07.347.347 0 0 0 -.208.052.154.154 0 0 0 -.07.127v.008a.158.158 0 0 0 .022.084.198.198 0 0 0 .076.066.831.831 0 0 0 .147.06c.062.02.14.04.236.061a3.389 3.389 0 0 1 .43.122 1.292 1.292 0 0 1 .328.17.678.678 0 0 1 .207.24.739.739 0 0 1 .071.337v.008a.865.865 0 0 1 -.081.382.82.82 0 0 1 -.229.285 1.032 1.032 0 0 1 -.353.18 1.606 1.606 0 0 1 -.46.061 2.16 2.16 0 0 1 -.71-.116 1.718 1.718 0 0 1 -.593-.346l.43-.514c.277.223.578.335.9.335a.457.457 0 0 0 .236-.05.157.157 0 0 0 .082-.142v-.008a.15.15 0 0 0 -.02-.077.204.204 0 0 0 -.073-.066.753.753 0 0 0 -.143-.062 2.45 2.45 0 0 0 -.233-.062 5.036 5.036 0 0 1 -.413-.113 1.26 1.26 0 0 1 -.331-.16.72.72 0 0 1 -.222-.243.73.73 0 0 1 -.082-.36v-.008a.863.863 0 0 1 .074-.359.794.794 0 0 1 .214-.283 1.007 1.007 0 0 1 .34-.185 1.423 1.423 0 0 1 .448-.066 2.006 2.006 0 0 1 .025 0zm-9.358.025h.742l1.183 2.81h-.825l-.203-.499H8.623l-.198.498h-.81zm2.197.02h.814l.663 1.08.663-1.08h.814v2.79h-.766v-1.602l-.711 1.091h-.016l-.707-1.083v1.593h-.754zm3.469 0h2.235v.658h-1.473v.422h1.334v.61h-1.334v.442h1.493v.658h-2.255zm-5.3.897l-.315.793h.624zm-1.145 5.19h8.014l-4.09 1.348z"/></svg>
    """#.utf8))
  // Apple's symbol for Microsoft's mark, which macOS licenses only to refer to Xbox.
  static let xboxIcon = NSImage(systemSymbolName:"xbox.logo",accessibilityDescription:"Xbox")?
    .withSymbolConfiguration(.init(pointSize:200,weight:.regular).applying(.init(paletteColors:[.white])))
  static func icon(for store: Store) -> NSImage? {
    switch store {
    case .steam: return steamIcon
    case .xbox: return xboxIcon
    default: return epicIcon
    }
  }
}

// MARK: - Social Avatar View (Metal-styled rounded avatar with presence overlay)
final class ReadySocialAvatarView: NSView {
  var image: NSImage? {
    didSet {
      if image !== oldValue {
        needsDisplay = true
      }
    }
  }

  var initial = "?" {
    didSet {
      if initial != oldValue {
        needsDisplay = true
      }
    }
  }

  var store: Store? {
    didSet {
      if store != oldValue {
        needsDisplay = true
      }
    }
  }

  var statusColor: NSColor? {
    didSet {
      if statusColor != oldValue {
        needsDisplay = true
      }
    }
  }

  override var isFlipped: Bool { true }

  override init(frame: NSRect = .zero) {
    super.init(frame: frame)
    wantsLayer = true
  }

  required init?(coder: NSCoder) { fatalError("init(coder:) not supported") }

  override func draw(_ dirtyRect: NSRect) {
    let avatarRect = NSRect(x: 2, y: 2, width: bounds.width - 4, height: bounds.height - 4)
    let shape = NSBezierPath(ovalIn: avatarRect)
    NSColor(white: 0.16, alpha: 1.0).setFill()
    shape.fill()

    if let image, image.size.width > 0, image.size.height > 0 {
      NSGraphicsContext.saveGraphicsState()
      shape.addClip()
      let scale = max(avatarRect.width / image.size.width, avatarRect.height / image.size.height)
      let size = NSSize(width: image.size.width * scale, height: image.size.height * scale)
      image.draw(
        in: NSRect(
          x: avatarRect.minX + (avatarRect.width - size.width) / 2,
          y: avatarRect.minY + (avatarRect.height - size.height) / 2,
          width: size.width,
          height: size.height
        ),
        from: .zero,
        operation: .sourceOver,
        fraction: 1.0,
        respectFlipped: true,
        hints: [.interpolation: NSImageInterpolation.high]
      )
      NSGraphicsContext.restoreGraphicsState()
    } else {
      let text = NSAttributedString(
        string: initial,
        attributes: [
          .font: NSFont.systemFont(ofSize: 20, weight: .bold),
          .foregroundColor: NSColor(white: 0.85, alpha: 1.0)
        ]
      )
      text.draw(at: NSPoint(
        x: avatarRect.minX + (avatarRect.width - text.size().width) / 2,
        y: avatarRect.minY + (avatarRect.height - text.size().height) / 2
      ))
    }

    NSColor(white: 1.0, alpha: 0.18).setStroke()
    shape.lineWidth = 1.0
    shape.stroke()

    // Bottom-Right Status Dot
    if let statusColor {
      let dotSize: CGFloat = max(10, min(14, bounds.width * 0.26))
      let dotRect = NSRect(x: bounds.width - dotSize - 1, y: bounds.height - dotSize - 1, width: dotSize, height: dotSize)
      let ringPath = NSBezierPath(ovalIn: dotRect)
      NSColor(white: 0.10, alpha: 1.0).setFill()
      ringPath.fill()

      let innerDot = NSBezierPath(ovalIn: dotRect.insetBy(dx: 1.5, dy: 1.5))
      statusColor.setFill()
      innerDot.fill()
    }
  }
}

// MARK: - Social Marquee View (Layer-Backed Smooth Ping-Pong Marquee for Names & Platform Logos)
final class ReadyMarqueeView: NSView {
  private let contentBox = NSView()
  let label = NSTextField(labelWithString: "")
  let iconView = NSImageView()

  private(set) var textWidth: CGFloat = 0
  private(set) var totalContentWidth: CGFloat = 0
  private(set) var overflow: CGFloat = 0
  private(set) var isOverflowing: Bool = false
  private var isMarqueeActive: Bool = false
  private var isAnimating: Bool = false

  var iconSize: CGFloat = 14 {
    didSet { invalidateMeasurement() }
  }

  var iconGap: CGFloat = 10 {
    didSet { invalidateMeasurement() }
  }

  var font: NSFont = .systemFont(ofSize: 15, weight: .bold) {
    didSet {
      label.font = font
      invalidateMeasurement()
    }
  }

  var textColor: NSColor = .white {
    didSet { label.textColor = textColor }
  }

  var stringValue: String {
    get { label.stringValue }
    set { configure(text: newValue, icon: iconView.image, iconToolTip: iconView.toolTip) }
  }

  override var isFlipped: Bool { true }

  override init(frame: NSRect = .zero) {
    super.init(frame: frame)
    wantsLayer = true
    layer?.masksToBounds = true

    contentBox.wantsLayer = true
    addSubview(contentBox)

    label.font = font
    label.textColor = textColor
    label.maximumNumberOfLines = 1
    label.lineBreakMode = .byClipping
    label.isEditable = false
    label.isSelectable = false
    label.drawsBackground = false
    label.isBezeled = false
    contentBox.addSubview(label)

    iconView.wantsLayer = true
    iconView.imageScaling = .scaleProportionallyUpOrDown
    iconView.isHidden = true
    contentBox.addSubview(iconView)
  }

  required init?(coder: NSCoder) { fatalError("init(coder:) not supported") }

  func configure(text: String, icon: NSImage?, iconToolTip: String? = nil) {
    let textChanged = label.stringValue != text
    let iconChanged = iconView.image !== icon
    if textChanged { label.stringValue = text }
    if iconChanged { iconView.image = icon }
    iconView.toolTip = iconToolTip
    iconView.isHidden = (icon == nil)

    if textChanged || iconChanged {
      stopAnimation()
      invalidateMeasurement()
    }
  }

  func invalidateMeasurement() {
    let currentFont = label.font ?? font
    let text = label.stringValue as NSString
    textWidth = ceil(text.size(withAttributes: [.font: currentFont]).width)
    let effIconSize: CGFloat = (iconView.image != nil && !iconView.isHidden) ? iconSize : 0
    let gap: CGFloat = effIconSize > 0 ? iconGap : 0
    totalContentWidth = textWidth + gap + effIconSize
    needsLayout = true
  }

  var isVisibleInWindow: Bool {
    guard window?.isVisible == true, !isHiddenOrHasHiddenAncestor, alphaValue > 0.01 else { return false }
    if let canvas = window?.contentView as? MetalCanvas, canvas.externalLibraryActive { return false }
    let portion = bounds.intersection(visibleRect)
    return !portion.isNull && portion.height > 4
  }

  override func layout() {
    super.layout()
    let h = bounds.height
    let effIconSize: CGFloat = (iconView.image != nil && !iconView.isHidden) ? iconSize : 0
    let gap: CGFloat = effIconSize > 0 ? iconGap : 0

    label.frame = NSRect(x: 0, y: (h - 22) / 2, width: textWidth + 1, height: 22)
    if effIconSize > 0 {
      iconView.frame = NSRect(x: textWidth + gap, y: (h - effIconSize) / 2, width: effIconSize, height: effIconSize)
    } else {
      iconView.frame = .zero
    }

    contentBox.frame = NSRect(x: 0, y: 0, width: totalContentWidth + 8, height: h)

    let containerW = bounds.width
    overflow = totalContentWidth - containerW
    isOverflowing = overflow > 2.0

    updateMask()

    if !isOverflowing {
      stopAnimation()
    } else if isMarqueeActive {
      startAnimationIfNeeded()
    }
  }

  private func updateMask() {
    guard wantsLayer, bounds.width > 20 else { return }
    if isOverflowing {
      let grad = CAGradientLayer()
      grad.frame = bounds
      grad.colors = [
        NSColor.white.cgColor,
        NSColor.white.cgColor,
        NSColor.clear.cgColor
      ]
      let fadeStart = NSNumber(value: Double(max(0.6, (bounds.width - 16) / bounds.width)))
      grad.locations = [0.0, fadeStart, 1.0]
      grad.startPoint = CGPoint(x: 0, y: 0.5)
      grad.endPoint = CGPoint(x: 1.0, y: 0.5)
      layer?.mask = grad
    } else {
      layer?.mask = nil
    }
  }

  func setActive(_ active: Bool) {
    guard isMarqueeActive != active else { return }
    isMarqueeActive = active
    if active {
      if isOverflowing {
        startAnimationIfNeeded()
      }
    } else {
      stopAnimation()
    }
  }

  func updateVisibility() {
    setActive(isVisibleInWindow)
  }

  private func startAnimationIfNeeded() {
    guard isOverflowing, isMarqueeActive, isVisibleInWindow,
          !NSWorkspace.shared.accessibilityDisplayShouldReduceMotion else { return }
    guard !isAnimating else { return }
    isAnimating = true

    let scrollDist = overflow + 12
    let speed: Double = 35.0 // points per second
    let scrollDuration = max(1.2, Double(scrollDist) / speed)
    let pauseDuration: Double = 1.5
    let totalDuration = (pauseDuration + scrollDuration) * 2

    let anim = CAKeyframeAnimation(keyPath: "transform.translation.x")
    anim.values = [0, 0, -scrollDist, -scrollDist, 0]
    anim.keyTimes = [
      0.0,
      pauseDuration / totalDuration,
      (pauseDuration + scrollDuration) / totalDuration,
      (pauseDuration + scrollDuration + pauseDuration) / totalDuration,
      1.0
    ].map { NSNumber(value: $0) }

    anim.timingFunctions = [
      CAMediaTimingFunction(name: .linear),
      CAMediaTimingFunction(name: .easeInEaseOut),
      CAMediaTimingFunction(name: .linear),
      CAMediaTimingFunction(name: .easeInEaseOut)
    ]
    anim.duration = totalDuration
    anim.repeatCount = .greatestFiniteMagnitude
    anim.isRemovedOnCompletion = false

    contentBox.layer?.add(anim, forKey: "marquee")
  }

  func stopAnimation() {
    isAnimating = false
    contentBox.layer?.removeAnimation(forKey: "marquee")
    contentBox.layer?.transform = CATransform3DIdentity
  }

  override func viewDidMoveToWindow() {
    super.viewDidMoveToWindow()
    if window == nil {
      stopAnimation()
    } else if isMarqueeActive && isOverflowing {
      startAnimationIfNeeded()
    }
  }
}

// MARK: - Friends
final class ReadySocialFriendCell: NSTableCellView {
  let avatar = ReadySocialAvatarView()
  let nameMarquee = ReadyMarqueeView()
  let activityLabel = NSTextField(labelWithString: "")
  let unreadBadge = MetalStatusBadge()
  private var isGame: Bool = false

  override var isFlipped: Bool { true }

  override init(frame: NSRect) {
    super.init(frame: frame)
    wantsLayer = true

    nameMarquee.font = .systemFont(ofSize: 15, weight: .semibold)
    nameMarquee.textColor = .white
    nameMarquee.iconSize = 14
    addSubview(nameMarquee)

    activityLabel.font = .systemFont(ofSize: 13, weight: .medium)
    activityLabel.textColor = NSColor(white: 1, alpha: 0.65)
    activityLabel.maximumNumberOfLines = 1
    activityLabel.lineBreakMode = .byTruncatingTail
    activityLabel.isHidden = true
    addSubview(activityLabel)

    unreadBadge.isHidden = true
    addSubview(unreadBadge)

    addSubview(avatar)
    textField = nameMarquee.label
  }

  required init?(coder: NSCoder) { fatalError("init(coder:) not supported") }

  override func prepareForReuse() {
    super.prepareForReuse()
    nameMarquee.setActive(false)
  }

  override func viewDidMoveToWindow() {
    super.viewDidMoveToWindow()
    if window == nil {
      nameMarquee.setActive(false)
    } else {
      nameMarquee.updateVisibility()
    }
  }

  override func layout() {
    super.layout()
    let h = bounds.height
    let avatarSize: CGFloat = 48
    avatar.frame = NSRect(x: 10, y: (h - avatarSize) / 2, width: avatarSize, height: avatarSize)

    let badgeW: CGFloat = unreadBadge.isHidden ? 0 : 34
    let textLeft: CGFloat = 68
    let maxContentW = max(20, bounds.width - textLeft - badgeW - 12)

    if isGame {
      let nameY: CGFloat = (h / 2) - 19
      nameMarquee.frame = NSRect(x: textLeft, y: nameY, width: maxContentW, height: 20)
      activityLabel.frame = NSRect(x: textLeft, y: (h / 2) + 2, width: maxContentW, height: 18)
    } else {
      let nameY: CGFloat = (h - 22) / 2
      nameMarquee.frame = NSRect(x: textLeft, y: nameY, width: maxContentW, height: 22)
    }

    if !unreadBadge.isHidden {
      unreadBadge.frame = NSRect(x: bounds.width - badgeW - 8, y: (h - 20) / 2, width: badgeW, height: 20)
    }

    nameMarquee.updateVisibility()
  }

  func configure(name: String, gameTitle: String?, image: NSImage?, store: Store, presenceColor: NSColor, unreadCount: Int = 0) {
    nameMarquee.configure(
      text: name,
      icon: PlatformLogos.icon(for: store),
      iconToolTip: store == .epic ? "Epic Games" : "Steam"
    )

    if let game = gameTitle, !game.isEmpty {
      isGame = true
      if activityLabel.stringValue != game { activityLabel.stringValue = game }
      activityLabel.isHidden = false
    } else {
      isGame = false
      activityLabel.stringValue = ""
      activityLabel.isHidden = true
    }

    avatar.initial = name.trimmingCharacters(in: .whitespacesAndNewlines).first.map { String($0).uppercased() } ?? "?"
    avatar.image = image
    avatar.store = store
    avatar.statusColor = presenceColor

    if unreadCount > 0 {
      unreadBadge.isHidden = false
      unreadBadge.update(text: unreadCount > 99 ? "99+" : String(unreadCount))
    } else {
      unreadBadge.isHidden = true
    }

    toolTip = isGame ? "\(name)\n\(activityLabel.stringValue)" : name
    setAccessibilityLabel(isGame ? "\(name), \(activityLabel.stringValue)" : name)
    needsLayout = true
  }
}

// MARK: - Social Section Header Row Models
enum SocialSectionType: Equatable {
  case game
  case online
  case away
  case offline
  case unknown
  case blocked
}

enum SocialListRow: Equatable {
  case section(id: String, title: String, count: Int, type: SocialSectionType)
  case friend(SteamFriendState)
}

// MARK: - Social Section Header Cell (Layer-Backed Group Header)
final class ReadySocialSectionCell: NSTableCellView {
  private let heading = NSTextField(labelWithString:"")
  private let total = NSTextField(labelWithString:"")
  override var isFlipped: Bool { true }

  override init(frame:NSRect) {
    super.init(frame:frame)
    heading.font = .systemFont(ofSize:12, weight:.semibold)
    total.font = .monospacedDigitSystemFont(ofSize:12, weight:.medium)
    heading.textColor = NSColor(white:1, alpha:0.72)
    total.textColor = NSColor(white:1, alpha:0.58)
    heading.lineBreakMode = .byTruncatingTail
    total.alignment = .right
    addSubview(heading)
    addSubview(total)
  }
  required init?(coder:NSCoder) { fatalError("init(coder:) is not used") }

  func configure(title: String, count: Int) {
    heading.stringValue = title
    total.stringValue = String(count)
    toolTip = title
    setAccessibilityLabel(title + ", " + String(count))
  }

  override func layout() {
    super.layout()
    let w = max(28, ceil(total.intrinsicContentSize.width))
    heading.frame = CGRect(x:10,y:11,width:max(0,bounds.width-w-24),height:18)
    total.frame = CGRect(x:bounds.width-w-10,y:11,width:w,height:18)
  }
}

// MARK: - Social Online Indicator Accessory (Top-Right Navigation Row)
@MainActor
final class ReadySocialOnlineAccessory: NSView {
  private let presence = MetalDropdownButton()
  private weak var steamModel: ReadySocialCoordinator?
  private weak var epicModel: ReadySocialCoordinator?

  init(steamModel: ReadySocialCoordinator? = nil, epicModel: ReadySocialCoordinator? = nil) {
    self.steamModel = steamModel
    self.epicModel = epicModel
    super.init(frame: NSRect(x: 0, y: 0, width: 146, height: 32))
    wantsLayer = true

    presence.addItems(withTitles: [loc("● Online"), loc("● Assente"), loc("● Occupato"), loc("○ Invisibile")])
    presence.identifier = .init("social.presence")
    presence.target = self
    presence.action = #selector(changePresence)
    addSubview(presence)
    update()
  }

  required init?(coder: NSCoder) { fatalError("init(coder:) not implemented") }
  override var isFlipped: Bool { true }

  override func layout() {
    super.layout()
    presence.frame = bounds
  }

  func setModels(steam: ReadySocialCoordinator?, epic: ReadySocialCoordinator?) {
    self.steamModel = steam
    self.epicModel = epic
    update()
  }

  @objc private func changePresence() {
    let values = ["online", "away", "busy", "invisible"]
    if values.indices.contains(presence.indexOfSelectedItem) {
      let val = values[presence.indexOfSelectedItem]
      steamModel?.setPresence(val)
      if epicModel?.supportsPresenceAndChatControls == true { epicModel?.setPresence(val) }
    }
  }

  func update() {
    let epicPresence = epicModel?.supportsPresenceAndChatControls == true && epicModel?.network.state.online == true
    let activeOnlinePresence = steamModel?.network.state.online == true
      ? (steamModel?.requestedPresence ?? steamModel?.network.state.presence)
      : (epicPresence ? (epicModel?.requestedPresence ?? epicModel?.network.state.presence) : nil)
    let index = activeOnlinePresence.flatMap { value in
      let confirmed = ["snooze": "away", "lookingtotrade": "online", "lookingtoplay": "online"][value] ?? value
      return ["online", "away", "busy", "invisible"].firstIndex(of: confirmed)
    }
    presence.selectedIndex = index ?? -1
    presence.isEnabled = steamModel?.network.state.online == true || epicPresence
    presence.menuCaption = index == nil ? loc("Offline") : nil
    presence.toolTip = epicModel?.network.state.online == true ? loc("La presenza Epic in Ready è di sola lettura dove il servizio la condivide.") : nil
  }
}

// MARK: - Conversation
final class FlippedChatDocumentView: NSView {
  override var isFlipped: Bool { true }
}


final class ReadyChatBubbleView: NSView {
  private(set) var message: ReadyChatMessage?
  private let attachment = NSImageView()
  private let join = PopupButton(title:loc("Accetta invito"),style:.primary)
  private let ignore = PopupButton(title:loc("Ignora"))
  var onInvite: ((ReadyGameInvite,Bool) -> Void)?
  @objc private func inviteAction(_ sender:NSButton) {
    guard !isHidden, let invite = message?.invitation, !invite.expired else { return }
    onInvite?(invite, sender === join)
  }
  private let textLabel = NSTextField(labelWithString: "")
  private let timeLabel = NSTextField(labelWithString: "")
  private var isOutgoing: Bool = false

  override var isFlipped: Bool { true }

  override init(frame: NSRect = .zero) {
    super.init(frame: frame)
    wantsLayer = true

    attachment.imageScaling = .scaleProportionallyUpOrDown
    attachment.identifier = .init("social.chat.image")
    addSubview(attachment)
    for button in [join,ignore] {
      button.target = self
      button.action = #selector(inviteAction(_:))
      button.isHidden = true
      addSubview(button)
    }
    textLabel.isEditable = false
    textLabel.isSelectable = true
    textLabel.backgroundColor = .clear
    textLabel.maximumNumberOfLines = 0
    textLabel.lineBreakMode = .byWordWrapping
    textLabel.font = .systemFont(ofSize: 15, weight: .regular)
    addSubview(textLabel)

    timeLabel.isEditable = false
    timeLabel.isSelectable = false
    timeLabel.backgroundColor = .clear
    timeLabel.font = .systemFont(ofSize: 11, weight: .regular)
    addSubview(timeLabel)
  }

  required init?(coder: NSCoder) { fatalError("init(coder:) not implemented") }

  private static let clock: DateFormatter = {
    let clock = DateFormatter()
    clock.timeStyle = .short
    return clock
  }()

  static func timestamp(_ message: ReadyChatMessage) -> String {
    let time = clock.string(from: Date(timeIntervalSince1970:Double(message.timestamp)))
    guard message.outgoing else { return time }
    let status = ["sending":"⋯","failed":"!","unconfirmed":"?"][message.state] ?? "✓"
    return time + "  " + status
  }

  func configure(with message: ReadyChatMessage, maxWidth: CGFloat, image: NSImage? = nil) -> NSSize {
    self.message = message
    self.isOutgoing = message.outgoing

    let media = image == nil ? nil : ReadyChatImage.parse(message.text)
    attachment.image = image
    attachment.isHidden = image == nil
    attachment.toolTip = media?.url.host
    join.isHidden = message.invitation?.appID == nil || message.invitation?.epicKind != nil
    ignore.isHidden = message.invitation == nil
    let text = media?.caption ?? message.text
    textLabel.stringValue = text
    textLabel.isHidden = text.isEmpty
    textLabel.textColor = isOutgoing ? NSColor(white: 0.98, alpha: 1.0) : NSColor(white: 0.92, alpha: 1.0)

    timeLabel.stringValue = Self.timestamp(message)
    timeLabel.textColor = isOutgoing ? NSColor(white: 0.70, alpha: 0.90) : NSColor(white: 0.55, alpha: 0.85)

    let maxTextW = max(40, maxWidth - 32)
    // Accurate sizing via NSTextField.sizeThatFits to avoid ANY word or character truncation
    let textSize = textLabel.sizeThatFits(NSSize(width: maxTextW, height: 10000))
    let textW = ceil(textSize.width)
    let textH = ceil(textSize.height)

    let timeSize = timeLabel.sizeThatFits(NSSize(width: 200, height: 100))
    let timeW = ceil(timeSize.width)
    let timeH = ceil(timeSize.height)

    if image != nil || message.invitation != nil {
      let inner = max(80, min(maxTextW, image == nil ? 320 : 360))
      let width = inner + 28
      var y:CGFloat = 10
      if let image {
        let scale = min(inner/max(1,image.size.width), 250/max(1,image.size.height))
        let height = max(1, ceil(image.size.height * scale))
        attachment.frame = NSRect(x:14,y:y,width:inner,height:height)
        y += height + 6
      }
      if !text.isEmpty {
        let h = ceil(textLabel.sizeThatFits(NSSize(width:inner,height:10000)).height)+3
        textLabel.frame = NSRect(x:14,y:y,width:inner,height:h)
        y += h + 6
      }
      if message.invitation != nil {
        let stack = !join.isHidden && inner < 240
        let first = stack ? inner : (inner-8)*0.6
        join.frame = NSRect(x:14,y:y,width:first,height:32)
        if stack { y += 38 }
        let offset = stack || join.isHidden ? 0 : first+8
        ignore.frame = NSRect(x:14+offset,y:y,width:inner-offset,height:32)
        y += 38
      }
      timeLabel.frame = NSRect(x:width-timeW-14,y:y,width:timeW+2,height:timeH)
      frame.size = NSSize(width:width,height:y+timeH+8)
      needsDisplay = true
      return frame.size
    }

    let isSingleLine = textH <= 22 && (textW + timeW + 36 <= maxTextW)
    let bubbleW: CGFloat
    let bubbleH: CGFloat
    if isSingleLine {
      bubbleW = max(80, textW + timeW + 36)
      bubbleH = max(38, textH + 16)
      textLabel.frame = NSRect(x: 14, y: (bubbleH - textH) / 2, width: textW + 6, height: textH + 2)
      timeLabel.frame = NSRect(x: bubbleW - timeW - 12, y: (bubbleH - timeH) / 2 + 1, width: timeW + 2, height: timeH)
    } else {
      bubbleW = max(textW + 28, timeW + 36)
      bubbleH = textH + timeH + 20
      textLabel.frame = NSRect(x: 14, y: 10, width: max(textW + 6, bubbleW - 28), height: textH + 2)
      timeLabel.frame = NSRect(x: bubbleW - timeW - 12, y: bubbleH - timeH - 6, width: timeW + 2, height: timeH)
    }

    frame.size = NSSize(width: bubbleW, height: bubbleH)
    needsDisplay = true
    return frame.size
  }

  override func draw(_ dirtyRect:NSRect) {
    let path = NSBezierPath(roundedRect:bounds.insetBy(dx:0.5,dy:0.5),xRadius:15,yRadius:15)
    NSColor(white:isOutgoing ? 1:0,alpha:isOutgoing ? 0.18:0.26).setFill()
    path.fill()
    NSColor(white:1,alpha:isOutgoing ? 0.18:0.12).setStroke()
    path.stroke()
  }
}

// MARK: - Chat history
@MainActor final class ReadyMetalChatView: NSView, DisplaySelectableRows {
  private let scrollView = NSScrollView()
  private let documentView = FlippedChatDocumentView()
  private var bubbleViews = [ReadyChatBubbleView]()

  // Empty state placeholder
  private let emptyCard = FlippedSocialPaneView()
  private let emptyIcon = NSImageView()
  private let emptyTitle = NSTextField(labelWithString: loc("Nessun messaggio"))
  private let emptySubtitle = NSTextField(wrappingLabelWithString: loc("Invia un messaggio per avviare la conversazione."))

  var onInvite: ((ReadyGameInvite,Bool) -> Void)?
  private let images = ChatImageLoader()
  private var media = [String:ReadyChatImage]()
  private var requested = Set<URL>()

  private func imageArrived() {
    listVersion = UUID()
    layoutBubbles()
    onDisplayProjectionChanged?()
  }

  private var currentMessages = [ReadyChatMessage]()
  private var currentFriend: SteamFriendState?
  private var listVersion = UUID()
  private var selectedMessage = -1
  private var scrollOnLayout = false
  private var laidOut: (version:UUID, size:CGSize)?
  var onDisplayProjectionChanged: (() -> Void)?

  override var isFlipped: Bool { true }

  override init(frame: NSRect = .zero) {
    super.init(frame: frame)
    wantsLayer = true

    scrollView.drawsBackground = false
    scrollView.hasVerticalScroller = true
    scrollView.hasHorizontalScroller = false
    scrollView.autohidesScrollers = true
    scrollView.documentView = documentView
    addSubview(scrollView)

    emptyIcon.imageScaling = .scaleProportionallyUpOrDown
    emptyIcon.contentTintColor = .white
    emptyCard.addSubview(emptyIcon)

    emptyTitle.font = .systemFont(ofSize: 22, weight: .semibold)
    emptyTitle.lineBreakMode = .byTruncatingTail
    emptyTitle.textColor = .white
    emptyTitle.alignment = .center
    emptyCard.addSubview(emptyTitle)

    emptySubtitle.font = .systemFont(ofSize: 14, weight: .regular)
    emptySubtitle.textColor = NSColor(white:1, alpha:0.72)
    emptySubtitle.alignment = .center
    emptyCard.addSubview(emptySubtitle)

    addSubview(emptyCard)
  }

  required init?(coder: NSCoder) { fatalError("init(coder:) not implemented") }

  override func layout() {
    super.layout()
    scrollView.frame = bounds
    layoutBubbles()

    let w = max(0, min(510, bounds.width - 18))
    let h = min(148, bounds.height)
    emptyCard.frame = NSRect(x:(bounds.width-w)/2, y:(bounds.height-h)/2, width:w, height:h)
    emptyIcon.frame = CGRect(x:w/2 - 25,y:0,width:50,height:46)
    emptyTitle.frame = CGRect(x:0,y:62,width:w,height:28)
    emptySubtitle.frame = CGRect(x:0,y:98,width:w,height:max(0,h-98))
  }

  private func setEmptySymbol(_ name: String) {
    guard emptyIcon.identifier?.rawValue != name else { return }
    emptyIcon.identifier = .init(name)
    let configuration = NSImage.SymbolConfiguration(pointSize:36, weight:.regular)
      .applying(.init(paletteColors:[.white]))
    emptyIcon.image = NSImage(systemSymbolName:name,accessibilityDescription:nil)?.withSymbolConfiguration(configuration)
  }

  func setMessages(_ messages: [ReadyChatMessage], friend: SteamFriendState?) {
    let peerChanged = currentFriend?.id != friend?.id || currentFriend?.store != friend?.store
    if peerChanged {
      images.reset()
      requested.removeAll()
      images.onChange = { [weak self] in self?.imageArrived() }
    }
    if peerChanged || currentMessages != messages {
      media.removeAll()
      for message in messages.reversed() where message.invitation == nil {
        guard let item = ReadyChatImage.parse(message.text) else { continue }
        media[message.id] = item
        if requested.insert(item.url).inserted { images.request(item.url) }
      }
      listVersion = UUID()
      if peerChanged || selectedMessage == currentMessages.count - 1 || !messages.indices.contains(selectedMessage) {
        selectedMessage = messages.count - 1
      }
    }
    self.currentMessages = messages
    self.currentFriend = friend

    if let friend {
      let dname = friend.displayName.isEmpty ? friend.id : friend.displayName
      emptyTitle.stringValue = loc("Nessun messaggio con %1$@", "\(dname)")
      emptySubtitle.stringValue = loc("Invia un messaggio per avviare la conversazione.")
      setEmptySymbol("bubble.left.and.bubble.right")
    } else {
      emptyTitle.stringValue = loc("Seleziona un amico")
      emptySubtitle.stringValue = loc("Scegli un amico dall’elenco a sinistra per chattare.")
      setEmptySymbol("person.2")
    }

    let hasMessages = friend != nil && !messages.isEmpty
    emptyCard.isHidden = hasMessages
    scrollView.isHidden = !hasMessages
    if peerChanged { scrollOnLayout = true }
    layoutBubbles()
  }

  var displayListContainer: NSView? { scrollView }

  var displayList: (frame: CGRect, version: String, rows: [DisplayListRow], selected: Int, background: NSColor?)? {
    guard let friend = currentFriend, !currentMessages.isEmpty else { return nil }
    let formatter = DateFormatter()
    formatter.timeStyle = .short
    let rows = currentMessages.map { message in
      let sender = message.outgoing ? loc("Tu") : friend.displayName
      let time = formatter.string(from: Date(timeIntervalSince1970: TimeInterval(message.timestamp)))
      let state = ["sending": loc("Invio in corso"), "unconfirmed": loc("Invio non confermato"), "failed": loc("Invio rifiutato")][message.state] ?? ""
      let image = media[message.id].flatMap { images.cached($0.url) }
      let text = image == nil ? message.text : (media[message.id]?.caption ?? "")
      let hint = message.invitation.map { $0.appID == nil ? loc("Ignora") : loc("Accetta invito") }
      return DisplayListRow(title: sender + " · " + time, kind: .message, detail:text, badge:hint ?? state,
                            image:image, outgoing:message.outgoing, timestamp:ReadyChatBubbleView.timestamp(message))
    }
    return (convert(scrollView.bounds, from: scrollView), listVersion.uuidString, rows, selectedMessage, .clear)
  }

  func selectDisplayRow(_ row: Int, version: String, activate: Bool) {
    guard version == listVersion.uuidString, currentMessages.indices.contains(row) else { return }
    selectedMessage = row
    if activate, let invite = currentMessages[row].invitation {
      onInvite?(invite, invite.appID != nil && invite.epicKind == nil)
      return
    }
    if bubbleViews.indices.contains(row) { documentView.scrollToVisible(bubbleViews[row].frame) }
    onDisplayProjectionChanged?()
  }

  private func layoutBubbles() {
    let size = scrollView.contentView.bounds.size
    guard size.width > 0, size.height > 0 else { return }
    guard laidOut?.version != listVersion || laidOut?.size != size else { return }
    laidOut = (listVersion, size)
    guard currentFriend != nil, !currentMessages.isEmpty else {
      for b in bubbleViews { b.isHidden = true }
      return
    }

    let previousOffset = scrollView.contentView.bounds.minY
    let atEnd = scrollOnLayout || documentView.bounds.height - scrollView.contentView.bounds.maxY <= 3
    scrollOnLayout = false
    let viewW = max(140, scrollView.contentView.bounds.width)
    let maxBubbleW = min(max(128, viewW * 0.76), 550)

    // Ensure enough bubble views
    while bubbleViews.count < currentMessages.count {
      let b = ReadyChatBubbleView()
      documentView.addSubview(b)
      bubbleViews.append(b)
    }

    // Configure all active bubbles
    for i in 0..<currentMessages.count {
      let bubble = bubbleViews[i]
      bubble.isHidden = false
      bubble.onInvite = { [weak self] invite, accept in self?.onInvite?(invite,accept) }
      let image = media[currentMessages[i].id].flatMap { images.cached($0.url) }
      _ = bubble.configure(with:currentMessages[i], maxWidth:maxBubbleW, image:image)
    }

    // Hide extra unused bubbles
    if bubbleViews.count > currentMessages.count {
      for i in currentMessages.count..<bubbleViews.count {
        bubbleViews[i].isHidden = true
      }
    }

    // Layout bubbles stacking from bottom ("parte da sotto e non da sopra")
    let spacing: CGFloat = 10
    let topBottomPadding: CGFloat = 16
    let activeBubbles = Array(bubbleViews.prefix(currentMessages.count))
    let totalBubblesH = activeBubbles.map { $0.frame.height }.reduce(0, +) + CGFloat(max(0, activeBubbles.count - 1)) * spacing
    let viewportH = max(100, scrollView.contentView.bounds.height)

    if totalBubblesH + (topBottomPadding * 2) < viewportH {
      // Anchored to bottom: top space pushes first bubble down so the conversation rests right above input!
      documentView.frame = NSRect(x: 0, y: 0, width: viewW, height: viewportH)
      var curY = viewportH - totalBubblesH - topBottomPadding
      for bubble in activeBubbles {
        let x = (bubble.message?.outgoing == true) ? (viewW - bubble.frame.width - 2) : 2
        bubble.frame.origin = NSPoint(x: x, y: curY)
        curY += bubble.frame.height + spacing
      }
    } else {
      // Content exceeds viewport: normal top-to-bottom layout, scrolled to end
      let docH = totalBubblesH + (topBottomPadding * 2)
      documentView.frame = NSRect(x: 0, y: 0, width: viewW, height: docH)
      var curY: CGFloat = topBottomPadding
      for bubble in activeBubbles {
        let x = (bubble.message?.outgoing == true) ? (viewW - bubble.frame.width - 2) : 2
        bubble.frame.origin = NSPoint(x: x, y: curY)
        curY += bubble.frame.height + spacing
      }
      // New arrivals follow the latest message only if the reader was there.
      let targetY = atEnd ? max(0, docH - viewportH) : min(previousOffset, docH - viewportH)
      scrollView.contentView.scroll(to: NSPoint(x: 0, y: targetY))
      scrollView.reflectScrolledClipView(scrollView.contentView)
    }
  }
}
