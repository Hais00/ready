// SPDX-License-Identifier: GPL-3.0-only
import AppKit

/// Keep navigation available in full screen without reserving any page space.
@MainActor final class WebAppToolbar: NSVisualEffectView {
  static let size = CGSize(width: 12 + WebAppAction.allCases.count * 44, height: 48)
  static let y: CGFloat = 12
  static let revealEdge: CGFloat = 18
  static let hideDelay = 1.4
  private var buttons: [NSButton] = []
  private(set) var exposed = false
  /// The command under the controller.
  var focused: WebAppAction? {
    didSet {
      guard focused != oldValue else { return }
      for (action, button) in zip(WebAppAction.allCases, buttons) {
        button.wantsLayer = true
        button.layer?.cornerRadius = 10
        button.layer?.backgroundColor = NSColor(white: 1, alpha: action == focused ? 0.17 : 0).cgColor
      }
    }
  }
  var onAction: ((WebAppAction) -> Void)?

  override var isFlipped: Bool { true }

  init() {
    super.init(frame: CGRect(origin: .zero, size: Self.size))
    wantsLayer = true
    layer?.cornerRadius = 13
    layer?.masksToBounds = true
    material = .hudWindow
    blendingMode = .withinWindow
    state = .active
    appearance = NSAppearance(named: .darkAqua)
    isHidden = true
    alphaValue = 0
    identifier = NSUserInterfaceItemIdentifier("web.fullscreen.toolbar")
    for (index, action) in WebAppAction.allCases.enumerated() {
      let button = NSButton(frame: CGRect(x: 9 + index * 44, y: 5, width: 38, height: 38))
      button.bezelStyle = .rounded
      button.isBordered = false
      button.imagePosition = .imageOnly
      let icon = NSImage(systemSymbolName: action.symbol, accessibilityDescription: action.label)
      button.image = icon?.withSymbolConfiguration(.init(pointSize: 16, weight: .medium))
      button.target = self
      button.action = #selector(activate(_:))
      button.tag = index
      button.toolTip = action.label
      button.setAccessibilityLabel(action.label)
      button.identifier = NSUserInterfaceItemIdentifier("web.fullscreen." + action.rawValue)
      addSubview(button)
      buttons.append(button)
    }
  }

  required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }

  func update(_ model: WebAppPageModel) {
    for (action, button) in zip(WebAppAction.allCases, buttons) {
      button.isEnabled = model.can(action)
    }
  }

  func expose(_ value: Bool, animated: Bool = true) {
    if exposed == value, animated { return }
    exposed = value
    if value { isHidden = false }
    guard animated && !NSWorkspace.shared.accessibilityDisplayShouldReduceMotion else {
      alphaValue = value ? 1 : 0
      isHidden = !value
      return
    }
    NSAnimationContext.runAnimationGroup({ context in
      context.duration = 0.14
      animator().alphaValue = value ? 1 : 0
    }, completionHandler: { [weak self] in
      MainActor.assumeIsolated {
        if self?.exposed == false { self?.isHidden = true }
      }
    })
  }

  override func hitTest(_ point: NSPoint) -> NSView? {
    guard exposed, let control = super.hitTest(point), control !== self else { return nil }
    return control
  }

  @objc private func activate(_ sender: NSButton) {
    guard exposed, sender.isEnabled, WebAppAction.allCases.indices.contains(sender.tag) else { return }
    onAction?(WebAppAction.allCases[sender.tag])
  }
}
