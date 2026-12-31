// SPDX-License-Identifier: GPL-3.0-only
import XCTest
@testable import ReadyLauncher

/// The lines of EAC's bootstrapper log that end a Darwin Wine session (SessionManager.watchAntiCheat).
final class AntiCheatLogTests: XCTestCase {
  private let prefix = "[10:20:52:007] [Windows] [EAC Bootstrapper] "

  func testModuleThatCannotLoadEndsTheSession() {
    XCTAssertTrue(SessionManager.antiCheatLogFailed(prefix + "[Err!] Failed to map the anti-cheat module.\n"))
    XCTAssertTrue(SessionManager.antiCheatLogFailed(
      prefix + "[Info] Launcher finished with: 206, 'Failed to load the anti-cheat module.'.\n"))
  }

  func testLoadedOrNullClientDoesNot() {
    XCTAssertFalse(SessionManager.antiCheatLogFailed(
      prefix + "[Warn] Could not reach the Easy Anti-Cheat CDN, launching with null client, result code: 505.\n" +
      prefix + "[Info] Launcher finished with: 301, 'Easy Anti-Cheat successfully loaded in-game'.\n" +
      prefix + "[Info] Terminating with: 0.\n"))
    XCTAssertFalse(SessionManager.antiCheatLogFailed(prefix + "[Info] Starting Wine module mapping, Wine version: 12.0-rc1.\n"))
  }

  func testOnlyTheBootstrapperCounts() {
    XCTAssertFalse(SessionManager.antiCheatLogFailed("[Err!] something else\nLauncher finished with: 206\n"))
  }
}
