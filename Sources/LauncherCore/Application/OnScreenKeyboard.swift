// SPDX-License-Identifier: GPL-3.0-only
import CoreGraphics

/// The on-screen keyboard: its keys, where they are, and what the controller
/// does on them. The Mac and the external monitor draw this one description.
///
/// Sizes are Ready points. y grows downwards.
public struct OnScreenKeyboard: Equatable {
  /// What the text field expects.
  public enum Field: String, Codable { case text, url, email, password, number }
  public enum Page: String, Equatable { case letters, symbols, accents, digits }
  public enum Shift: Equatable { case off, once, locked }
  /// What the text field receives.
  public enum Command: Equatable { case insert(String), deleteBackward, left, right, enter, close }

  public struct Key: Equatable {
    public enum Role: Equatable { case type(String), space, delete, enter, shift, page(Page), left, right, close }
    /// The place of the key. It stays the same on every page and with every shift.
    public let id: String
    public let role: Role
    public let frame: CGRect
    let row: Int, rows: Int
    func covers(_ row: Int) -> Bool { (self.row..<self.row + rows).contains(row) }
  }

  public static let key = CGSize(width: 60, height: 50)
  public static let gap: CGFloat = 8, margin: CGFloat = 22

  public let field: Field
  public let language: ReadyLanguage
  public private(set) var page: Page
  public private(set) var shift = Shift.off
  public private(set) var keys: [Key]
  public private(set) var selected: String
  /// The key pressed last, and how many presses there were.
  public private(set) var pressed = "", presses = 0
  /// Where the selection moves up and down: a wide key does not change it.
  private var column: CGFloat = 0, row = 0

  public init(field: Field = .text, language: ReadyLanguage = Localization.current) {
    self.field = field
    self.language = language
    page = field == .number ? .digits : .letters
    keys = Self.keys(page, field: field, language: language)
    selected = ""
    // The middle of the letters, or 5: the shortest way to every other key.
    select(field == .number ? "r1c1" : "r2c4")
  }

  public var size: CGSize {
    CGSize(width: (keys.map(\.frame.maxX).max() ?? 0) + Self.margin, height: (keys.map(\.frame.maxY).max() ?? 0) + Self.margin)
  }
  public var selectedKey: Key? { self[selected] }
  public subscript(id: String) -> Key? { keys.first { $0.id == id } }

  /// The text of a key with the present shift.
  public func text(_ key: Key) -> String? {
    guard case .type(let text) = key.role else { return nil }
    guard shift != .off else { return text }
    // Swift writes "SS": the capital letter exists.
    return text == "ß" ? "ẞ" : text.uppercased()
  }

  // MARK: The controller

  public mutating func move(_ direction: ControllerNavigator.Direction) {
    guard let current = selectedKey else { return }
    switch direction {
    case .left, .right:
      let line = keys.filter { $0.covers(row) }.sorted { $0.frame.minX < $1.frame.minX }
      guard let index = line.firstIndex(of: current) else { return }
      let next = line[(index + (direction == .right ? 1 : line.count - 1)) % line.count]
      selected = next.id
      column = next.frame.midX
    case .up, .down:
      let count = (keys.map { $0.row + $0.rows }.max() ?? 1)
      let target = (direction == .down ? current.row + current.rows : current.row + count - 1) % count
      func distance(_ key: Key) -> CGFloat { max(0, key.frame.minX - column, column - key.frame.maxX) }
      guard let next = keys.filter({ $0.covers(target) }).min(by: { distance($0) < distance($1) }) else { return }
      selected = next.id
      row = target
    }
  }

  public mutating func select(_ id: String) {
    guard let key = self[id] else { return }
    selected = id
    column = key.frame.midX
    if !key.covers(row) { row = key.row }
  }

  /// Returns what the text field receives, or nil when only the keyboard changes.
  public mutating func press(_ id: String) -> Command? {
    guard let key = self[id] else { return nil }
    pressed = id
    presses += 1
    switch key.role {
    case .type:
      let value = text(key) ?? ""
      if shift == .once { shift = .off }
      return .insert(value)
    case .space: return .insert(" ")
    case .delete: return .deleteBackward
    case .enter: return .enter
    case .left: return .left
    case .right: return .right
    case .close: return .close
    case .shift:
      shift = shift == .off ? .once : shift == .once ? .locked : .off
      return nil
    case .page(let next):
      page = page == next ? .letters : next
      keys = Self.keys(page, field: field, language: language)
      return nil
    }
  }

  // MARK: The keys

  private static func keys(_ page: Page, field: Field, language: ReadyLanguage) -> [Key] {
    var result = [Key]()
    func add(_ id: String, _ role: Key.Role, row: Int, column: Int, width: Int = 1, rows: Int = 1) {
      let x = margin + CGFloat(column) * (key.width + gap), y = margin + CGFloat(row) * (key.height + gap)
      result.append(Key(id: id, role: role, frame: CGRect(x: x, y: y,
        width: CGFloat(width) * (key.width + gap) - gap, height: CGFloat(rows) * (key.height + gap) - gap), row: row, rows: rows))
    }
    let lines = characters(page, field: field, language: language)
    for (row, line) in lines.enumerated() {
      for (column, text) in line.enumerated() { add("r\(row)c\(column)", .type(String(text)), row: row, column: column) }
    }
    let side = lines[0].count
    add("delete", .delete, row: 0, column: side, width: 2)
    add("enter", .enter, row: 1, column: side, width: 2, rows: 2)
    guard page != .digits else {
      add("close", .close, row: 3, column: side, width: 2)
      return result
    }
    add("accents", .page(.accents), row: 3, column: side, width: 2)
    add("shift", .shift, row: 4, column: 0, width: 2)
    add("symbols", .page(.symbols), row: 4, column: 2, width: 2)
    add("space", .space, row: 4, column: 4, width: 5)
    add("left", .left, row: 4, column: 9)
    add("right", .right, row: 4, column: 10)
    add("close", .close, row: 4, column: 11, width: 2)
    return result
  }

  /// Four rows of eleven, in the order of that language's own keyboard.
  static func characters(_ page: Page, field: Field, language: ReadyLanguage) -> [String] {
    switch page {
    case .digits: return ["789", "456", "123", "-0."]
    case .symbols: return ["1234567890€", "@#$%&*()_-+", "!?:;\"'/\\|=~", ",.<>[]{}^`£"]
    case .accents: return ["àáâäãåæąçćč", "èéêëęìíîïñń", "òóôöõøœùúûü", "ßśšźżžł¿¡«»"]
    case .letters: break
    }
    var lines: [String]
    switch language {
    case .italian: lines = ["1234567890'", "qwertyuiopè", "asdfghjklòà", "zxcvbnm,.-ù"]
    case .english: lines = ["1234567890-", "qwertyuiop'", "asdfghjkl;:", "zxcvbnm,.?!"]
    case .french: lines = ["1234567890'", "azertyuiopé", "qsdfghjklmè", "wxcvbnçà,.-"]
    case .spanish: lines = ["1234567890'", "qwertyuiop¡", "asdfghjklñ¿", "zxcvbnm,.-?"]
    case .german: lines = ["1234567890ß", "qwertzuiopü", "asdfghjklöä", "yxcvbnm,.-_"]
    }
    // Addresses need these more than anything else.
    if field == .url { lines[3] = String(lines[3].dropLast(4)) + ".-/:" }
    if field == .email { lines[3] = String(lines[3].dropLast(4)) + "@.-_" }
    return lines
  }
}
