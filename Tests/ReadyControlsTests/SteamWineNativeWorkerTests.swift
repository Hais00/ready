// SPDX-License-Identifier: GPL-3.0-only
import Foundation
@testable import ReadyLauncher
import XCTest

final class SteamWineNativeWorkerTests: XCTestCase {
  func testWorkerPinRequiresBothSignedInventoryEntries() throws {
    let digest = String(repeating: "a", count: 64)
    let receipt = try JSONSerialization.data(withJSONObject: [
      "schema": 1, "kind": "ready-steam-wine-cpp-worker-v1", "architecture": "x86_64",
      "protocol": 1, "path": SteamWineHostBinding.nativeWorkerRelative, "sha256": digest,
    ])
    let prefix = "Build/ReadySteamWineHost/"
    let metadata = SteamWineHostBinding.PackagedWorkerInventory.Entry(
      path: prefix + SteamWineHostBinding.nativeReceiptRelative,
      sha256: SteamWineHostBinding.digest(receipt), size: UInt64(receipt.count))
    let worker = SteamWineHostBinding.PackagedWorkerInventory.Entry(
      path: prefix + SteamWineHostBinding.nativeWorkerRelative, sha256: digest, size: 1024)
    let inventory = SteamWineHostBinding.PackagedWorkerInventory(files: [metadata, worker])
    XCTAssertThrowsError(try SteamWineHostBinding.validateNativeWorkerReceipt(
      data: receipt, inventory:inventory, executableDigest:digest, executableSize:1024, architecture:.x86))
    XCTAssertEqual(try SteamWineHostBinding.validateNativeWorkerReceipt(
      data: receipt, inventory: inventory, executableDigest: digest, executableSize: 1024), digest)
    XCTAssertThrowsError(try SteamWineHostBinding.validateNativeWorkerReceipt(
      data: receipt, inventory: inventory, executableDigest: String(repeating: "b", count: 64), executableSize: 1024))
    XCTAssertThrowsError(try SteamWineHostBinding.validateNativeWorkerReceipt(
      data: receipt, inventory: .init(files: [worker]), executableDigest: digest, executableSize: 1024))
    XCTAssertThrowsError(try SteamWineHostBinding.validateNativeWorkerReceipt(
      data: receipt, inventory: .init(files: [metadata, worker, worker]), executableDigest: digest, executableSize: 1024))
    XCTAssertThrowsError(try SteamWineHostBinding.validateNativeWorkerReceipt(
      data: receipt, inventory: inventory, executableDigest: digest, executableSize: 1025))
  }
}
