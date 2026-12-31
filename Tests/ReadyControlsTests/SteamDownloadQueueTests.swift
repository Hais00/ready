// SPDX-License-Identifier: GPL-3.0-only
import Darwin
import Foundation
import LauncherCore
import XCTest
@testable import ReadyLauncher

private typealias Document = [String: Any]
private let pin = "af43523ecd0f43f73042eba6d30aa5087820a2ebbe95eea85905b9c7544809ca"
private let newerPin = "796f023077e1c68d376043c39bb411a260e6a27f0ede141efc5f354ff1e74776"
private let manifest = "5678899123445555666"
private let secondManifest = "18446744073709551614"

private func data(_ raw: Document) throws -> Data {
  try JSONSerialization.data(withJSONObject: raw, options: [.sortedKeys])
}
private func dictionary(_ payload: Data) throws -> Document {
  try XCTUnwrap(try JSONSerialization.jsonObject(with: payload) as? Document)
}
private func identity(_ url: URL) throws -> [UInt64] {
  var item = stat()
  guard lstat(url.path, &item) == 0 else { throw SteamQueue.storage }
  return [UInt64(UInt32(bitPattern: item.st_dev)), UInt64(item.st_ino)]
}

private struct Fixture {
  let profile = UUID()
  let owner: SteamTransferAccount
  let root: URL
  let storage: StorageLibraryRepository
  let reservation: StorageReservation
  let folder: URL
  let ledger: SteamQueue
  let library: StorageLibraryRecord

  init() throws {
    let standardPath = try XCTUnwrap(NativeDownloadQueueFiles.physicalPath(FileManager.default.temporaryDirectory.path))
    root = URL(fileURLWithPath: standardPath, isDirectory: true)
      .appendingPathComponent("ready-steam-queue-" + UUID().uuidString)
    let paths = LauncherPaths(root: root)
    try paths.prepare()
    storage = StorageLibraryRepository(paths: paths)
    library = try storage.ensureStandardLibrary()
    reservation = try storage.reserve(libraryID: library.id, store: .steam, gameID: "42",
      platform: .windows, bytes: 1024, profileID: profile, nativeSteamQueue: true)
    folder = try storage.installationURL(for: reservation)
    owner = .init(profile: profile, generation: UUID(), steamID: 76561197960265770)
    ledger = SteamQueue(root: root, profile: profile)
  }

  var queue: URL {
    root.appendingPathComponent("Profiles/\(profile.uuidString.lowercased())/Stores/steam/NativeDownloadQueue")
  }
  var receipt: URL {
    root.appendingPathComponent("Profiles/\(profile.uuidString.lowercased())/Stores/steam/NativeContent/42/windows/installed.json")
  }
  var other: SteamTransferAccount { .init(profile: profile, generation: UUID(), steamID: owner.steamID + 1) }

  func purge() { try? FileManager.default.removeItem(at: root) }

