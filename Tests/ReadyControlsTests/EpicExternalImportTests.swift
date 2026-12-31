// SPDX-License-Identifier: GPL-3.0-only
import CryptoKit
import Foundation
import LauncherCore
import XCTest
@testable import ReadyLauncher

final class EpicExternalImportTests: XCTestCase {
  func testRepeatedImportAndReopen() throws {
    let root = FileManager.default.temporaryDirectory.resolvingSymlinksInPath()
      .appendingPathComponent(UUID().uuidString)
    defer { try? FileManager.default.removeItem(at: root) }
    let paths = LauncherPaths(root: root.appendingPathComponent("private"))
    let folder = root.appendingPathComponent("library/Existing Title", isDirectory: true)
    try FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
    let exe = folder.appendingPathComponent("Launcher.exe")
    let data = Data("offline fixture".utf8)
    try data.write(to: exe)
    let digest = SHA256.hash(data: data).map { String(format: "%02x", $0) }.joined()
    let catalog = LibraryRepository(paths: paths)
    var state = try catalog.load()
    let game = Game(id: "epic:Sample", store: .epic, storeID: "Sample", title: "Test",
                    variants: [GameVariant(id: "existing", platform: .windows)])
    state.games.append(game)
    try catalog.save(state)
    let entry = GameVariant(id: "resolved", platform: .windows, architecture: .x86_64,
                            executable: exe.path, workingDirectory: folder.path,
                            arguments: ["original", "two words"], installed: true)
    func perform(_ profile: UUID) throws {
      try EpicExternalImport.adopt(app: "Sample", directory: folder, profile: profile,
                                   variant: entry, digest: digest, paths: paths)
    }
    XCTAssertThrowsError(try perform(UUID()))
    try perform(state.activeProfile)
    try perform(state.activeProfile)
    let registry = try StorageLibraryRepository(paths: paths).load()
    XCTAssertEqual(registry.libraries.count, 1)
    XCTAssertEqual(registry.installations.count, 1)
    XCTAssertTrue(registry.installations[0].adopted)
    let reopened = try LibraryRepository(paths: paths).load()
    XCTAssertEqual(reopened.games.count, 1)
    let variant = try XCTUnwrap(reopened.games.first?.currentVariant)
    XCTAssertEqual(variant.id, "existing")
    XCTAssertEqual(variant.arguments, entry.arguments)
    XCTAssertEqual(try variant.installationDirectory().path, folder.path)
    XCTAssertEqual(registry.installations.first?.launchVariant, variant)
    try StorageLibraryRepository(paths: paths).validateLaunch(variant)
    try Data("changed".utf8).write(to: exe)
    XCTAssertThrowsError(try perform(state.activeProfile))
  }
}
