// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import LauncherCore
import XCTest
@testable import ReadyLauncher

final class ReadyEpicDownloadsTests: XCTestCase {
  func testRecoveryBindsAnExistingLauncherAndDoesNotPersistAFileList() throws {
    let digest = String(repeating: "d", count: 64)
    let proof: [String: Any] = ["launcherRelativePath": "Bin/Publisher.exe", "launcherSHA256": digest,
      "installationFingerprint": String(repeating: "2", count: 64), "requiredChunkBytes": UInt64(5_000_000_000),
      "reusedInstalledBytes": UInt64(35_000_000_000), "matchedFiles": UInt64(1100), "differentFiles": UInt64(12),
      "missingFiles": UInt64(2), "differences": [["path": "local.txt"]]]
    let saved = try JSONSerialization.data(withJSONObject: proof)
    let read = try XCTUnwrap(try JSONSerialization.jsonObject(with: saved) as? [String: Any])
    let recovery = try XCTUnwrap(ReadyEpicRecovery(read))
    var variant = GameVariant(id: "win", platform: .windows, architecture: .x86_64,
      executable: "/Games/Example/Bin/Publisher.exe", installationRoot: "/Games/Example", installed: true)
    XCTAssertNil(ReadyEpicRecovery.source(variant))
    variant.antiCheat = InstallationAntiCheat(providers: [.easyAntiCheat], scanComplete: true, protectedBootstrap: true,
      linuxX64Launcher: "Bin/Publisher.exe", linuxX64LauncherSHA256: digest)
    XCTAssertTrue(recovery.describes(variant))
    XCTAssertEqual(recovery.transfer, 5_000_000_000)
    XCTAssertEqual(Set(recovery.proof.keys), ["launcherRelativePath", "launcherSHA256", "installationFingerprint"])
    variant.executable = "/Games/Example/Bin/Other.exe"
    XCTAssertFalse(recovery.describes(variant))
    for value in ["/Bin/Publisher.exe", "../Bin/Publisher.exe", "Bin/../Publisher.exe", "Bin//Publisher.exe"] {
      var unsafe = read
      unsafe["launcherRelativePath"] = value
      XCTAssertNil(ReadyEpicRecovery(unsafe))
    }
    var changed = read
    changed["installationFingerprint"] = "invalid"
    XCTAssertNil(ReadyEpicRecovery(changed))
  }

  func testMissingTargetRequiresMatchingPrivatePublicationJournal() throws {
    let parent = FileManager.default.temporaryDirectory.resolvingSymlinksInPath()
      .appendingPathComponent(UUID().uuidString)
    try FileManager.default.createDirectory(at: parent, withIntermediateDirectories: false)
    defer { try? FileManager.default.removeItem(at: parent) }
    let missing = parent.appendingPathComponent("Game")
    let path = try XCTUnwrap(ReadyEpicDownloadRuntime.physicalPath(parent.path)) + "/Game"
    let job = UUID().uuidString, account = String(repeating: "a", count: 64)
    let hash = String(repeating: "b", count: 64)
    let engine = ["accountDigest": account, "manifestSHA256": hash, "jobID": job]
    var journal: [String: Any] = ["jobID": job, "accountDigest": account,
      "record": ["install_path": path, "manifestSHA256": hash]]
    func allowed() -> Bool {
      ReadyEpicDownloadRuntime.pendingPublication(journal, selected: path, engine: engine, job: job)
    }
    XCTAssertTrue(allowed())
    journal["jobID"] = UUID().uuidString
    XCTAssertFalse(allowed())
    journal["jobID"] = job
    journal["accountDigest"] = "other"
    XCTAssertFalse(allowed())
    journal["accountDigest"] = account
    try FileManager.default.createSymbolicLink(at: missing, withDestinationURL: parent.appendingPathComponent("missing"))
    XCTAssertFalse(allowed())
  }