  func plan(new: Bool = false) -> Document {
    ["appID": 42, "platform": "windows", "branch": "public", "language": "english", "architecture": "64",
      "verified": true, "status": "available", "source": "steam_pics", "basis": "selected_depot_payload_totals",
      "installedBytes": 1024, "downloadBytes": 512, "requiredBytes": 1024, "selectedDepotCount": 1,
      "selectedDepots": [["depotID": 7, "sourceAppID": 42, "manifestID": UInt64(new ? secondManifest : manifest)!,
                           "downloadBytes": 512, "installedBytes": 1024] as Document],
      "fingerprint": new ? newerPin : pin, "accountDigest": owner.digest,
      "calculatedAt": ISO8601DateFormatter().string(from: Date())]
  }
  func options() -> Document {
    ["gameID": "42", "platform": "windows", "variantID": "win64", "installDir": folder.path,
      "storageReservationID": reservation.id.uuidString, "expectedInstallPlan": plan(),
      "metadata": ["unrelated": "not-persisted"]]
  }
  func prepare(bind: Bool = true) async throws -> UUID {
    let output = try dictionary(await ledger.prepare(options: data(options()), account: owner))
    let id = try XCTUnwrap((output["jobID"] as? String).flatMap(UUID.init(uuidString:)))
    if bind { try storage.attachJob(reservationID: reservation.id, jobID: id.uuidString.lowercased()) }
    return id
  }
  func control(_ id: UUID, _ action: String, _ reason: String = "manual") async throws -> Document {
    try dictionary(await ledger.control(id, options: data(["action": action, "reason": reason])))
  }
  func status(_ id: UUID) async throws -> Document {
    try dictionary(await ledger.status(id))
  }
  func publishPathForCheck(_ bytes: Data) throws -> String {
    let v = try XCTUnwrap(try dictionary(bytes)["installedVariant"] as? Document)
    return try JSONDecoder().decode(GameVariant.self, from: data(v)).installationDirectory().path
  }
  func publish(_ id: UUID) throws -> Data {
    let executable = folder.appendingPathComponent("Launcher.exe")
    try Data("test".utf8).write(to: executable)
    let variant = GameVariant(id: "win64", platform: .windows, architecture: .x86_64, executable: executable.path,
                             workingDirectory: folder.path, installationRoot: folder.path, installed: true)
    let installed = try dictionary(JSONEncoder().encode(variant))
    let result: Document = ["manifestFingerprint": pin, "manifests": ["7": manifest], "targetIdentity": try identity(folder),
                            "downloadComplete": true, "verification": "verified", "networkBytesReceived": 505,
                            "installedVariant": installed, "launchCandidates": [installed], "launchSelectionRequired": false]
    let receiptData: Document = ["schema": 1, "profileID": profile.uuidString.lowercased(), "appID": 42,
      "steamID": String(owner.steamID), "platform": "windows", "jobID": id.uuidString.lowercased(),
      "targetIdentity": try identity(folder), "installDir": folder.path, "manifestFingerprint": pin,
      "manifests": ["7": manifest], "result": result]
    try FileManager.default.createDirectory(at: receipt.deletingLastPathComponent(), withIntermediateDirectories: true,
                                            attributes: [.posixPermissions: 0o700])
    try AtomicFile.writePrivate(data(receiptData), to: receipt)
    return try data(result)
  }
}

final class SteamDownloadQueueTests: XCTestCase {
  func testDigestUsesSteamDepotOrderAndUInt64WithoutFloatingPoint() throws {
    let f = try Fixture()
    defer { f.purge() }
    let item = try SteamQueuePlan(try dictionary(data(f.plan(new: true))), app: 42, platform: "windows", account: f.owner)
    XCTAssertEqual(item.manifests, ["7": secondManifest])
    XCTAssertEqual(item.fingerprint, newerPin)
    for (field, invalid) in ["appID": 43, "branch": "beta", "platform": "macOS", "verified": 1,
                             "selectedDepotCount": true, "requiredBytes": 5, "downloadBytes": 511,
                             "calculatedAt": "2021-06-11T12:15:00Z", "fingerprint": String(repeating: "a", count: 64),
                             "accountDigest": f.other.digest] as Document {
      var plan = f.plan()
      plan[field] = invalid
      XCTAssertThrowsError(try SteamQueuePlan(plan, app: 42, platform: "windows", account: f.owner), field)
    }
  }

  func testDurableListIsIdempotentAndReservationCannotBeRebound() async throws {
    let f = try Fixture()
    defer { f.purge() }
    let id = try await f.prepare()
    let again = try await f.prepare(bind: false)
    XCTAssertEqual(again, id)
    let restored = SteamQueue(root: f.root, profile: f.profile)
    let output = try dictionary(await restored.list())
    let list = try XCTUnwrap(output["jobs"] as? [Document])
    XCTAssertEqual(list.count, 1)
    XCTAssertEqual(list.first?["state"] as? String, "queued")
    let persisted = try String(contentsOf: NativeDownloadQueueFiles.jobFile(f.queue, id), encoding: .utf8)
    XCTAssertFalse(persisted.contains("not-persisted"))
    XCTAssertFalse(persisted.contains(String(f.owner.steamID)))
    XCTAssertFalse(persisted.contains("refresh_token"))
    let mismatch = try await restored.begin(id, account: f.other, resolve: false)
    XCTAssertNil(mismatch.work)
    XCTAssertEqual(try dictionary(mismatch.initial)["state"] as? String, "authorization_required")
    let other = SteamQueue(root: f.root, profile: UUID())
    do {
      _ = try await other.status(id)
      XCTFail("Another profile observed a Steam job")
    } catch {}
  }

