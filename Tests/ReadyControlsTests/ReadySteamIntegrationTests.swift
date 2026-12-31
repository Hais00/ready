// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import LauncherCore
import XCTest
@testable import ReadyLauncher
#if READY_STEAM_NATIVE_AVAILABLE
import ReadySteamKit
#endif

final class ReadySteamIntegrationTests: XCTestCase {
  func testOnlyNativeSteamSessionExposesDownloadABI() {
    #if READY_STEAM_NATIVE_AVAILABLE
    XCTAssertTrue(ReadySteamBackendSelector.isNativeAvailable)
    #else
    XCTAssertFalse(ReadySteamBackendSelector.isNativeAvailable)
    #endif
  }

  #if READY_STEAM_NATIVE_AVAILABLE
  func testNativePlanReachesManagedDownloadQueue() async throws {
    // Same public fixture as Engine/ReadySteam/Tests/Unit/InstallSizeTests.cpp.
    let plan = InstallPlan(appID: 440, platform: .windows, branch: "public", language: "english",
      architecture: "64", downloadBytes: 1076428800, installedBytes: 2152857600, requiredBytes: 2152857600,
      verified: true, available: true, launchMetadataAvailable: false, status: "available", reason: "",
      fingerprintSHA256: "5c794955b13165fc5b58a53b05c4c85747f15d719ad073b0edcde398ad3659f7",
      depots: [
        SelectedDepot(depotID: 441, sourceAppID: 440, manifestID: 111111111111111111,
                      downloadBytes: 1024000000, installedBytes: 2048000000),
        SelectedDepot(depotID: 228981, sourceAppID: 220, manifestID: 999999999999999999,
                      downloadBytes: 52428800, installedBytes: 104857600),
      ], launchEntries: [])
    let data = try await MainActor.run {
      try JSONSerialization.data(withJSONObject: ReadyLauncher.ReadySteamClientSession.installPlanDict(plan))
    }
    let metadata = try JSONDecoder().decode([String: JSONValue].self, from: data)
    let input = try JSONSerialization.data(withJSONObject: metadata.mapValues(\.foundation))
    let source = URL(fileURLWithPath: #filePath).deletingLastPathComponent().deletingLastPathComponent()
      .deletingLastPathComponent().appendingPathComponent("StoreBridge")
    let process = Process()
    process.executableURL = URL(fileURLWithPath: "/usr/bin/env")
    process.currentDirectoryURL = source
    process.arguments = ["python3", "-B", "-c", """
      import json, sys
      from steam_install_plan import normalize, BridgeError
      plan = json.loads(sys.argv[1])
      options = dict(gameID='440', platform='windows', expectedInstallPlan=plan, storageReservationID='fixture')
      assert normalize(options, fresh=True)['installedBytes'] == 2152857600
      for invalid in [dict(options, gameID='441'), dict(options, expectedInstallPlan=dict(plan, verified=False)),
                      dict(options, expectedInstallPlan=dict(plan, calculatedAt='2020-01-01T00:00:00Z'))]:
          try: normalize(invalid, fresh=True)
          except BridgeError: continue
          raise AssertionError('Invalid plan accepted')
      """, String(decoding: input, as: UTF8.self)]
    try process.run()
    process.waitUntilExit()
    XCTAssertEqual(process.terminationStatus, 0)
  }
  #endif
}
