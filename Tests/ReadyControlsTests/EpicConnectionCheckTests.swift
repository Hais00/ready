// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import XCTest
@testable import ReadyLauncher

final class EpicConnectionCheckTests: XCTestCase {
  func testColdStartWaitsForOneVerifiedGeneration() async {
    await MainActor.run {
      let check = EpicConnectionCheck(previousAccount: "")
      let generation = UUID()
      var outcomes: [EpicConnectionCheck.Outcome] = []
      check.whenFinished { outcomes.append($0) }
      XCTAssertTrue(outcomes.isEmpty)
      check.finish(account: "example", generation: generation)
      check.finish(account: "unrelated", generation: UUID())
      check.cancel()
      XCTAssertEqual(outcomes, [.verified(generation: generation)])
    }
  }

  func testMissingAccountDoesNotLaunch() async {
    await MainActor.run {
      let check = EpicConnectionCheck(previousAccount: "example")
      var outcome: EpicConnectionCheck.Outcome?
      check.whenFinished { outcome = $0 }
      check.finish(account: "", generation: UUID())
      XCTAssertEqual(outcome, .unavailable)
    }
  }

  func testLogoutOrReplacementAccountCannotResumeOldLaunch() async {
    await MainActor.run {
      for replacement in [true, false] {
        let check = EpicConnectionCheck(previousAccount: "first")
        var outcomes: [EpicConnectionCheck.Outcome] = []
        check.whenFinished { outcomes.append($0) }
        if replacement { check.finish(account: "second", generation: UUID()) }
        else { check.cancel() }
        check.finish(account: "first", generation: UUID())
        XCTAssertEqual(outcomes, [.cancelled])
      }
    }
  }

  func testRetryDuringTheSameCheckOnlyResumesTheCurrentRequest() async {
    await MainActor.run {
      let check = EpicConnectionCheck(previousAccount: "example")
      let first = UUID(), retry = UUID(), generation = UUID()
      var pending: UUID? = first
      var admitted: [UUID] = []
      for id in [first, retry] {
        pending = id
        check.whenFinished { outcome in
          guard outcome == .verified(generation: generation), pending == id else { return }
          admitted.append(id)
          pending = nil
        }
      }
      check.finish(account: "example", generation: generation)
      XCTAssertEqual(admitted, [retry])
      XCTAssertNil(pending)
    }
  }
}