  func testUnboundJobCannotUseAReservationOrStartAnInstall() async throws {
    let f = try Fixture()
    defer { f.purge() }
    let id = try await f.prepare(bind: false)
    let admission = try await f.ledger.begin(id, account: f.owner, resolve: false)
    XCTAssertNil(admission.work)
    XCTAssertEqual(try dictionary(admission.initial)["errorCode"] as? String, "invalid_storage_reservation")
  }

  func testOnlyMatchingJournalCanRecoverMissingTargetBetweenMoves() async throws {
    let f = try Fixture()
    defer { f.purge() }
    let id = try await f.prepare()
    let job = try await f.status(id)
    let prior = try identity(f.folder)
    let parent = f.folder.deletingLastPathComponent()
    let replacement: [UInt64] = [prior[0], prior[1] + 1]
    let receipt: Document = ["schema": 1, "jobID": id.uuidString.lowercased(), "profileID": f.profile.uuidString.lowercased(),
      "appID": 42, "steamID": String(f.owner.steamID), "platform": "windows", "installDir": f.folder.path,
      "manifestFingerprint": pin, "targetIdentity": replacement]
    var journal: Document = ["previousFingerprint": "", "original": prior, "parent": try identity(parent),
      "replacement": replacement, "method": "exclusive", "receipt": receipt, "volumeUUID": f.library.volumeUUID ?? ""]
    func accepted() -> Bool { SteamQueue.canRecover(job: job, id: id, journal: journal, volume: f.library.volumeUUID) }
    XCTAssertFalse(accepted())
    try FileManager.default.moveItem(at: f.folder, to: parent.appendingPathComponent("displaced"))
    XCTAssertTrue(accepted())
    for (key, wrong) in ["appID": 9, "jobID": UUID().uuidString, "profileID": UUID().uuidString,
                         "steamID": String(f.other.steamID), "installDir": parent.path, "manifestFingerprint": newerPin] as Document {
      var edited = receipt
      edited[key] = wrong
      journal["receipt"] = edited
      XCTAssertFalse(accepted(), key)
    }
    journal["receipt"] = receipt
    journal["method"] = "swap"
    XCTAssertFalse(accepted())
    journal["method"] = "exclusive"
    journal["parent"] = replacement
    XCTAssertFalse(accepted())
  }

  func testResumeVerifiesSavedBytesWithoutResettingTheProgressBar() async throws {
    let f = try Fixture()
    defer { f.purge() }
    let id = try await f.prepare()
    do {
      let active = try await f.ledger.begin(id, account: f.owner, resolve: false)
      _ = try await f.ledger.progress(id, attempt: active.attempt,
        counts: .init(phase: "downloading", completed: 512, total: 1024, network: 256))
      _ = try await f.control(id, "pause")
      _ = try await f.ledger.finish(active, result: .failure(CancellationError()))
    }
    _ = try await f.control(id, "resume")
    let resumed = try await f.ledger.begin(id, account: f.owner, resolve: false)
    let replay = try await f.ledger.progress(id, attempt: resumed.attempt,
      counts: .init(phase: "downloading", completed: 16, total: 1024, network: 0))
    let snapshot = try dictionary(XCTUnwrap(replay))
    XCTAssertEqual(snapshot["state"] as? String, "verifying")
    XCTAssertEqual(snapshot["fraction"] as? Double, 0.5)
    let repair = try await f.ledger.progress(id, attempt: resumed.attempt,
      counts: .init(phase: "downloading", completed: 256, total: 1024, network: 32))
    let repaired = try dictionary(XCTUnwrap(repair))
    XCTAssertEqual(repaired["state"] as? String, "downloading")
    XCTAssertEqual(repaired["fraction"] as? Double, 0.25)
    withExtendedLifetime(resumed) {}
  }

