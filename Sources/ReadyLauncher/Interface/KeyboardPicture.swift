// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore

/// What both screens draw of the on-screen keyboard. The Mac draws it with
/// ReadyKeyboardView, the external monitor with ReadyKeyboard.qml from its JSON.
/// Everything is in Ready points. It never contains what was typed.
struct KeyboardPicture: Encodable, Equatable {
  enum Tone: Int, Encodable { case character, function, on, locked }
  struct Key: Encodable, Equatable {
    var id: String
    var x, y, w, h: Double
    var text: String?
    /// An outline in a box of 24 points (KeyboardIcon).
    var icon: String?
    var tone: Tone
    /// The controller's button that does the same.
    var hint, hintIcon: String?
    /// For the screen reader.
    var name: String
  }
  var width, height: Double
  var keys: [Key]
  /// Top and bottom of the text field, in parts of the page's height.
  var field: [Double]?
  /// macOS: Reduce transparency and Reduce motion.
  var solid = false, still = false

  /// The keyboard's place in a page of `size`: at the bottom, or at the top when
  /// it would cover the text field. ReadyKeyboard.qml has the same rule.
  func place(in size: CGSize) -> (frame: CGRect, scale: CGFloat) {
    let scale = max(0.4, min(1.3, (size.width - 32) / width, size.height * 0.46 / height))
    let edge = 24 * min(1, scale), high = height * scale
    let bottom = size.height - edge - high
    var y = bottom
    if let field, field.count == 2 {
      func covered(_ top: CGFloat) -> CGFloat {
        max(0, min(top + high, field[1] * size.height) - max(top, field[0] * size.height))
      }
      if covered(edge) < covered(bottom) { y = edge }
    }
    return (CGRect(x: (size.width - width * scale) / 2, y: y, width: width * scale, height: high), scale)
  }
}

/// The part that changes at every step of the controller.
struct KeyboardFocus: Encodable, Equatable {
  var selected = "", pressed = "", presses = 0
}

extension KeyboardPicture {
  @MainActor init(_ keyboard: OnScreenKeyboard, labels: ControllerLabels?, field: ClosedRange<CGFloat>?) {
    width = keyboard.size.width
    height = keyboard.size.height
    self.field = field.map { [$0.lowerBound, $0.upperBound] }
    solid = NSWorkspace.shared.accessibilityDisplayShouldReduceTransparency
    still = NSWorkspace.shared.accessibilityDisplayShouldReduceMotion
    keys = keyboard.keys.map { key in
      var text: String?, icon: String?, tone = Tone.function, name = ""
      switch key.role {
      case .type:
        text = keyboard.text(key)
        tone = .character
        name = text ?? ""
      case .space: icon = KeyboardIcon.space; tone = .character; name = loc("Spazio")
      case .delete: icon = KeyboardIcon.delete; name = loc("Cancella il carattere")
      case .enter: icon = KeyboardIcon.enter; name = loc("Invio")
      case .left: icon = KeyboardIcon.left; name = loc("Sposta il cursore a sinistra")
      case .right: icon = KeyboardIcon.right; name = loc("Sposta il cursore a destra")
      case .close: icon = KeyboardIcon.close; name = loc("Chiudi la tastiera")
      case .shift:
        icon = keyboard.shift == .locked ? KeyboardIcon.lock : KeyboardIcon.shift
        tone = keyboard.shift == .off ? .function : keyboard.shift == .once ? .on : .locked
        name = loc("Maiuscole")
      case .page(let page):
        let open = keyboard.page == page
        text = open ? "abc" : page == .symbols ? "#+=" : "àéü"
        tone = open ? .on : .function
        name = open ? loc("Lettere") : page == .symbols ? loc("Simboli") : loc("Lettere accentate")
      }
      let hint = labels?.keyboardHint(key.role)
      return Key(id: key.id, x: key.frame.minX, y: key.frame.minY, w: key.frame.width, h: key.frame.height,
                 text: text, icon: icon, tone: tone, hint: hint?.text, hintIcon: hint?.icon, name: name)
    }
  }
}

