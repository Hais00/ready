// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import LauncherCore
import XCTest

final class LocalizationTests: XCTestCase {
  override func tearDown() { Localization.override(.italian) }

  func testSystemLanguagePicksTheFirstOfReadysLanguages() {
    XCTAssertEqual(Localization.systemLanguage(["ja-JP", "de-CH", "en-US"]), .german)
    XCTAssertEqual(Localization.systemLanguage(["it-IT"]), .italian)
    XCTAssertEqual(Localization.systemLanguage(["fr-CA", "it"]), .french)
    XCTAssertEqual(Localization.systemLanguage(["es-419"]), .spanish)
    XCTAssertEqual(Localization.systemLanguage(["ja-JP", "zh-Hans"]), .english)
  }

  func testValuesTakeTheirPositions() {
    Localization.override(.italian)
    XCTAssertEqual(loc("Sessione %1$@ · %2$@ su %1$@", "A", "B"), "Sessione A · B su A")
    XCTAssertEqual(loc("Testo senza traduzione"), "Testo senza traduzione")
  }

  /// Every translation keeps the source's values: a lost %2$@ would drop a number from the screen.
  func testEveryTranslationKeepsItsPlaceholders() throws {
    let placeholder = try NSRegularExpression(pattern: #"%(\d+)\$@"#)
    func positions(_ text: String) -> Set<String> {
      Set(placeholder.matches(in: text, range: NSRange(text.startIndex..., in: text)).compactMap {
        Range($0.range(at: 1), in: text).map { String(text[$0]) }
      })
    }
    for language in ReadyLanguage.allCases {
      for (source, text) in Localization.table(language) {
        XCTAssertEqual(positions(source), positions(text), "\(language.rawValue): \(source) -> \(text)")
        XCTAssertFalse(text.trimmingCharacters(in: .whitespaces).isEmpty, "\(language.rawValue): \(source)")
      }
    }
  }

  func testTheInterfaceIsTranslated() {
    for language in [ReadyLanguage.english, .french, .spanish, .german] {
      XCTAssertNotEqual(Localization.text("Chiudi sessione", in: language), "Chiudi sessione", language.rawValue)
      XCTAssertTrue(Localization.text("Sessione terminata · codice %1$@", in: language).contains("%1$@"), language.rawValue)
    }
    XCTAssertEqual(Localization.text("Chiudi sessione", in: .italian), "Chiudi sessione")
    Localization.override(.german)
    XCTAssertFalse(loc("Sessione terminata · codice %1$@", "137").contains("%1$@"))
    XCTAssertTrue(loc("Sessione terminata · codice %1$@", "137").contains("137"))
  }

  func testEveryLanguageButItalianTranslatesTheSameTexts() {
    let english = Set(Localization.table(.english).keys)
    for language in [ReadyLanguage.french, .spanish, .german] {
      XCTAssertEqual(Set(Localization.table(language).keys), english, language.rawValue)
    }
  }
}