  func testPauseWinsAgainstAutomaticResumeAndContendingWorker() async throws {
    let f = try Fixture()
    defer { f.purge() }
    let id = try await f.prepare()
    let admission = try await f.ledger.begin(id, account: f.owner, resolve: false)
    XCTAssertEqual(admission.work?.fingerprint, pin)
    XCTAssertEqual(admission.work?.mode, .install)
    let other = SteamQueue(root: f.root, profile: f.profile)
    let first = try dictionary(await other.status(id))
    XCTAssertEqual(first["state"] as? String, "preparing")
    do {
      _ = try await other.begin(id, account: f.owner, resolve: false)
      XCTFail("A second worker acquired the live job")
    } catch { XCTAssertEqual((error as? NativeDownloadQueueFiles.Failure)?.code, "download_busy") }
    let progress = try await f.ledger.progress(id, attempt: 1,
      counts: .init(phase: "downloading", completed: 512, total: 1024, network: 256))
    XCTAssertEqual(try dictionary(XCTUnwrap(progress))["fraction"] as? Double, 0.5)
    let paused = try await f.control(id, "pause")
    XCTAssertEqual(paused["state"] as? String, "pausing")
    _ = try await f.control(id, "pause", "policy")
    let final = try dictionary(await f.ledger.finish(admission, result: .failure(CancellationError())))
    XCTAssertEqual(final["state"] as? String, "paused")
    XCTAssertEqual(final["pauseReason"] as? String, "manual")
    let automatic = try await f.control(id, "resume", "automatic")
    XCTAssertEqual(automatic["state"] as? String, "paused")
    let cancelled = try await f.control(id, "cancel")
    XCTAssertEqual(cancelled["state"] as? String, "cancelled")
    let retry = try await f.control(id, "retry")
    XCTAssertEqual(retry["state"] as? String, "cancelled")
  }

  func testCrashRecoveryDoesNotReclassifyLiveTransfersAndRejectsSymlinks() async throws {
    let f = try Fixture()
    defer { f.purge() }
    let id = try await f.prepare()
    do {
      let live = try await f.ledger.begin(id, account: f.owner, resolve: false)
      XCTAssertNotNil(live.work)
    }
    let recovered = try await f.status(id)
    XCTAssertEqual(recovered["state"] as? String, "interrupted")
    _ = try await f.control(id, "resume", "automatic")
    let file = NativeDownloadQueueFiles.jobFile(f.queue, id)
    let moved = file.deletingLastPathComponent().appendingPathComponent("another.state")
    try FileManager.default.moveItem(at: file, to: moved)
    try FileManager.default.createSymbolicLink(at: file, withDestinationURL: moved)
    do {
      _ = try await f.ledger.list()
      XCTFail("Restoration followed a link")
    } catch {}
  }

  func testCompletionRequiresNativeReceiptAndExactManifests() async throws {
    let f = try Fixture()
    defer { f.purge() }
    let id = try await f.prepare()
    let started = try await f.ledger.begin(id, account: f.owner, resolve: false)
    let payload = try f.publish(id)
    var result = try dictionary(payload)
    result["manifests"] = ["7": secondManifest]
    let outcome = try dictionary(await f.ledger.finish(started, result: .success(data(result))))
    XCTAssertEqual(outcome["state"] as? String, "failed")
    XCTAssertNil(outcome["installedVariant"])
    XCTAssertFalse(outcome["retryable"] as? Bool ?? true)
  }

