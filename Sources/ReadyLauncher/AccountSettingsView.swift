// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore

// MARK: - Store Vector Icon Renderer
enum StoreIconRenderer {
  static func icon(for store: Store, size: NSSize = NSSize(width: 44, height: 44)) -> NSImage {
    return NSImage(size: size, flipped: false) { rect in
      let cornerRadius: CGFloat = 10
      let path = NSBezierPath(roundedRect: rect, xRadius: cornerRadius, yRadius: cornerRadius)
      let cx = rect.midX, cy = rect.midY

      switch store {
      case .steam, .epic, .xbox:
        guard let mark = PlatformLogos.icon(for:store) else { return false }
        mark.draw(in:CanvasGeometry.aspectFit(mark.size,in:rect),from:.zero,operation:.sourceOver,
                  fraction:1,respectFlipped:true,hints:nil)

      case .gog:
        let gradient = NSGradient(starting: NSColor(red: 0.24, green: 0.10, blue: 0.40, alpha: 1.0),
                                  ending: NSColor(red: 0.44, green: 0.18, blue: 0.65, alpha: 1.0))
        gradient?.draw(in: path, angle: -45)
        NSColor(white: 1.0, alpha: 0.18).setStroke()
        path.lineWidth = 1.0
        path.stroke()

        let text = "GOG" as NSString
        let font = NSFont.systemFont(ofSize: 11, weight: .heavy)
        let attrs: [NSAttributedString.Key: Any] = [.font: font, .foregroundColor: NSColor.white]
        let strSize = text.size(withAttributes: attrs)
        text.draw(at: NSPoint(x: cx - strSize.width / 2, y: cy - strSize.height / 2), withAttributes: attrs)

      case .amazon:
        let gradient = NSGradient(starting: NSColor(red: 0.10, green: 0.14, blue: 0.20, alpha: 1.0),
                                  ending: NSColor(red: 0.16, green: 0.22, blue: 0.30, alpha: 1.0))
        gradient?.draw(in: path, angle: -45)
        NSColor(white: 1.0, alpha: 0.18).setStroke()
        path.lineWidth = 1.0
        path.stroke()

        let amber = NSColor(red: 1.0, green: 0.60, blue: 0.0, alpha: 1.0)
        amber.setStroke()
        let smile = NSBezierPath()
        smile.move(to: NSPoint(x: cx - 11, y: cy - 3))
        smile.curve(to: NSPoint(x: cx + 11, y: cy - 3),
                    controlPoint1: NSPoint(x: cx - 5, y: cy - 9),
                    controlPoint2: NSPoint(x: cx + 5, y: cy - 9))
        smile.lineWidth = 2.4
        smile.lineCapStyle = .round
        smile.stroke()

        let text = "a" as NSString
        let font = NSFont.systemFont(ofSize: 14, weight: .bold)
        let attrs: [NSAttributedString.Key: Any] = [.font: font, .foregroundColor: NSColor.white]
        let strSize = text.size(withAttributes: attrs)
        text.draw(at: NSPoint(x: cx - strSize.width / 2, y: cy - 1), withAttributes: attrs)

      case .local:
        let gradient = NSGradient(starting: NSColor(red: 0.15, green: 0.15, blue: 0.15, alpha: 1.0),
                                  ending: NSColor(red: 0.25, green: 0.25, blue: 0.25, alpha: 1.0))
        gradient?.draw(in: path, angle: -45)
      }
      return true
    }
  }
}

struct DisplayStoreAccount: Encodable {
  let id: String
  let title: String
  let status: String
  let button: String
  let online: Bool
}

struct DisplayStoreAccountsContent: Encodable {
  let title: String
  let subtitle: String
  struct Engine: Encodable {
    let id: String
    let title: String
    let selected: Bool
    let enabled: Bool
  }
  let stores: [DisplayStoreAccount]
  let steamEngines: [Engine]
  let steamEngineStatus: String
  let epicEngines: [Engine]
  let epicEngineStatus: String
}

// MARK: - Store Account Card View
@MainActor
final class StoreAccountCardView: NSView {
  let store: Store
  var onSelect: (() -> Void)?
  var onAction: (() -> Void)?

  var isSelected: Bool = false {
    didSet { updateAppearance() }
  }

  private let iconView = NSImageView()
  private let titleLabel = NSTextField(labelWithString: "")
  private let accountLabel = NSTextField(labelWithString: "")
  let actionButton = PopupButton(title: loc("Accedi"), style: .normal, target: nil, action: nil)
  private var isHovered: Bool = false
  private var trackingArea: NSTrackingArea?

