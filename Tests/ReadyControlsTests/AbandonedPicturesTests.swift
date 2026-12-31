// SPDX-License-Identifier: GPL-3.0-only
import Darwin
import Foundation
import XCTest

@testable import ReadyLauncher

/// The library's picture folders that a Ready left behind when it ended without closing them.
/// Everything here is in a temporary folder of this test.
final class AbandonedPicturesTests: XCTestCase {
  func testOnlyFoldersWithoutAnOwnerGo() throws {
    let files = FileManager.default
    let root = files.temporaryDirectory.appendingPathComponent("abandoned-" + UUID().uuidString, isDirectory: true)
    try files.createDirectory(at: root, withIntermediateDirectories: false)
    defer { try? files.removeItem(at: root) }

    // A process that has ended and was waited for: its number belongs to nobody now.
    let ended = Process()
    ended.executableURL = URL(fileURLWithPath: "/usr/bin/true")
    try ended.run()
    ended.waitUntilExit()
    XCTAssertEqual(kill(ended.processIdentifier, 0), -1)

    let now = Date(), prefix = DisplayLibraryState.folderPrefix
    func folder(_ name: String, age: TimeInterval = 0) throws -> URL {
      let url = root.appendingPathComponent(name, isDirectory: true)
      try files.createDirectory(at: url, withIntermediateDirectories: false)
      try Data([1]).write(to: url.appendingPathComponent("house.fill.png"))
      try files.setAttributes([.modificationDate: now.addingTimeInterval(-age)], ofItemAtPath: url.path)
      return url
    }
    let week: TimeInterval = 7 * 86_400
    let kept = [
      try folder(prefix + "\(getpid())-" + UUID().uuidString, age: week),  // open now, however old
      try folder(prefix + "1-" + UUID().uuidString, age: week),            // another user's process counts as alive
      try folder(prefix + UUID().uuidString, age: 3600),                    // an older build that may be open
      try folder(prefix + "altro", age: week), try folder("ready-web-" + UUID().uuidString, age: week),
    ]
    let gone = [
      try folder(prefix + "\(ended.processIdentifier)-" + UUID().uuidString),
      try folder(prefix + UUID().uuidString, age: 2 * 86_400),
    ]
    DisplayLibraryState.clearAbandoned(in: root, now: now)
    for url in kept { XCTAssertTrue(files.fileExists(atPath: url.path), url.lastPathComponent) }
    for url in gone { XCTAssertFalse(files.fileExists(atPath: url.path), url.lastPathComponent) }
  }
}
