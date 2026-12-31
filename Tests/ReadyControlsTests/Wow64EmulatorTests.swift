// SPDX-License-Identifier: GPL-3.0-only
import XCTest
@testable import LauncherCore

/// A prefix that an engine for another processor made still names that one's
/// emulator, and no 32-bit program starts in it.
final class Wow64EmulatorTests: XCTestCase {
  private var root = URL(fileURLWithPath: "/")
  private var prefix: URL { root.appendingPathComponent("prefix") }
  private var modules: URL { root.appendingPathComponent("modules") }
  private var registry: URL { prefix.appendingPathComponent("system.reg") }

  override func setUpWithError() throws {
    root = FileManager.default.temporaryDirectory.appendingPathComponent("wow64-" + UUID().uuidString)
    for folder in [prefix, modules] { try FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true) }
    try Data().write(to: modules.appendingPathComponent("libwow64fex.dll"))
  }
  override func tearDown() { try? FileManager.default.removeItem(at: root) }

  /// As Wine writes it, with a section of the same form on each side.
  private func text(_ value: String?) -> String {
    #"""
    WINE REGISTRY Version 2
    ;; All keys relative to REGISTRY\\Machine

    [Software\\Microsoft\\Wow64\\arm] 1796764217
    #time=1dd8758869e4158
    @="wowarmhw.dll"

    [Software\\Microsoft\\Wow64\\x86] 1795078448
    #time=1dd780389b7a2d0

    """# + (value.map { "@=\"\($0)\"\n" } ?? "") + #"""

    [Software\\Perché] 1796804563
    #time=1dd8791e3b1f2a0
    @="wow64cpu.dll"

    """#
  }
  private func repair(_ value: String?) throws -> (Bool, String) {
    try text(value).write(to: registry, atomically: true, encoding: .utf8)
    let changed = try Wow64Emulator.repair(prefix: prefix, modules: modules)
    return (changed, try String(contentsOf: registry, encoding: .utf8))
  }

  func testAnotherEnginesEmulatorGivesWayToThisOne() throws {
    let (changed, after) = try repair("wow64cpu.dll")
    XCTAssertTrue(changed)
    XCTAssertEqual(after, text("libwow64fex.dll"), "nothing else changes")
    XCTAssertFalse(try Wow64Emulator.repair(prefix: prefix, modules: modules), "once")
  }

  func testWhatTheEngineCanLoadStays() throws {
    try Data().write(to: modules.appendingPathComponent("other.dll"))
    for value in ["libwow64fex.dll", "Other.dll", #"C:\\tools\\mine.dll"#, "", nil] {
      let (changed, after) = try repair(value)
      XCTAssertFalse(changed, value ?? "none")
      XCTAssertEqual(after, text(value))
    }
  }

  func testNoRegistryNoEmulatorNoChange() throws {
    XCTAssertFalse(try Wow64Emulator.repair(prefix: prefix, modules: modules), "a new prefix")
    try FileManager.default.removeItem(at: modules.appendingPathComponent("libwow64fex.dll"))
    XCTAssertFalse(try repair("wow64cpu.dll").0, "an engine for another processor")
  }
}
