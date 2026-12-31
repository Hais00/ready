// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import ReadyEpicKit
import XCTest

final class ReadyEpicKitTests: XCTestCase {
  func testUnavailableSessionReturnsStructuredError() throws {
    let client = try ReadyEpicClient()
    XCTAssertThrowsError(try client.request("epic_verify_session", credentials: nil, options: Data("{}".utf8))) {
      XCTAssertEqual(($0 as? ReadyEpicError)?.code, "authentication_required")
    }
  }

  func testMalformedOptionsAndUnknownOperationsStayOffline() throws {
    let client = try ReadyEpicClient()
    XCTAssertThrowsError(try client.request("library", credentials: nil, options: Data("[]".utf8))) {
      XCTAssertEqual(($0 as? ReadyEpicError)?.code, "invalid_request")
    }
    XCTAssertThrowsError(try client.request("unexpected", credentials: nil, options: Data("{}".utf8))) {
      XCTAssertEqual(($0 as? ReadyEpicError)?.code, "unsupported_operation")
    }
    XCTAssertThrowsError(try client.request("library\0other", credentials: nil, options: Data("{}".utf8))) {
      XCTAssertEqual(($0 as? ReadyEpicError)?.code, "invalid_request")
    }
  }

  func testBrowserChallengeRemainsBoundAcrossSwiftJSONAndCancellation() throws {
    let client = try ReadyEpicClient()
    let profile = "11111111-2222-3333-4444-555555555555"
    let configuration = try JSONSerialization.data(withJSONObject: [
      "launcher": ["clientID": String(repeating: "i", count: 32),
                   "clientSecret": String(repeating: "s", count: 32)],
    ])
    let options = try JSONSerialization.data(withJSONObject: ["profileID": profile, "mode": "browser"])
    let data = try client.request("epic_auth_begin", credentials: nil, options: options,
                                  oauthConfiguration: configuration)
    let result = try XCTUnwrap(try JSONSerialization.jsonObject(with: data) as? [String: Any])
    var state = try XCTUnwrap(result["authState"] as? [String: Any])
    let code = String(repeating: "c", count: 32)
    let pending = try JSONSerialization.data(withJSONObject: [
      "authState": state, "code": code, "profileID": profile,
    ])
    XCTAssertThrowsError(try client.request("epic_auth_complete", credentials: nil, options: pending,
      oauthConfiguration: configuration, cancelled: { true })) {
      XCTAssertEqual(($0 as? ReadyEpicError)?.code, "cancelled")
    }

    let other = "11111111-2222-3333-4444-555555555556"
    state["profileID"] = other
    let tampered = try JSONSerialization.data(withJSONObject: [
      "authState": state, "code": code, "profileID": other,
    ])
    XCTAssertThrowsError(try client.request("epic_auth_complete", credentials: nil, options: tampered,
      oauthConfiguration: configuration, cancelled: { true })) {
      XCTAssertEqual(($0 as? ReadyEpicError)?.code, "invalid_auth_state")
    }
  }

}
