// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import CryptoKit
import LauncherCore

struct InstalledWebApp: Codable, Hashable, Sendable {
  let id: UUID
  let name: String
  let url: URL

  // A reinstall should find the site's existing data. The per-profile path
  // must not expose a URL.
  var storageKey: String {
    let bytes = SHA256.hash(data: Data(url.absoluteString.utf8))
    return "app-" + bytes.map { String(format: "%02x", $0) }.joined()
  }

  static func title(_ text: String, for url: URL) -> String {
    let words = String(text.prefix(1024)).components(separatedBy: .controlCharacters.union(.whitespacesAndNewlines))
      .filter { !$0.isEmpty }.joined(separator: " ")
    return words.isEmpty ? url.host ?? loc("Web app") : String(words.prefix(80))
  }
}

enum BrowserAddress {
  static func allowed(_ url: URL) -> Bool {
    guard let scheme = url.scheme?.lowercased(), ["https","http"].contains(scheme),
          let host = url.host, !host.isEmpty, url.user == nil, url.password == nil,
          !host.contains("%"), url.absoluteString.utf8.count <= 8192,
          url.port.map({ (1...65535).contains($0) }) ?? true else { return false }
    return true
  }

  static func destination(_ input: String) -> URL? {
    let text = input.trimmingCharacters(in: .whitespacesAndNewlines)
    guard !text.isEmpty, text.utf8.count <= 8192,
          text.rangeOfCharacter(from: .controlCharacters) == nil else { return nil }
    if let url = URL(string: text), allowed(url) { return url }
    let head = String(text.prefix { !"/?#".contains($0) })
    if !head.isEmpty, head.rangeOfCharacter(from: .whitespaces) == nil,
       (head.contains(".") || head.split(separator: ":").first == "localhost" || head.hasPrefix("[")) {
      guard let url = URL(string: "https://" + text), allowed(url) else { return nil }
      return url
    }
    guard !text.contains("://"), URLComponents(string: text)?.scheme == nil else { return nil }
    var search = URLComponents(string: "https://duckduckgo.com/")
    search?.queryItems = [URLQueryItem(name: "q", value: text)]
    let query = search?.percentEncodedQuery?.replacingOccurrences(of: "+", with: "%2B")
    search?.percentEncodedQuery = query
    guard let url = search?.url, allowed(url) else { return nil }
    return url
  }

  static func launchURL(_ url: URL) -> URL? {
    guard allowed(url), var parts = URLComponents(url: url, resolvingAgainstBaseURL: false) else { return nil }
    parts.scheme = parts.scheme?.lowercased()
    parts.host = parts.host?.lowercased()
    if parts.port == (parts.scheme == "https" ? 443 : 80) { parts.port = nil }
    if parts.path.isEmpty { parts.path = "/" }
    // Never persist a login callback, bearer token or expiring download link.
    let sensitive = ["code", "state", "token", "access_token", "refresh_token", "id_token",
                     "password", "auth", "authorization", "key", "api_key", "sig", "signature",
                     "session", "sessionid", "session_id", "ticket"]
    func transient(_ key: String) -> Bool {
      let key = key.lowercased()
      return sensitive.contains(key) || key.hasPrefix("x-amz-") || key.hasPrefix("x-goog-")
        || key.hasSuffix("_token") || key.hasSuffix("_signature") || key.hasSuffix("_password")
    }
    if parts.queryItems?.contains(where: { transient($0.name) }) == true {
      parts.query = nil
      parts.fragment = nil
      parts.path = "/"
    }
    if let fragment = parts.fragment, fragment.split(whereSeparator: { "&?=".contains($0) })
      .contains(where: { transient(String($0)) }) { parts.fragment = nil }
    return parts.url
  }
}

/// Private metadata lives alongside the profile, separate from game manifests.
/// A failed save never changes the catalogue currently on screen.
struct WebAppLibrary {
  private let file: URL
  private(set) var entries: [InstalledWebApp] = []

  init(paths: LauncherPaths, profile: UUID) throws {
    file = paths.profile(profile).appendingPathComponent("WebApps/library.json")
    guard FileManager.default.fileExists(atPath: file.path) else { return }
    let source = try JSONDecoder().decode([InstalledWebApp].self, from: Data(contentsOf: file))
    var ids = Set<UUID>(), urls = Set<URL>()
    for candidate in source {
      guard let url = BrowserAddress.launchURL(candidate.url), ids.insert(candidate.id).inserted,
            urls.insert(url).inserted else { continue }
      entries.append(.init(id: candidate.id, name: InstalledWebApp.title(candidate.name, for: url), url: url))
    }
  }

  func lookup(_ url: URL) -> InstalledWebApp? {
    guard let target = BrowserAddress.launchURL(url) else { return nil }
    return entries.first { $0.url == target }
  }

  @discardableResult
  mutating func install(_ url: URL, name: String) throws -> InstalledWebApp {
    guard let url = BrowserAddress.launchURL(url) else { throw LauncherError.invalid(loc("Indirizzo non valido.")) }
    if let existing = lookup(url) { return existing }
    let app = InstalledWebApp(id: UUID(), name: InstalledWebApp.title(name, for: url), url: url)
    try save([app] + entries)
    return app
  }

  mutating func remove(id: UUID) throws {
    guard entries.contains(where: { $0.id == id }) else { return }
    try save(entries.filter { $0.id != id })
    try? FileManager.default.removeItem(at: iconURL(id))
    try? FileManager.default.removeItem(at: iconRecordURL(id))
  }

  func iconURL(_ id: UUID) -> URL {
    file.deletingLastPathComponent().appendingPathComponent(id.uuidString + ".png")
  }

  func iconRecordURL(_ id: UUID) -> URL {
    file.deletingLastPathComponent().appendingPathComponent(id.uuidString + ".icon.json")
  }

  /// A picture from before records existed reads as version 1, so it is
  /// searched again once.
  func iconRecord(_ id: UUID) -> WebAppIconRecord? {
    guard let data = try? Data(contentsOf: iconRecordURL(id)), data.count <= 4096 else { return nil }
    return try? JSONDecoder().decode(WebAppIconRecord.self, from: data)
  }

  /// Replace the picture first. A record never describes a missing file.
  func storeIcon(_ icon: WebAppIcon?, for id: UUID, now: Date = Date()) throws {
    guard entries.contains(where: { $0.id == id }) else { return }
    var record = iconRecord(id) ?? WebAppIconRecord(version: 1, pixels: 0, checked: now)
    if let icon {
      try AtomicFile.writePrivate(icon.png, to: iconURL(id))
      record.pixels = icon.pixels
    }
    record.version = WebAppIcon.searchVersion
    record.checked = now
    try AtomicFile.writePrivate(JSONEncoder().encode(record), to: iconRecordURL(id))
  }

  private mutating func save(_ items: [InstalledWebApp]) throws {
    try FileManager.default.createDirectory(at: file.deletingLastPathComponent(), withIntermediateDirectories: true,
                                            attributes: [.posixPermissions: 0o700])
    try AtomicFile.writePrivate(JSONEncoder().encode(items), to: file)
    entries = items
  }
}
