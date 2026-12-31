// SPDX-License-Identifier: GPL-3.0-only
import Darwin
import Foundation
import XCTest

@testable import ReadyLauncher

final class NVIDIAResidentCacheTests: XCTestCase {
  private var base: URL!
  private var root: URL!
  private var leaf: URL!
  private let page = Int(getpagesize())

  override func setUpWithError() throws {
    // Foundation can shorten /private/var to /var, a symlink. Exercise a
    // real regular path, since the loader intentionally rejects every symlink.
    let real = try XCTUnwrap(realpath(NSTemporaryDirectory(), nil))
    defer { free(real) }
    base = URL(fileURLWithPath: String(cString: real), isDirectory: true)
      .appendingPathComponent("nv-cache-" + UUID().uuidString, isDirectory: true)
    root = base.appendingPathComponent("GLCache", isDirectory: true)
    leaf = root.appendingPathComponent("0123456789abcdef0123456789abcdef/0123456789abcdef", isDirectory: true)
    try FileManager.default.createDirectory(at: leaf, withIntermediateDirectories: true)
  }
  override func tearDown() { if let base { try? FileManager.default.removeItem(at: base) } }

  @discardableResult
  private func file(_ path: String, _ size: Int) throws -> URL {
    let dst = leaf.appendingPathComponent(path)
    try Data(repeating: 0x45, count: size).write(to: dst)
    return dst
  }

  func testDefaultsAndPerGameOverrides() {
    XCTAssertTrue(NVIDIAResidentCache.enabled(nvidia: true, preference: nil))
    XCTAssertTrue(NVIDIAResidentCache.enabled(nvidia: true, preference: "1"))
    XCTAssertFalse(NVIDIAResidentCache.enabled(nvidia: true, preference: "0"))
    XCTAssertFalse(NVIDIAResidentCache.enabled(nvidia: true, preference: "invalid"))
    for value in [nil, "0", "1", "invalid"] {
      XCTAssertFalse(NVIDIAResidentCache.enabled(nvidia: false, preference: value))
    }
  }

  func testManagedRootsAndEmptyCache() {
    XCTAssertEqual(NVIDIAResidentCache.roots(for: base, cache: "NVIDIA").first?.path, root.path)
    XCTAssertTrue(NVIDIAResidentCache.roots(for: base, cache: "Linux").contains {
      $0.path == base.appendingPathComponent("nvidia/GLCache").path })
    XCTAssertEqual(NVIDIAResidentCache.roots(for: base, cache: "Linux", managedHome: false).map { $0.path },
                   [base.appendingPathComponent("nvidia/GLCache").path])
    XCTAssertTrue(NVIDIAResidentCache.roots(for: base, cache: "VKD3D").isEmpty)
    XCTAssertNil(NVIDIAResidentCache(roots: [root]))
  }

  func testRoundToPagesAndSuppressDuplicateEntries() throws {
    let f = try file("0123456789abcdef.bin", page + 1)
    try file("0123456789abcdef.toc", page)
    try file("0123456789abcdef.tmp", page)
    let held = try XCTUnwrap(NVIDIAResidentCache(roots: [root, root], budget: 3 * page))
    XCTAssertEqual(held.reservedBytes, 3 * page)
    XCTAssertEqual(held.count, 2)
    XCTAssertEqual(try Data(contentsOf: f), Data(repeating: 0x45, count: page + 1))
  }

  func testSkipOversizedEmptyWrongNamesAndLinks() throws {
    try file("0123456789abcdef.bin", 2 * page)
    try file("0123456789abcdef.toc", 0)
    try file("invalid-name.bin", page)
    let outside = base.appendingPathComponent("unrelated")
    try Data(repeating: 0, count: page).write(to: outside)
    try FileManager.default.createSymbolicLink(at: leaf.appendingPathComponent("aaaabbbb.bin"), withDestinationURL: outside)
    try FileManager.default.linkItem(at: outside, to: leaf.appendingPathComponent("aaaabbbb.toc"))
    XCTAssertNil(NVIDIAResidentCache(roots: [root], budget: page))
    XCTAssertNil(NVIDIAResidentCache(roots: [root], budget: 0))
    XCTAssertNil(NVIDIAResidentCache(roots: [base], budget: 3 * page))
  }

  func testSkipLinkedDirectoryAndFifo() throws {
    let fm = FileManager.default
    let unrelated = base.appendingPathComponent("other")
    try fm.createDirectory(at: unrelated, withIntermediateDirectories: true)
    try Data(repeating: 1, count: page).write(to: unrelated.appendingPathComponent("aaaa3333.bin"))
    try fm.createSymbolicLink(at: root.appendingPathComponent("1234abcd"), withDestinationURL: unrelated)
    XCTAssertEqual(mkfifo(leaf.appendingPathComponent("4444aaaa.bin").path, 0o600), 0)
    XCTAssertNil(NVIDIAResidentCache(roots: [root]))
  }

  func testBudgetDoesNotChangeContentsOrBlockAppend() throws {
    let f = try file("0123456789abcdef.bin", page)
    let held = try XCTUnwrap(NVIDIAResidentCache(roots: [root], budget: page))
    XCTAssertEqual(held.count, 1)
    XCTAssertEqual(held.reservedBytes, page)
    try withExtendedLifetime(held) {
      let writer = try FileHandle(forWritingTo: f)
      try writer.seekToEnd()
      try writer.write(contentsOf: Data([0x61]))
      try writer.close()
    }
    XCTAssertEqual(try Data(contentsOf: f).count, page + 1)
  }

  func testPartialCancellationAndBudget() throws {
    try file("0123456789abcdef.bin", 4 << 20)
    try file("1123456789abcdef.bin", 4 << 20)
    let held = try XCTUnwrap(NVIDIAResidentCache(roots: [root], budget: 4 << 20))
    XCTAssertEqual(held.count, 1)
    XCTAssertEqual(held.reservedBytes, 4 << 20)
    XCTAssertGreaterThanOrEqual(held.skipped, 1)
    withExtendedLifetime(held) {
      // The first instance already owns our whole (reduced) process budget.
      XCTAssertNil(NVIDIAResidentCache(roots: [root], budget: 4 << 20))
      XCTAssertEqual(NVIDIAResidentCache.totalReservedBytes, 4 << 20)
    }
  }

  func testPartialCancellationRefundsAReservation() throws {
    try file("0123456789abcdef.bin", 4 << 20)
    let before = NVIDIAResidentCache.totalReservedBytes
    var checksWhileReserved = 0
    var cancel = false
    XCTAssertNil(NVIDIAResidentCache(roots: [root], cancelled: {
      if NVIDIAResidentCache.totalReservedBytes > before {
        checksWhileReserved += 1
        // The second check under reservation follows the first 2 MiB.
        if checksWhileReserved == 2 { cancel = true }
      }
      return cancel
    }))
    XCTAssertEqual(checksWhileReserved, 2)
    XCTAssertEqual(NVIDIAResidentCache.totalReservedBytes, before)
    let next = try XCTUnwrap(NVIDIAResidentCache(roots: [root], budget: 4 << 20))
    XCTAssertEqual(next.reservedBytes, 4 << 20)
  }

  func testCancellationAndRepeatedRelease() throws {
    try file("9999aaaa.bin", 3 * page)
    XCTAssertNil(NVIDIAResidentCache(roots: [root], cancelled: { true }))
    for _ in 0..<12 {
      var held = NVIDIAResidentCache(roots: [root])
      XCTAssertEqual(held?.reservedBytes, 3 * page)
      weak var reference = held
      held = nil
      XCTAssertNil(reference)
    }
  }
}