  func testUpdateReservesLocalExtrasAndKeepsPriorVersionWhenCancelled() async throws {
    let f = try Fixture()
    defer { f.purge() }
    let id = try await f.prepare()
    let admission = try await f.ledger.begin(id, account: f.owner, resolve: false)
    XCTAssertNotNil(admission.work)
    let payload = try f.publish(id)
    XCTAssertEqual(NativeDownloadQueueFiles.physicalPath(f.receipt.path), f.receipt.path)
    XCTAssertEqual(NativeDownloadQueueFiles.physicalPath(f.folder.path), f.folder.path)
    XCTAssertEqual(NativeDownloadQueueFiles.physicalPath(try f.publishPathForCheck(payload)), f.folder.path)
    let stored = try NativeDownloadQueueFiles.read(f.receipt)
    XCTAssertEqual(stored["targetIdentity"] as? [UInt64], try identity(f.folder))
    XCTAssertEqual(SteamQueue.installedFingerprint(root: f.root, account: f.owner, gameID: "42",
      platform: "windows", target: f.folder.path), pin)
    let result = try dictionary(await f.ledger.finish(admission, result: .success(payload)))
    XCTAssertEqual(result["state"] as? String, "completed", (result["errorCode"] as? String) ?? "no reason")
    XCTAssertEqual(result["networkBytesReceived"] as? UInt64, 505)
    XCTAssertEqual(result["fraction"] as? Double, 1)
    try f.storage.markInstalled(reservationID: f.reservation.id)
    XCTAssertThrowsError(try f.storage.reserve(libraryID: f.library.id, store: .steam, gameID: "42",
      platform: .windows, bytes: 1024, profileID: f.profile, nativeSteamQueue: true))
    let update = try f.storage.reserveSteamUpdate(gameID: "42", platform: .windows, root: f.folder, bytes: 1536, profileID: f.profile)
    var args = f.options(), plan = f.plan(new: true)
    plan["extraBytes"] = 512
    args["previousVersion"] = pin
    args["storageReservationID"] = update.id.uuidString
    args["expectedInstallPlan"] = plan
    let current = try dictionary(await f.ledger.prepare(options: data(args), account: f.owner))
    let job = try XCTUnwrap(ReadyDownloadJob(current))
    XCTAssertEqual(job.raw["updateAccountDigest"] as? String, f.owner.digest)
    let scope = ReadySteamUpdates.Scope(root: f.root, account: f.owner)
    let policy = scope.permits(job, automatic: true)
    let off = scope.permits(job, automatic: false)
    let foreign = ReadySteamUpdates.Scope(root: f.root, account: f.other).permits(job, automatic: true)
    XCTAssertTrue(policy)
    XCTAssertFalse(off)
    XCTAssertFalse(foreign)
    try f.storage.attachJob(reservationID: update.id, jobID: job.id)
    let uid = try XCTUnwrap(UUID(uuidString: job.id))
    let next = try await f.ledger.begin(uid, account: f.owner, resolve: false)
    XCTAssertEqual(next.work?.mode, .update)
    XCTAssertEqual(next.work?.bytes, 1536)
    XCTAssertEqual(next.work?.previousFingerprint, pin)
    _ = try await f.control(uid, "cancel")
    _ = try await f.ledger.finish(next, result: .failure(CancellationError()))
    try f.storage.release(reservationID: update.id)
    XCTAssertTrue(try f.storage.load().reservations.isEmpty)
    XCTAssertEqual(try f.storage.load().installations.first?.state, .installed)
    XCTAssertEqual(SteamQueue.installedFingerprint(root: f.root, account: f.owner, gameID: "42",
      platform: "windows", target: f.folder.path), pin)
    XCTAssertNil(SteamQueue.installedFingerprint(root: f.root, account: f.other, gameID: "42",
      platform: "windows", target: f.folder.path))
  }

  func testInactiveSteamQueueNeverLosesTheReservation() throws {
    let f = try Fixture()
    defer { f.purge() }
    let legacy = try f.storage.reserve(libraryID: f.library.id, store: .steam, gameID: "43",
      platform: .windows, bytes: 512, profileID: f.profile)
    try f.storage.reconcile(activeJobIDs: [], releaseUnattached: true, profileID: f.profile, nativeSteamQueue: false)
    XCTAssertEqual(try f.storage.load().reservations.map(\.id), [f.reservation.id])
    XCTAssertNotEqual(legacy.id, f.reservation.id)
    try f.storage.reconcile(activeJobIDs: [], releaseUnattached: true, profileID: f.profile, nativeSteamQueue: true)
    XCTAssertTrue(try f.storage.load().reservations.isEmpty)
  }
}

@MainActor
private final class TestTransferSession: SteamTransferSession {
  var transferAccount: SteamTransferAccount?
  var work = [SteamTransfer]()
  var fixture: Fixture
  var began: (() -> Void)?
  var changeOwner = false
  var stopBeforePublish = false

  init(_ fixture: Fixture) {
    self.fixture = fixture
    transferAccount = fixture.owner
  }

  func transfer(_ request: SteamTransfer, progress: @escaping @Sendable (SteamTransfer.Progress) -> Void) async throws -> Data {
    work.append(request)
    progress(.init(phase: "downloading", completed: 128, total: 1024, network: 64))
    began?()
    if stopBeforePublish {
      // Only a test guard. The pause callback cancels this await.
      try await Task.sleep(nanoseconds: 15_000_000_000)
      throw SteamQueue.invalid
    }
    if changeOwner { transferAccount = fixture.other }
    return try fixture.publish(request.jobID)
  }
}

