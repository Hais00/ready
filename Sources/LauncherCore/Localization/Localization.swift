// SPDX-License-Identifier: GPL-3.0-only
import Foundation

/// The languages of Ready's interface. Texts are written in the source (mostly Italian) and looked
/// up by that exact text in the tables of Resources/Localization, compiled into LocalizedTables.swift
/// by Scripts/localization.py.
public enum ReadyLanguage: String, CaseIterable, Sendable {
  case italian = "it", english = "en", french = "fr", spanish = "es", german = "de"

  /// The language's own name, as the language picker shows it.
  public var nativeName: String {
    switch self {
    case .italian: return "Italiano"
    case .english: return "English"
    case .french: return "Français"
    case .spanish: return "Español"
    case .german: return "Deutsch"
    }
  }
}

public enum Localization {
  /// UserDefaults key: a ReadyLanguage raw value, or absent for the system's language.
  public static let preferenceKey = "ready.interface.language"

  /// The language chosen in Settings, nil when Ready follows macOS.
  public static var chosen: ReadyLanguage? {
    get { UserDefaults.standard.string(forKey: preferenceKey).flatMap(ReadyLanguage.init(rawValue:)) }
    set {
      if let newValue { UserDefaults.standard.set(newValue.rawValue, forKey: preferenceKey) }
      else { UserDefaults.standard.removeObject(forKey: preferenceKey) }
    }
  }

  /// The first of macOS's preferred languages that Ready has, else English.
  public static func systemLanguage(_ preferred: [String] = Locale.preferredLanguages) -> ReadyLanguage {
    for identifier in preferred {
      let code = Locale(identifier: identifier).language.languageCode?.identifier ?? String(identifier.prefix(2))
      if let language = ReadyLanguage(rawValue: code) { return language }
    }
    return .english
  }

  private static let lock = NSLock()
  nonisolated(unsafe) private static var resolved: ReadyLanguage?
  /// Fixed for the life of the process: the interface is built once in one language. A change in
  /// Settings applies at the next start (READY_LANGUAGE overrides both, for tests and helpers).
  public static var current: ReadyLanguage {
    lock.lock(); defer { lock.unlock() }
    if let resolved { return resolved }
    // Under XCTest the source texts, so assertions on them do not depend on the Mac's language.
    let testing = NSClassFromString("XCTestCase") != nil
    let value = ProcessInfo.processInfo.environment["READY_LANGUAGE"].flatMap(ReadyLanguage.init(rawValue:))
      ?? (testing ? .italian : chosen ?? systemLanguage())
    resolved = value
    // The processes Ready starts (the library's scene, helpers) show the same language.
    setenv("READY_LANGUAGE", value.rawValue, 1)
    return value
  }
  /// Tests only.
  public static func override(_ language: ReadyLanguage?) { lock.lock(); resolved = language; lock.unlock() }

  /// Every translated text of a language, by source text (tests and checks).
  public static func table(_ language: ReadyLanguage) -> [String: String] { LocalizedTables.table(language) }

  /// The text in the current language; the source text itself when it has no translation.
  public static func text(_ source: String, in language: ReadyLanguage = current) -> String {
    LocalizedTables.table(language)[source] ?? source
  }
}

/// A text of the interface, written as in the source: `loc("Chiudi sessione")`.
public func loc(_ source: String) -> String { Localization.text(source) }

/// A text kept as written because it is stored (a version's verification, a placeholder title), but
/// shown with `loc(stored)`: it marks the text for Scripts/localization.py, which translates it.
public func locKey(_ source: String) -> String { source }

/// A text with values: positional %1$@, %2$@ … in the source, one String per position.
/// `loc("Sessione terminata · codice %1$@", "\(status)")`.
public func loc(_ source: String, _ values: String...) -> String {
  var result = Localization.text(source)
  for (index, value) in values.enumerated().reversed() {
    result = result.replacingOccurrences(of: "%\(index + 1)$@", with: value)
  }
  return result
}
