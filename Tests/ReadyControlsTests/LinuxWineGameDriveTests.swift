// SPDX-License-Identifier: GPL-3.0-only
import Darwin
import Foundation
import XCTest
@testable import LauncherCore

final class LinuxWineGameDriveTests: XCTestCase {
  private func makeHome() throws -> URL {
    let path = FileManager.default.temporaryDirectory.resolvingSymlinksInPath()
      .appendingPathComponent("ready-drive-\(UUID().uuidString)", isDirectory: true)
    try FileManager.default.createDirectory(at: path, withIntermediateDirectories: false,
                                            attributes: [.posixPermissions: 0o700])
    addTeardownBlock { try FileManager.default.removeItem(at: path) }
    return path
  }

  private func target(_ dir: URL, _ letter: String) throws -> String {
    try FileManager.default.destinationOfSymbolicLink(atPath: dir.appendingPathComponent(letter).path)
  }

  private func bind(_ home: URL, _ prefix: LinuxWinePrefix = .vulkan,
                    _ mount: LinuxWineGameDrive.Mount = .resident) throws -> String? {
    try LinuxWineGameDrive.bind(home: home, prefix: prefix, mount: mount)
  }

  func testSameVolumeKeepsTheOriginalPathWithoutCreatingAPrefix() throws {
    let home = try makeHome()
    XCTAssertNil(try LinuxWineGameDrive.prepare(home: home, prefix: .vulkan, mount: .resident,
                                                installation: home, guestRoot: home))
    XCTAssertEqual(try FileManager.default.contentsOfDirectory(atPath: home.path), [])
  }

  func testNewPrefixIsCompleteAndStableAcrossRestarts() throws {
    let home = try makeHome()
    XCTAssertEqual(try bind(home), "R")
    XCTAssertEqual(try bind(home), "R")
    let devices = home.appendingPathComponent("prefix-vulkan/dosdevices")
    XCTAssertEqual(try target(devices, "c:"), "../drive_c")
    XCTAssertEqual(try target(devices, "z:"), "/")
    XCTAssertEqual(try target(devices, "r:"), "/game")
    var directory: ObjCBool = false
    XCTAssertTrue(FileManager.default.fileExists(atPath: home.appendingPathComponent("prefix-vulkan/drive_c").path,
                                                  isDirectory: &directory))
    XCTAssertTrue(directory.boolValue)
    XCTAssertEqual(try FileManager.default.contentsOfDirectory(atPath: devices.path).count, 3)
  }

  func testConflictsRawDevicesAndUserLinksArePreserved() throws {
    let home = try makeHome()
    let dos = home.appendingPathComponent("prefix-vulkan/dosdevices")
    try FileManager.default.createDirectory(at: dos, withIntermediateDirectories: true)
    try FileManager.default.createSymbolicLink(atPath: dos.appendingPathComponent("r:").path,
                                               withDestinationPath: "/user/game")
    try FileManager.default.createSymbolicLink(atPath: dos.appendingPathComponent("S::").path,
                                               withDestinationPath: "/dev/unavailable")
    try Data("reserved".utf8).write(to: dos.appendingPathComponent("t:"))
    XCTAssertEqual(try bind(home), "U")
    XCTAssertEqual(try target(dos, "r:"), "/user/game")
    XCTAssertEqual(try target(dos, "S::"), "/dev/unavailable")
    XCTAssertEqual(try Data(contentsOf: dos.appendingPathComponent("t:")), Data("reserved".utf8))
    try FileManager.default.removeItem(at: dos.appendingPathComponent("r:"))
    XCTAssertEqual(try bind(home), "U")
    XCTAssertEqual(try target(dos, "u:"), "/game")
    XCTAssertThrowsError(try target(dos, "r:"))
  }

  func testSeparateAndResidentMountsNeverOverwriteEachOther() throws {
    let home = try makeHome()
    XCTAssertEqual(try bind(home, .apple, .standalone), "R")
    XCTAssertEqual(try bind(home, .apple), "S")
    XCTAssertEqual(try bind(home, .vulkan), "R")
    XCTAssertEqual(try bind(home, .apple, .standalone), "R")
    let dos = home.appendingPathComponent("prefix/dosdevices")
    XCTAssertEqual(try target(dos, "r:"), "/mnt/ready-game")
    XCTAssertEqual(try target(dos, "s:"), "/game")
  }

  func testBusyHomeAndDirectoryLinksAreRejected() throws {
    let home = try makeHome(), outside = try makeHome()
    let fd = open(home.path, O_RDONLY | O_DIRECTORY | O_CLOEXEC)
    XCTAssertGreaterThanOrEqual(fd, 0)
    XCTAssertEqual(flock(fd, LOCK_EX | LOCK_NB), 0)
    XCTAssertThrowsError(try bind(home))
    close(fd)
    let prefix = home.appendingPathComponent("prefix-vulkan")
    try FileManager.default.createSymbolicLink(at: prefix, withDestinationURL: outside)
    XCTAssertThrowsError(try bind(home))
    try FileManager.default.removeItem(at: prefix)
    try FileManager.default.createDirectory(at: prefix, withIntermediateDirectories: false)
    try FileManager.default.createSymbolicLink(at: prefix.appendingPathComponent("dosdevices"),
                                               withDestinationURL: outside)
    XCTAssertThrowsError(try bind(home))
    XCTAssertTrue(try FileManager.default.contentsOfDirectory(atPath: outside.path).isEmpty)
  }

  func testAllLettersOccupiedFallBackWithoutReplacingFiles() throws {
    let home = try makeHome()
    let dos = home.appendingPathComponent("prefix-vulkan/dosdevices")
    try FileManager.default.createDirectory(at: dos, withIntermediateDirectories: true)
    for letter in "defghijklmnopqrstuvwxy" {
      try Data("occupied".utf8).write(to: dos.appendingPathComponent("\(letter):"))
    }
    XCTAssertNil(try bind(home))
    XCTAssertEqual(try FileManager.default.contentsOfDirectory(atPath: dos.path).count, 22)
  }
}
