// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import LauncherCore
import XCTest

final class PEPresentationTests: XCTestCase {
  private func bootstrap(_ path: String) -> Data {
    var data = Data(count: 1024)
    func write(_ offset: Int, _ value: Int, _ width: Int = 4) {
      for i in 0..<width { data[offset + i] = UInt8(truncatingIfNeeded: value >> (8 * i)) }
    }
    write(0, 0x5a4d, 2)
    write(60, 64)
    write(64, 0x4550)
    write(70, 1, 2)
    write(84, 240, 2)
    write(88, 0x20b, 2)
    write(196, 16)
    write(216, 4096)
    write(220, 512)
    write(336, 512)
    write(340, 4096)
    write(344, 512)
    write(348, 512)
    for (index, id) in [10, 201, 1033].enumerated() {
      let at = 512 + index * 24
      write(at + 14, 1, 2)
      write(at + 16, id)
      write(at + 20, (index == 2 ? 0 : 0x80000000) + (index + 1) * 24)
    }
    let bytes = (path + "\0").data(using: .utf16LittleEndian)!
    write(584, 4096 + 88)
    write(588, bytes.count)
    data.replaceSubrange(600..<(600 + bytes.count), with: bytes)
    return data
  }

  func testPresentationFollowsOnlyAValidatedBootstrapTarget() throws {
    let fm = FileManager.default
    let root = fm.temporaryDirectory.appendingPathComponent(UUID().uuidString)
    let entry = root.appendingPathComponent("Launch.exe")
    let target = root.appendingPathComponent("Example/Binaries/Win64/Client.exe")
    try fm.createDirectory(at: target.deletingLastPathComponent(), withIntermediateDirectories: true)
    defer { try? fm.removeItem(at: root) }
    let variant = GameVariant(id: "win", platform: .windows, executable: entry.path, installationRoot: root.path)
    let relative = "Example\\Binaries\\Win64\\Client.exe"
    func select(_ data: Data) throws -> URL {
      try data.write(to: entry, options: .atomic)
      return PEImports.presentationImage(for: variant, entry: entry.resolvingSymlinksInPath())
    }
    let data = bootstrap(relative)
    XCTAssertEqual(try select(data), entry)
    try fm.createSymbolicLink(at: target, withDestinationURL: entry)
    XCTAssertEqual(try select(data), entry)
    try fm.removeItem(at: target)
    try Data().write(to: target)
    XCTAssertEqual(try select(data), target)
    XCTAssertEqual(try select(bootstrap("Example\\..\\" + relative)), entry)
    XCTAssertEqual(try select(bootstrap("C:\\" + relative)), entry)
    XCTAssertEqual(try select(data.prefix(603)), entry)
    var malformed = data
    malformed[588] = 255
    XCTAssertEqual(try select(malformed), entry)
    XCTAssertEqual(variant.executable, entry.path)
    XCTAssertTrue(variant.arguments.isEmpty)
  }

  /// A PE32+ file with one section at 4096: imports and delay-loaded imports by library name.
  private func image(imports: [String], delayed: [String], attributes: Int = 1) -> Data {
    var data = Data(count: 4096)
    func write(_ offset: Int, _ value: Int, _ width: Int = 4) {
      for i in 0..<width { data[offset + i] = UInt8(truncatingIfNeeded: value >> (8 * i)) }
    }
    write(0, 0x5a4d, 2); write(60, 64); write(64, 0x4550); write(70, 1, 2); write(84, 240, 2); write(88, 0x20b, 2); write(196, 16)
    write(336, 3584); write(340, 4096); write(344, 3584); write(348, 512)
    var name = 2048
    func text(_ value: String) -> Int {
      data.replaceSubrange(name..<(name + value.utf8.count), with: Data(value.utf8))
      defer { name += value.utf8.count + 1 }
      return name - 512 + 4096
    }
    if !imports.isEmpty { write(200 + 8, 4096) }
    for (i, dll) in imports.enumerated() { write(512 + i * 20 + 12, text(dll)) }
    if !delayed.isEmpty { write(200 + 104, 4096 + 1024) }
    for (i, dll) in delayed.enumerated() { write(512 + 1024 + i * 32, attributes); write(512 + 1024 + i * 32 + 4, text(dll)) }
    return data
  }

  func testGraphicsAPIsIncludeDelayLoadedLibraries() {
    XCTAssertEqual(PEImports.graphicsAPIs(in: image(imports: ["KERNEL32.dll", "D3D9.dll", "d3d8.dll"], delayed: [])), ["d3d8", "d3d9"])
    XCTAssertEqual(PEImports.graphicsAPIs(in: image(imports: ["d3d10_1.dll"], delayed: ["d3d12.dll", "D3D11.dll"])), ["d3d10", "d3d11", "d3d12"])
    XCTAssertEqual(PEImports.graphicsAPIs(in: image(imports: [], delayed: ["vulkan-1.dll"])), ["vulkan"])
    XCTAssertEqual(PEImports.graphicsAPIs(in: image(imports: ["KERNEL32.dll"], delayed: [])), [])
    // Addresses instead of offsets, and a table cut short: nothing is read.
    XCTAssertEqual(PEImports.graphicsAPIs(in: image(imports: [], delayed: ["d3d12.dll"], attributes: 0)), [])
    XCTAssertEqual(PEImports.graphicsAPIs(in: image(imports: [], delayed: ["d3d12.dll"]).prefix(1500)), [])
  }
}