  init(store: Store) {
    self.store = store
    super.init(frame: .zero)
    wantsLayer = true
    layer?.cornerRadius = 12
    layer?.masksToBounds = true

    iconView.image = StoreIconRenderer.icon(for: store, size: NSSize(width: 44, height: 44))
    iconView.imageScaling = .scaleProportionallyUpOrDown
    addSubview(iconView)

    titleLabel.stringValue = store.title
    titleLabel.font = .systemFont(ofSize: 14, weight: .bold)
    titleLabel.textColor = .white
    titleLabel.lineBreakMode = .byTruncatingTail
    titleLabel.isSelectable = false
    addSubview(titleLabel)

    accountLabel.font = .systemFont(ofSize: 12, weight: .medium)
    accountLabel.textColor = ReadyControlStyle.note
    accountLabel.lineBreakMode = .byTruncatingTail
    accountLabel.isSelectable = false
    addSubview(accountLabel)

    actionButton.target = self
    actionButton.action = #selector(buttonClicked)
    addSubview(actionButton)

    updateAppearance()
  }

  required init?(coder: NSCoder) { fatalError("init(coder:) not implemented") }
  override var isFlipped: Bool { true }

  override func updateTrackingAreas() {
    super.updateTrackingAreas()
    if let trackingArea { removeTrackingArea(trackingArea) }
    let area = NSTrackingArea(rect: bounds, options: [.mouseEnteredAndExited, .activeInActiveApp, .inVisibleRect], owner: self, userInfo: nil)
    addTrackingArea(area)
    self.trackingArea = area
  }

  override func mouseEntered(with event: NSEvent) {
    isHovered = true
    updateAppearance()
  }

  override func mouseExited(with event: NSEvent) {
    isHovered = false
    updateAppearance()
  }

  override func resetCursorRects() {
    super.resetCursorRects()
    addCursorRect(bounds, cursor: .pointingHand)
  }

  override func mouseUp(with event: NSEvent) {
    let loc = convert(event.locationInWindow, from: nil)
    if bounds.contains(loc) && !actionButton.frame.contains(loc) {
      onSelect?()
    }
  }

  @objc private func buttonClicked() {
    onAction?()
  }

  var displayCard: DisplayStoreAccount {
    DisplayStoreAccount(id: store.rawValue, title: titleLabel.stringValue,
      status: accountLabel.stringValue, button: actionButton.title, online: actionButton.title == loc("Gestisci"))
  }

  func update(accountName: String?, isOnline: Bool, isAvailable: Bool) {
    if isAvailable {
      if isOnline {
        let name = (accountName?.isEmpty == false) ? accountName! : loc("Connesso")
        accountLabel.stringValue = "● \(name)"
        actionButton.title = loc("Gestisci")
        actionButton.buttonStyle = .normal
        actionButton.isEnabled = true
      } else {
        accountLabel.stringValue = loc("○ Non connesso")
        actionButton.title = loc("Accedi")
        actionButton.buttonStyle = .primary
        actionButton.isEnabled = true
      }
    } else {
      accountLabel.stringValue = loc("Non abilitato · In arrivo")
      actionButton.title = loc("In arrivo")
      actionButton.buttonStyle = .normal
      actionButton.isEnabled = true
    }
  }

  private func updateAppearance() {
    if isSelected {
      layer?.borderWidth = 2.0
      layer?.borderColor = NSColor(white: 1, alpha: 0.75).cgColor
      layer?.backgroundColor = NSColor(white: 1.0, alpha: 0.09).cgColor
    } else if isHovered {
      layer?.borderWidth = 1.5
      layer?.borderColor = NSColor(white: 1.0, alpha: 0.25).cgColor
      layer?.backgroundColor = NSColor(white: 1.0, alpha: 0.05).cgColor
    } else {
      layer?.borderWidth = 0
      layer?.borderColor = NSColor.clear.cgColor
      layer?.backgroundColor = NSColor.clear.cgColor
    }
  }

  override func layout() {
    super.layout()
    let w = bounds.width, h = bounds.height
    let iconSize: CGFloat = 44
    iconView.frame = NSRect(x: 12, y: max(0, (h - iconSize) / 2), width: iconSize, height: iconSize)

    let btnW: CGFloat = 86
    let btnH: CGFloat = 28
    actionButton.frame = NSRect(x: max(10, w - btnW - 12), y: max(0, (h - btnH) / 2), width: btnW, height: btnH)

    let textX: CGFloat = 66
    let textW = max(0, actionButton.frame.minX - textX - 8)
    titleLabel.frame = NSRect(x: textX, y: 13, width: textW, height: 18)
    accountLabel.frame = NSRect(x: textX, y: 34, width: textW, height: 18)
  }
}

// MARK: - Main Account Settings View (Header + Dedicated Store Cards Only)
@MainActor
final class AccountSettingsView: NSView, ReadyDialogContentSizing {
  nonisolated var maximumViewportHeight: CGFloat { 386 }

  private weak var appDelegate: AppDelegate?
  var onDisplayProjectionChanged: (() -> Void)?
  var settingsFlat = false {
    didSet {
      guard settingsFlat != oldValue else { return }
      headerTitle.isHidden = settingsFlat
      headerSubtitle.isHidden = settingsFlat
      needsLayout = true
    }
  }
  private let headerTitle = NSTextField(labelWithString: loc("Account degli Store"))
  private let headerSubtitle = NSTextField(wrappingLabelWithString: loc("Gestisci gli accessi e la sincronizzazione per ciascuno store. Ready conserva le credenziali solo su questo Mac: Steam ed Epic Games in file privati protetti, Xbox nel Portachiavi."))

