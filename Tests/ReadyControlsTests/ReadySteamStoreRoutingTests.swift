// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import XCTest
@testable import ReadyLauncher

final class ReadySteamStoreRoutingTests: XCTestCase {
  func testCloudRequiresTheRequestedAccountAndSessionGeneration() {
    let generation = UUID()
    let account = "76561197960265730"
    XCTAssertEqual(SteamCloudRequestIdentity.expectedAccount(account, currentAccount: account,
      requestEpoch: generation, currentEpoch: generation), UInt64(account))
    XCTAssertNil(SteamCloudRequestIdentity.expectedAccount("76561197960265731", currentAccount: account,
      requestEpoch: generation, currentEpoch: generation))
    XCTAssertNil(SteamCloudRequestIdentity.expectedAccount(account, currentAccount: account,
      requestEpoch: generation, currentEpoch: UUID()))
    XCTAssertNil(SteamCloudRequestIdentity.expectedAccount(nil, currentAccount: account,
      requestEpoch: generation, currentEpoch: generation))
  }

  func testNativeEpicRequiresMatchingABI() {
    if ReadyEpicBackendSelector.isNativeAvailable {
      XCTAssertTrue(ReadyEpicBackendSelector.isNativeABICompatible)
    } else {
      XCTAssertFalse(ReadyEpicBackendSelector.isNativeABICompatible)
    }
  }
}
