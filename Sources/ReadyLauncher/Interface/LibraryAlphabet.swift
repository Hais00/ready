// SPDX-License-Identifier: GPL-3.0-only
import CoreGraphics
import Foundation

/// Browse follows the alphabet and shows one row for each initial. The rows
/// are ranges of one catalogue: a place in it means the same everywhere.
struct LibraryAlphabet: Equatable {
  struct Row: Equatable, Encodable {
    let letter: String
    /// The place of its first game in the whole catalogue.
    let first: Int
    let count: Int
    var places: Range<Int> { first..<first + count }
  }

  /// Digits, symbols and pictures share the first row.
  static let symbols = "#"
  /// Titles in Chinese characters have thousands of initials. They share one.
  static let ideographs = "漢"
  /// Always in the bar, whatever the library holds. Other alphabets follow
  /// it with the letters that they need.
  static let latin = [symbols] + (UInt8(ascii: "A")...UInt8(ascii: "Z")).map { String(UnicodeScalar($0)) }

  let rows: [Row]

  /// The items must already be in the order of `sorted`.
  init(_ items: [LibraryHubItem]) {
    var rows = [Row]()
    for (place, item) in items.enumerated() {
      let letter = Self.letter(item.title)
      if let last = rows.last, last.letter == letter {
        rows[rows.count - 1] = Row(letter: letter, first: last.first, count: last.count + 1)
      } else { rows.append(Row(letter: letter, first: place, count: 1)) }
    }
    self.rows = rows
  }

  /// The bar from left to right.
  var letters: [String] { Self.latin + rows.map(\.letter).filter { !Self.latin.contains($0) } }

  func index(at place: Int) -> Int? { rows.firstIndex { $0.places.contains(place) } }

  /// What one step away from `place` can show: the start of the next row, the
  /// start of the previous one for a jump in the bar, and its end.
  func neighbours(of place: Int, length: Int) -> [Range<Int>] {
    guard let index = index(at: place) else { return [] }
    var result = [Range<Int>]()
    if index + 1 < rows.count { result.append(rows[index + 1].places.prefix(length)) }
    if index > 0 {
      let row = rows[index - 1].places, start = row.prefix(length)
      result.append(start)
      result.append(max(start.upperBound, row.upperBound - 3)..<row.upperBound)
    }
    return result.filter { !$0.isEmpty }
  }

  /// The initial of a title without case or accents. An article stays.
  static func letter(_ title: String) -> String {
    guard let first = title.first(where: { !$0.isWhitespace }), first.isLetter else { return symbols }
    if first.isASCII { return first.uppercased() }
    if first.unicodeScalars.first?.properties.isIdeographic == true { return ideographs }
    let plain = String(first).applyingTransform(StringTransform("Latin-ASCII"), reverse: false) ?? String(first)
    if let base = plain.first, base.isASCII { return base.isLetter ? base.uppercased() : symbols }
    // Another alphabet keeps its own letter, also without accents.
    guard let base = String(first).decomposedStringWithCanonicalMapping.unicodeScalars.first else { return symbols }
    return String(Character(base)).uppercased()
  }

  /// The user's language decides the order of equal initials, with numbers by
  /// value. What is installed or running keeps its place.
  static func sorted(_ items: [LibraryHubItem]) -> [LibraryHubItem] {
    let keys = items.map { item -> (rank: Int, letter: String) in
      let letter = letter(item.title)
      return (latin.firstIndex(of: letter) ?? latin.count, letter)
    }
    return items.indices.sorted { a, b in
      if keys[a].rank != keys[b].rank { return keys[a].rank < keys[b].rank }
      if keys[a].letter != keys[b].letter {
        let order = keys[a].letter.localizedStandardCompare(keys[b].letter)
        return order == .orderedSame ? keys[a].letter < keys[b].letter : order == .orderedAscending
      }
      let order = items[a].title.localizedStandardCompare(items[b].title)
      return order == .orderedSame ? items[a].id < items[b].id : order == .orderedAscending
    }.map { items[$0] }
  }
}

/// The bar below the actions of Browse, mirrored in ReadyAlphabetBar.qml. It
/// lies between them and the line of the messages. A narrow window takes the
/// room from the space between the letters first, then from their size.
struct LibraryAlphabetLayout: Equatable {
  let frame: CGRect
  let step: CGFloat
  let fontSize: CGFloat
  private let left: CGFloat

  init(_ page: LibraryGeometry, letters: Int) {
    let wanted = max(12, (18 * page.unit).rounded()), height = max(28, (36 * page.unit).rounded())
    step = min(44 * page.unit, (page.width - 2 * page.margin) / CGFloat(max(1, letters)))
    fontSize = min(wanted, step * 0.78)
    // The first letter, not its target, stands on the margin.
    left = ((step - 0.64 * fontSize) / 2).rounded()
    let middle = min((page.primary.maxY + page.height) / 2, page.height - 36 - height / 2)
    frame = CGRect(x: page.margin - left, y: (middle - height / 2).rounded(), width: step * CGFloat(letters), height: height)
  }

  /// In the bar's own coordinates.
  func target(_ index: Int) -> CGRect {
    CGRect(x: CGFloat(index) * step, y: 0, width: step, height: frame.height)
  }
  func underline(_ index: Int) -> CGRect {
    let width = (fontSize * 0.9).rounded()
    return CGRect(x: (CGFloat(index) + 0.5) * step - width / 2,
                  y: (frame.height / 2).rounded() + (fontSize * 0.63).rounded() + 3, width: width, height: 2.5)
  }
}