  let steamCard = StoreAccountCardView(store: .steam)
  let epicCard = StoreAccountCardView(store: .epic)
  let xboxCard = StoreAccountCardView(store: .xbox)
  let gogCard = StoreAccountCardView(store: .gog)
  let amazonCard = StoreAccountCardView(store: .amazon)

  private var cards: [StoreAccountCardView] { [steamCard, epicCard, xboxCard, gogCard, amazonCard] }

  init(appDelegate: AppDelegate, initialStore: Store? = nil) {
    self.appDelegate = appDelegate
    super.init(frame: NSRect(x: 0, y: 0, width: 700, height: 276))

    headerTitle.font = .systemFont(ofSize: 18, weight: .bold)
    headerTitle.textColor = .white
    headerTitle.isSelectable = false
    addSubview(headerTitle)

    headerSubtitle.font = .systemFont(ofSize: 12, weight: .regular)
    headerSubtitle.textColor = ReadyControlStyle.note
    headerSubtitle.isSelectable = false
    addSubview(headerSubtitle)

    for card in cards {
      addSubview(card)
      let open: () -> Void = { [weak self] in self?.appDelegate?.showStoreAccountPopup(store: card.store) }
      card.onSelect = open
      card.onAction = open
    }

    updateCards()

    if let initialStore {
      setSelectedCard(initialStore)
    }
  }

  required init?(coder: NSCoder) {
    fatalError("init(coder:) is not used")
  }

  override var isFlipped: Bool { true }

  func setSelectedCard(_ store: Store?) {
    for card in cards { card.isSelected = card.store == store }
  }

  func updateCards() {
    guard let app = appDelegate else { return }

    let steamOnline = app.steamNetwork?.state.online == true
    let steamName = app.steamNetwork?.state.displayName.isEmpty == false
      ? app.steamNetwork?.state.displayName
      : (app.steamNetwork?.state.accountName.isEmpty == false ? app.steamNetwork?.state.accountName : nil)
    steamCard.update(accountName: steamName, isOnline: steamOnline, isAvailable: true)

    let epicOnline = app.epicNetwork?.state.online == true
    let epicName = app.epicNetwork?.state.displayName.isEmpty == false
      ? app.epicNetwork?.state.displayName
      : (app.epicNetwork?.state.accountName.isEmpty == false ? app.epicNetwork?.state.accountName : nil)
    epicCard.update(accountName: epicName, isOnline: epicOnline, isAvailable: true)

    let xbox = app.xboxNetwork?.state
    xboxCard.update(accountName: xbox?.accountName, isOnline: xbox?.online == true, isAvailable: true)

    gogCard.update(accountName: nil, isOnline: false, isAvailable: false)
    amazonCard.update(accountName: nil, isOnline: false, isAvailable: false)
    onDisplayProjectionChanged?()
  }

  var displayContent: DisplayStoreAccountsContent {
    return DisplayStoreAccountsContent(title: headerTitle.stringValue, subtitle: headerSubtitle.stringValue,
      stores: cards.map(\.displayCard),
      steamEngines: [], steamEngineStatus: "", epicEngines: [], epicEngineStatus: "")
  }

  override func layout() {
    super.layout()
    let w = bounds.width
    headerTitle.frame = NSRect(x: 0, y: 0, width: w, height: 24)
    let subtitleHeight = max(18, ceil(headerSubtitle.attributedStringValue.boundingRect(
      with: NSSize(width: max(1, w), height: 300), options: [.usesLineFragmentOrigin, .usesFontLeading]
    ).height))
    headerSubtitle.frame = NSRect(x: 0, y: 26, width: w, height: subtitleHeight)

    let gridY: CGFloat = settingsFlat ? 0 : headerSubtitle.frame.maxY + 10
    let cardH: CGFloat = 66
    let gapX: CGFloat = 12
    let gapY: CGFloat = 10
    let columns = w < 540 ? 1 : 2
    let rows = (cards.count + columns - 1) / columns
    let cardW = max(0, (w - CGFloat(columns - 1) * gapX) / CGFloat(columns))
    for (index, card) in cards.enumerated() {
      card.frame = NSRect(x: CGFloat(index % columns) * (cardW + gapX),
                          y: gridY + CGFloat(index / columns) * (cardH + gapY),
                          width: cardW, height: cardH)
    }

    let totalHeight = gridY + cardH * CGFloat(rows) + gapY * CGFloat(rows - 1) + 12
    if abs(totalHeight - frame.height) > 0.5 {
      super.setFrameSize(NSSize(width: w, height: totalHeight))
      NotificationCenter.default.post(name: .readyDialogContentLayoutChanged, object: self)
    }
  }
}
