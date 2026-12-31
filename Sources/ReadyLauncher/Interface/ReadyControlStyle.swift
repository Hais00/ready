// SPDX-License-Identifier: GPL-3.0-only
import AppKit

/// The look shared by every control outside the Home: translucent surfaces with
/// a thin light border over the backdrop, a white pill for the main or chosen
/// one, words instead of coloured states. Red is left to what destroys
/// something. ReadyProjectedPage.qml draws the same values on the monitor.
enum ReadyControlStyle {
  /// Fields, menus and pickers. An action is a pill, like Gioca in the Home.
  static let radius: CGFloat = 10
  static let panelRadius: CGFloat = 20
  static let menuRadius: CGFloat = 12

  static let text = NSColor(white: 1, alpha: 1)
  /// Second lines and notes: 4.5:1 also over the brightest band of the backdrop.
  static let note = NSColor(white: 1, alpha: 0.84)
  static let disabled = NSColor(white: 1, alpha: 0.5)
  static let dark = NSColor(white: 0.07, alpha: 1)

  static let fill = NSColor(white: 0.36, alpha: 0.4)
  static let raised = NSColor(white: 0.5, alpha: 0.5)
  static let pressed = NSColor(white: 0.5, alpha: 0.66)
  static let border = NSColor(white: 1, alpha: 0.2)
  static let focus = NSColor(white: 1, alpha: 0.95)
  static let pill = NSColor(white: 1, alpha: 0.91)
  static let track = NSColor(white: 1, alpha: 0.22)
  static let line = NSColor(white: 1, alpha: 0.13)

  /// Menus, popups and dialogs above a page, as the panels of the header.
  static let panel = NSColor(white: 0.145, alpha: 0.98)
  static let panelBorder = NSColor(white: 1, alpha: 0.19)
  static let shade = NSColor(white: 0, alpha: 0.6)

  struct Look {
    let fill, text, border: NSColor
    /// Its focus ring stands off a filled pill, or it could not be seen.
    let filled: Bool
  }

  static func look(_ role: ReadyDialogRole, enabled: Bool = true, picked: Bool = false, down: Bool = false) -> Look {
    let look: Look
    switch role {
    case .primary: look = Look(fill: picked || down ? .white : pill, text: dark, border: .clear, filled: true)
    case .destructive where picked || down:
      look = Look(fill: GameLaunchFailure.picked, text: .white, border: .clear, filled: true)
    default: look = Look(fill: down ? pressed : picked ? raised : fill, text: text, border: border, filled: false)
    }
    guard !enabled else { return look }
    func faded(_ color: NSColor) -> NSColor { color.withAlphaComponent(color.alphaComponent * 0.45) }
    return Look(fill: faded(look.fill), text: role == .primary ? look.text.withAlphaComponent(0.7) : disabled,
                border: faded(look.border), filled: look.filled)
  }

  static func surface(_ look: Look, in bounds: CGRect, radius: CGFloat, focused: Bool, context: CGContext) {
    guard bounds.width > 8, bounds.height > 8 else { return }
    func path(_ inset: CGFloat) -> CGPath {
      let rect = bounds.insetBy(dx: inset, dy: inset)
      let corner = max(0, min(radius - inset, rect.height / 2, rect.width / 2))
      return CGPath(roundedRect: rect, cornerWidth: corner, cornerHeight: corner, transform: nil)
    }
    context.setFillColor(look.fill.cgColor)
    context.addPath(path(focused && look.filled ? 3.5 : 0))
    context.fillPath()
    context.setLineWidth(focused ? 2 : 1)
    context.setStrokeColor((focused ? focus : look.border).cgColor)
    context.addPath(path(focused ? 1 : 0.5))
    context.strokePath()
  }

  /// A whole button: the surface and its words on one line.
  static func button(_ title: String, role: ReadyDialogRole, font: NSFont, in bounds: CGRect, radius: CGFloat? = nil,
                     enabled: Bool, hovered: Bool, down: Bool, focused: Bool, context: CGContext) {
    let look = Self.look(role, enabled: enabled, picked: enabled && (hovered || focused), down: enabled && down)
    surface(look, in: bounds, radius: radius ?? bounds.height / 2, focused: focused, context: context)
    let style = NSMutableParagraphStyle()
    style.alignment = .center
    style.lineBreakMode = .byTruncatingTail
    let words = NSAttributedString(string: title, attributes: [.font: font, .foregroundColor: look.text, .paragraphStyle: style])
    let height = ceil(words.size().height), inset = min(10, bounds.width * 0.12)
    words.draw(with: CGRect(x: inset, y: ((bounds.height - height) / 2).rounded(), width: max(0, bounds.width - 2 * inset), height: height),
               options: [.usesLineFragmentOrigin, .truncatesLastVisibleLine])
  }
}

/// Frames in popups are written from the top, as in the pages.
class ReadyFlippedView: NSView {
  override var isFlipped: Bool { true }
}

/// The surface of a popup, as the panels under the header's controls.
final class ReadyPanelView: ReadyFlippedView {
  init(radius: CGFloat = ReadyControlStyle.panelRadius) {
    super.init(frame: .zero)
    wantsLayer = true
    layer?.cornerRadius = radius
    layer?.backgroundColor = ReadyControlStyle.panel.cgColor
    layer?.borderColor = ReadyControlStyle.panelBorder.cgColor
    layer?.borderWidth = 1
    layer?.shadowColor = NSColor.black.cgColor
    layer?.shadowOpacity = 0.5
    layer?.shadowRadius = 22
    layer?.shadowOffset = CGSize(width: 0, height: -4)
  }
  required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }
}