  func testQueueRestoresOfflineAndRejectsAnAccountChange() throws {
    let root = FileManager.default.temporaryDirectory.resolvingSymlinksInPath()
      .appendingPathComponent("ready-epic-queue-" + UUID().uuidString)
    defer { try? FileManager.default.removeItem(at: root) }
    let paths = LauncherPaths(root: root)
    try paths.prepare()
    let repository = StorageLibraryRepository(paths: paths)
    let profile = UUID(), nativeLibrary = try repository.ensureStandardLibrary()
    let reservation = try repository.reserve(libraryID: nativeLibrary.id, store: .epic, gameID: "QueueFixture",
      platform: .windows, bytes: 4096, profileID: profile, nativeEpicQueue: true)
    let directory = try repository.installationURL(for: reservation)
    let owner = "epic-queue-fixture-owner"
    let ownerData = try JSONSerialization.data(withJSONObject: ["account_id": owner])
    let otherData = try JSONSerialization.data(withJSONObject: ["account_id": "epic-queue-fixture-other"])
    let plan: [String: Any] = ["verified": true, "gameID": "QueueFixture", "platform": "windows",
      "buildVersion": "FixtureBuild", "manifestSHA256": String(repeating: "a", count: 64),
      "installedBytes": UInt64(1024), "requiredBytes": UInt64(4096),
      "accountDigest": ReadyEpicDownloadRuntime.digest(owner)]
    let input: [String: Any] = ["gameID": "QueueFixture", "platform": "windows", "variantID": "windows",
      "installDir": directory.path, "storageReservationID": reservation.id.uuidString,
      "expectedInstallPlan": plan]

    func request(_ operation: String, data: Data? = nil, options: [String: Any] = [:],
                 payload: ReadyEpicDownloadRuntime.NativeRequest? = nil) throws -> [String: Any] {
      try ReadyEpicDownloadRuntime.request(operation: operation, dataRoot: root, profile: profile,
        credentials: data, options: options, canceled: { false },
        requestNative: payload ?? { _, _, _, _ in
          XCTFail("Offline or foreign-account operation invoked the Epic payload engine")
          return [:]
        }, emit: { _ in })
    }
    var unapproved = input
    var withoutConfirmation = plan
    withoutConfirmation["classicRecovery"] = ["launcherRelativePath": "Bin/Entry.exe"]
    unapproved["expectedInstallPlan"] = withoutConfirmation
    unapproved["previousVersion"] = "older"
    XCTAssertThrowsError(try request("download_prepare", data: ownerData, options: unapproved)) {
      XCTAssertEqual(($0 as? ReadyEpicDownloadRuntime.Failure)?.code, "invalid_install_plan")
    }
    let empty = try XCTUnwrap(try request("download_list")["jobs"] as? [[String: Any]])
    XCTAssertTrue(empty.isEmpty)
    let queued = try XCTUnwrap(try request("download_prepare", data: ownerData, options: input)["job"] as? [String: Any])
    let duplicate = try XCTUnwrap(try request("download_prepare", data: ownerData, options: input)["job"] as? [String: Any])
    let id = try XCTUnwrap(queued["jobID"] as? String)
    XCTAssertEqual(duplicate["jobID"] as? String, id)
    XCTAssertNil(queued["options"])
    try repository.attachJob(reservationID: reservation.id, jobID: id)

    let listed = try XCTUnwrap(try request("download_list")["jobs"] as? [[String: Any]])
    XCTAssertEqual(listed.map { $0["jobID"] as? String }, [id])
    let rejected = try XCTUnwrap(try request("download_run", data: otherData, options: ["jobID": id])["job"] as? [String: Any])
    XCTAssertEqual(rejected["state"] as? String, "authorization_required")
    let paused = try XCTUnwrap(try request("download_control", options: ["jobID": id, "action": "pause"])["job"] as? [String: Any])
    XCTAssertEqual(paused["state"] as? String, "paused")
    _ = try request("download_control", options: ["jobID": id, "action": "resume"])
    let variant: [String: Any] = ["id": "windows", "platform": "windows", "installed": true]
    let completed = try XCTUnwrap(try request("download_run", data: ownerData, options: ["jobID": id], payload: {
      operation, options, report, cancel in
      XCTAssertEqual(operation, "epic_payload_install")
      XCTAssertEqual(options["manifestSHA256"] as? String, String(repeating: "a", count: 64))
      XCTAssertEqual((options["targetIdentity"] as? [UInt64])?.count, 2)
      XCTAssertEqual(cancel?(), false)
      report?(["bytesCompleted": UInt64(1024), "bytesTotal": UInt64(1024), "networkBytesReceived": UInt64(512)])
      return ["installedVariant": variant]
    })["job"] as? [String: Any])
    XCTAssertEqual(completed["state"] as? String, "completed")
    XCTAssertEqual(completed["downloadComplete"] as? Bool, true)
  }

  func testCancellingEpicUpdateKeepsTheInstalledEditionRegistered() throws {
    let root = FileManager.default.temporaryDirectory.resolvingSymlinksInPath()
      .appendingPathComponent("ready-epic-reservation-" + UUID().uuidString)
    defer { try? FileManager.default.removeItem(at: root) }
    let paths = LauncherPaths(root: root)
    try paths.prepare()
    let repository = StorageLibraryRepository(paths: paths)
    let library = try repository.ensureStandardLibrary()
    let target = URL(fileURLWithPath: library.rootPath).appendingPathComponent("Owned")
    try FileManager.default.createDirectory(at: target, withIntermediateDirectories: false)
    let profile = UUID()
    let installed = try repository.adopt(libraryID: library.id, store: .epic, gameID: "UpdateFixture",
      platform: .windows, directory: target)
    let update = try repository.reserveEpicUpdate(gameID: "UpdateFixture", platform: .windows,
      root: target, bytes: 4096, profileID: profile)
    XCTAssertEqual(try repository.load().installations.first?.state, .installed)
    try repository.reconcile(activeJobIDs: [], releaseUnattached: true, profileID: profile, nativeEpicQueue: false)
    XCTAssertTrue(try repository.load().reservations.contains(where: { $0.id == update.id }))
    try repository.release(reservationID: update.id)
    let final = try repository.load()
    XCTAssertEqual(final.installations.first?.id, installed.id)
    XCTAssertEqual(final.installations.first?.state, .installed)
    XCTAssertTrue(final.reservations.isEmpty)
  }
}