extension ControllerLabels {
  /// The same button for KEY, as printed on this controller.
  func keyboardHint(_ key: OnScreenKeyboard.Key.Role) -> (text: String?, icon: String?)? {
    let sony = self == .dualSense || self == .dualShock4
    switch key {
    case .delete: return sony ? (nil, KeyboardIcon.square) : (self == .nintendo ? "Y" : "X", nil)
    case .space: return sony ? (nil, KeyboardIcon.triangle) : (self == .nintendo ? "X" : "Y", nil)
    case .close: return sony ? (nil, KeyboardIcon.circle) : (back, nil)
    case .enter: return (nil, KeyboardIcon.menu)
    case .left: return (previousTab, nil)
    case .right: return (nextTab, nil)
    case .shift: return (sony ? "L2" : self == .nintendo ? "ZL" : "LT", nil)
    case .page(.symbols): return (sony ? "R2" : self == .nintendo ? "ZR" : "RT", nil)
    case .type, .page: return nil
    }
  }
}

/// Outlines in a box of 24 points, as SVG paths of absolute M, L, H, V, C and Z.
/// Qt draws the same strings.
enum KeyboardIcon {
  static let delete = "M9 5 H19.5 C20.9 5 22 6.1 22 7.5 V16.5 C22 17.9 20.9 19 19.5 19 H9 L2.5 12 Z M11 9 L17 15 M17 9 L11 15"
  static let enter = "M20 5 V10 C20 12.2 18.2 14 16 14 H4.5 M9.5 9 L4.5 14 L9.5 19"
  static let shift = "M12 4 L20 12.5 H15.5 V19.5 H8.5 V12.5 H4 Z"
  static let lock = "M12 2.5 L20 11 H15.5 V17 H8.5 V11 H4 Z M8.5 21 H15.5"
  static let left = "M14.5 5.5 L8 12 L14.5 18.5"
  static let right = "M9.5 5.5 L16 12 L9.5 18.5"
  static let space = "M4 10 V14.5 H20 V10"
  static let close = "M4.5 3.5 H19.5 C20.9 3.5 22 4.6 22 6 V12.5 C22 13.9 20.9 15 19.5 15 H4.5 C3.1 15 2 13.9 2 12.5 V6 C2 4.6 3.1 3.5 4.5 3.5 Z "
    + "M6 7.5 H6.1 M10 7.5 H10.1 M14 7.5 H14.1 M18 7.5 H18.1 M8 11 H16 M9 18.5 L12 21.5 L15 18.5"
  static let menu = "M4 6.5 H20 M4 12 H20 M4 17.5 H20"
  static let square = "M5 5 H19 V19 H5 Z"
  static let triangle = "M12 4 L21 19.5 H3 Z"
  static let circle = "M20 12 C20 16.4 16.4 20 12 20 C7.6 20 4 16.4 4 12 C4 7.6 7.6 4 12 4 C16.4 4 20 7.6 20 12 Z"

  static func path(_ text: String, scale: CGFloat) -> CGPath {
    let path = CGMutablePath()
    var words = text.split(separator: " ").flatMap { word -> [Substring] in
      guard let first = word.first, first.isLetter, word.count > 1 else { return [word] }
      return [word.prefix(1), word.dropFirst()]
    }[...]
    var command: Character = "M"
    func number() -> CGFloat { CGFloat(words.popFirst().flatMap { Double($0) } ?? 0) * scale }
    func point() -> CGPoint { let x = number(); return CGPoint(x: x, y: number()) }
    while let word = words.first {
      if let letter = word.first, letter.isLetter {
        command = letter
        words.removeFirst()
        if command == "Z" { path.closeSubpath(); continue }
      }
      switch command {
      case "M": path.move(to: point())
      case "L": path.addLine(to: point())
      case "H": path.addLine(to: CGPoint(x: number(), y: path.currentPoint.y))
      case "V": path.addLine(to: CGPoint(x: path.currentPoint.x, y: number()))
      case "C": let a = point(), b = point(); path.addCurve(to: point(), control1: a, control2: b)
      default: return path
      }
    }
    return path
  }
}