extension SteamDownloadQueueTests {
  @MainActor
  func testProviderRequiresLiveOwnerBeforePublishingAndReplaysItsJob() async throws {
    let f = try Fixture()
    defer { f.purge() }
    let api = TestTransferSession(f)
    let provider = ReadySteamNativeDownloadProvider(root: f.root, profile: f.profile, session: api)

    func call(_ submit: (@escaping ReadySteamNativeDownloadProvider.Event) -> Void) async -> Document {
      await withCheckedContinuation { reply in
        submit { event in
          if ["result", "error"].contains(event["type"] as? String ?? "") { reply.resume(returning: event) }
        }
      }
    }

    var request = f.options()
    request.removeValue(forKey: "expectedInstallPlan")
    let missing = await call { provider.requestPrepare(profile: f.profile, options: request, event: $0) }
    XCTAssertEqual(missing["type"] as? String, "error")
    let prepare = await call { provider.requestPrepare(profile: f.profile, options: f.options(), event: $0) }
    let job = try XCTUnwrap(prepare["job"] as? Document)
    let id = try XCTUnwrap(job["jobID"] as? String)
    let options = ["jobID": id]
    try f.storage.attachJob(reservationID: f.reservation.id, jobID: id)

    api.changeOwner = true
    let blocked = await call { _ = provider.requestRun(profile: f.profile, options: options, event: $0) }
    XCTAssertEqual((blocked["job"] as? Document)?["state"] as? String, "authorization_required")
    XCTAssertNil((blocked["job"] as? Document)?["installedVariant"])
    let wrong = await call { provider.requestStatus(profile: UUID(), options: options, event: $0) }
    XCTAssertEqual(wrong["type"] as? String, "error")

    api.changeOwner = false
    api.transferAccount = f.owner
    let resume = await call { provider.requestControl(profile: f.profile, options: ["jobID": id, "action": "resume"], event: $0) }
    XCTAssertEqual((resume["job"] as? Document)?["state"] as? String, "queued")
    let completed = await call { _ = provider.requestRun(profile: f.profile, options: options, event: $0) }
    XCTAssertEqual((completed["job"] as? Document)?["state"] as? String, "completed")
    XCTAssertEqual(api.work.map(\.jobID), [UUID(uuidString: id)!, UUID(uuidString: id)!])
    api.transferAccount = nil
    let list = await call { provider.requestList(profile: f.profile, event: $0) }
    XCTAssertEqual((list["jobs"] as? [Document])?.count, 1)
    let status = await call { provider.requestStatus(profile: f.profile, options: options, event: $0) }
    XCTAssertEqual((status["job"] as? Document)?["downloadComplete"] as? Bool, true)
  }

  @MainActor
  func testProviderPauseStopsTheTransferAndReleasesItsLease() async throws {
    let f = try Fixture()
    defer { f.purge() }
    let api = TestTransferSession(f)
    let provider = ReadySteamNativeDownloadProvider(root: f.root, profile: f.profile, session: api)
    let id = try await f.prepare()
    let options = ["jobID": id.uuidString.lowercased()]
    let completed = expectation(description: "Terminal delivered after cancellation")
    let stopped = expectation(description: "Pause is acknowledged")
    api.stopBeforePublish = true
    api.began = { [weak provider] in
      provider?.requestControl(profile: f.profile, options: ["jobID": id.uuidString.lowercased(), "action": "pause"]) { event in
        XCTAssertEqual((event["job"] as? Document)?["state"] as? String, "pausing")
        stopped.fulfill()
      }
    }
    _ = provider.requestRun(profile: f.profile, options: options) { event in
      guard event["type"] as? String != "progress" else { return }
      XCTAssertEqual((event["job"] as? Document)?["state"] as? String, "paused")
      completed.fulfill()
    }
    await fulfillment(of: [stopped, completed], timeout: 10, enforceOrder: true)
    let status = try await f.status(id)
    XCTAssertEqual(status["pauseReason"] as? String, "manual")
    XCTAssertFalse(FileManager.default.fileExists(atPath: f.receipt.path))
  }
}
