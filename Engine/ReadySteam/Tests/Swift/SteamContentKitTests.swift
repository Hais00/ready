// SPDX-License-Identifier: GPL-3.0-only

import Foundation
import XCTest
@testable import ReadySteamKit

final class SteamContentKitTests: XCTestCase {
    func testContentRequestRequiresAnAuthorizedDirectSession() async throws {
        let root = FileManager.default.temporaryDirectory.appendingPathComponent("ready-steam-kit-" + UUID().uuidString)
        try FileManager.default.createDirectory(at: root, withIntermediateDirectories: false)
        defer { try? FileManager.default.removeItem(at: root) }

        let runtime = try ReadySteamRuntime(configuration: RuntimeConfiguration(
            dataRootPath: root.path, transportMode: .direct, logLevel: .warn))
        let session = try ReadySteamClientSession(runtime: runtime, configuration: SessionConfiguration(
            profileUUID: UUID(), generationUUID: UUID()))
        let request = SteamContentRequest(plan: InstallPlanRequest(appID: 42, platform: .windows),
            expectedPlanFingerprint: String(repeating: "a", count: 64), steamID: 76561197960265729,
            target: root.appendingPathComponent("synthetic-target"), stateRoot: root, jobID: UUID(),
            mode: .install, targetIdentity: SteamContentIdentity(device: 1, inode: 2))
        do {
            _ = try await session.contentInstall(request) { _ in
                XCTFail("An offline session must never emit a content progress event.")
            }
            XCTFail("An offline session must never admit a Steam content request.")
        } catch let error as ReadySteamError {
            XCTAssertEqual(error.code, .notOnline)
        }
        await session.shutdown()
        XCTAssertFalse(FileManager.default.fileExists(atPath: request.target.path))
    }

    func testCancellingNativeRequestsWhileShutdownDrains() async throws {
        let root = FileManager.default.temporaryDirectory.appendingPathComponent("ready-steam-race-" + UUID().uuidString)
        try FileManager.default.createDirectory(at: root, withIntermediateDirectories: false)
        defer { try? FileManager.default.removeItem(at: root) }
        let runtime = try ReadySteamRuntime(configuration: RuntimeConfiguration(
            dataRootPath: root.path, transportMode: .direct, logLevel: .warn))

        for _ in 0..<4 {
            let session = try ReadySteamClientSession(runtime: runtime, configuration: SessionConfiguration(
                profileUUID: UUID(), generationUUID: UUID()))
            let request = SteamContentRequest(plan: InstallPlanRequest(appID: 42, platform: .windows),
                expectedPlanFingerprint: String(repeating: "a", count: 64), steamID: 76561197960265729,
                target: root.appendingPathComponent("synthetic-target"), stateRoot: root, jobID: UUID(),
                mode: .install, targetIdentity: SteamContentIdentity(device: 1, inode: 2))
            let calls = (0..<8).map { offset in
                Task {
                    do {
                        if offset.isMultiple(of: 2) {
                            _ = try await session.contentInstall(request)
                            XCTFail("An offline session must never admit a content request.")
                        } else {
                            try await session.goOffline()
                        }
                    } catch let error as ReadySteamError {
                        XCTAssertTrue([.notInitialized, .notOnline, .cancelled].contains(error.code))
                    } catch is CancellationError {
                        // This request was cancelled before being admitted.
                    } catch {
                        XCTFail("Unexpected request failure: \(error)")
                    }
                }
            }
            let closing = Task { await session.shutdown() }
            for call in calls { call.cancel() }
            for call in calls { await call.value }
            await closing.value
            XCTAssertFalse(FileManager.default.fileExists(atPath: request.target.path))
        }
    }
}
