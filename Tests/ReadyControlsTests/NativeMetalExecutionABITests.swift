// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import LauncherCore
import XCTest

final class NativeMetalExecutionABITests: XCTestCase {
  private func words(_ values: [UInt32], little: Bool = true) -> Data {
    values.reduce(into: Data()) { data, value in
      withUnsafeBytes(of: little ? value.littleEndian : value.bigEndian) { data.append(contentsOf: $0) }
    }
  }

  private func build(minimum: UInt32 = 11 << 16, sdk: UInt32, platform: UInt32 = 1) -> Data {
    words([0x32, 24, platform, minimum, sdk, 0])
  }

  private func load(_ opcode: UInt32 = 0x0c, path name: String = "@rpath/Some.dylib") -> Data {
    let path = Array(name.utf8) + [0]
    let length = (24 + path.count + 7) & ~7
    return words([opcode, UInt32(length), 24, 0, 0, 0]) + Data(path)
      + Data(repeating: 0, count: length - 24 - path.count)
  }

  private func executable(_ commands: [Data], subtype: UInt32 = 0) -> Data {
    words([0xfeedfacf, 0x0100000c, subtype, 2, UInt32(commands.count),
           UInt32(commands.reduce(0) { $0 + $1.count }), 0, 0])
      + commands.reduce(into: Data()) { $0.append($1) }
  }

  private func abi(_ commands: Data) throws -> NativeMetalExecutionABI {
    try NativeBinaryProbe.inspectExecutable(commands).nativeMetalABI
  }

  func testClassificationComesFromTheBuildVersionAlone() throws {
    let legacy = build(sdk: 11 << 16)
    let modern = build(sdk: (26 << 16) | (5 << 8))
    for imports in [[], [load()], [load(0x80000018)], [load(), load()]] {
      XCTAssertEqual(try abi(executable([legacy] + imports)), .legacy)
      XCTAssertEqual(try abi(executable([modern] + imports)), .standard)
    }
    XCTAssertEqual(try abi(executable([legacy, load()], subtype: 2)), .unknown)
    XCTAssertEqual(try abi(executable([legacy, legacy, load()])), .unknown)
    XCTAssertEqual(try abi(executable([build(sdk: 26 << 16), load()])), .unknown)
    XCTAssertEqual(try abi(executable([build(sdk: (26 << 16) | (5 << 8), platform: 6)])), .unknown)
    XCTAssertThrowsError(try abi(executable([legacy, load()]).dropLast()))
  }

  func testFatImageTakesItsArm64SlicesABI() throws {
    let thin = executable([build(sdk: 11 << 16)])
    let header = words([0xcafebabe, 1, 0x0100000c, 0, 32, UInt32(thin.count), 3], little: false)
    let fat = header + Data(repeating: 0, count: 32 - header.count) + thin
    let inspected = try NativeBinaryProbe.inspectExecutable(fat)
    XCTAssertEqual(inspected.architecture, .arm64)
    XCTAssertEqual(inspected.nativeMetalABI, .legacy)
  }
}
