// SPDX-License-Identifier: GPL-3.0-only
import CryptoKit
import Foundation
import XCTest
@testable import ReadyLauncher

final class ReadyEpicLaunchPreflightTests: XCTestCase {
  func testLiteralArgumentsMatchTheInstallerOnBothPlatforms() throws {
    XCTAssertEqual(try ReadyEpicLaunchPreflight.arguments(#""a b c" d e """#, platform: .windows), ["a b c", "d", "e", ""])
    XCTAssertEqual(try ReadyEpicLaunchPreflight.arguments(#""ab\"c" "\\" d"#, platform: .windows), ["ab\"c", "\\", "d"])
    XCTAssertEqual(try ReadyEpicLaunchPreflight.arguments(#"a\\\b d"e f"g h"#, platform: .windows), [#"a\\\b"#, "de fg", "h"])
    XCTAssertEqual(try ReadyEpicLaunchPreflight.arguments(#""quoted words" 'literal $value' --path\ x """#, platform: .macOS),
      ["quoted words", "literal $value", "--path x", ""])
    XCTAssertThrowsError(try ReadyEpicLaunchPreflight.arguments("'unfinished", platform: .macOS))
    XCTAssertThrowsError(try ReadyEpicLaunchPreflight.arguments(["bad\0value"], platform: .windows))
  }

  func testInstallationOwnershipIsBoundToCurrentProfileAndAccount() throws {
    let profile = UUID()
    let account = String(repeating: "a", count: 32)
    let root = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
    let installation = root.appendingPathComponent("Game")
    defer { try? FileManager.default.removeItem(at: root) }
    let app = "OfflineApp"
    let gameKey = SHA256.hash(data: Data(app.utf8)).map { String(format: "%02x", $0) }.joined()
    let accountKey = SHA256.hash(data: Data(account.utf8)).map { String(format: "%02x", $0) }.joined()
    let records = root.appendingPathComponent("Profiles/\(profile.uuidString.lowercased())/Stores/epic/Games/\(gameKey)/windows")
    try FileManager.default.createDirectory(at: installation, withIntermediateDirectories: true)
    try FileManager.default.createDirectory(at: records, withIntermediateDirectories: true)
    let record: [String: Any] = ["schema": 1, "app_name": app, "platform": "Windows",
      "install_path": installation.path, "requires_ot": true, "needs_verification": false, "accountDigest": accountKey]
    try JSONSerialization.data(withJSONObject: record).write(to: records.appendingPathComponent("ready-epic-installed.json"))
    let options: [String: Any] = ["gameID": app, "platform": "windows", "installDir": installation.path]
    let result = try ReadyEpicLaunchPreflight.options(options, stateRoot: root, profile: profile, account: account)
    XCTAssertEqual(result["installationRequiresOwnershipToken"] as? Bool, true)
    XCTAssertNil(result["installDir"])
    XCTAssertThrowsError(try ReadyEpicLaunchPreflight.options(options, stateRoot: root, profile: profile, account: String(repeating: "b", count: 32)))
    try Data("{}".utf8).write(to: records.appendingPathComponent("ready-epic-pending.json"))
    XCTAssertThrowsError(try ReadyEpicLaunchPreflight.options(options, stateRoot: root, profile: profile, account: account))
  }
}
