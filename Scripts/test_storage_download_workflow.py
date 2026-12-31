#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Verify first-use storage, reservation attachment, and the shared Ready queue."""
from pathlib import Path
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[1]
DOWNLOADS = ROOT / "Sources/ReadyLauncher/Downloads"
FIXTURE = r'''
import Foundation
import LauncherCore

final class StoreClient {
  var jobs = [String: [String: Any]]()
  var ran = [Store]()
  var deniedSteam = true
  let registry: StorageLibraryRepository

  init(registry: StorageLibraryRepository) { self.registry = registry }

  @discardableResult func request(operation: String, store: Store, profile: UUID,
    options: [String: Any] = [:], event: @escaping ([String: Any]) -> Void) -> UUID {
    let request = UUID()
    DispatchQueue.main.async {
      switch operation {
      case "download_list":
        event(["type": "result", "jobs": []])
      case "download_prepare":
        let jobID = UUID().uuidString
        let job: [String: Any] = [
          "jobID": jobID, "profileID": profile.uuidString, "store": store.rawValue,
          "gameID": options["gameID"]!, "platform": options["platform"]!, "variantID": options["variantID"]!,
          "installDir": options["installDir"]!, "storageReservationID": options["storageReservationID"]!,
          "state": "queued", "sequence": 0,
          "createdAt": Double(self.jobs.count), "desiredState": "run",
        ]
        self.jobs[jobID] = job
        event(["type": "result", "job": job])
      case "download_run":
        let jobID = options["jobID"] as! String
        var job = self.jobs[jobID]!
        let registry = try! self.registry.load()
        let reservation = registry.reservations.first { $0.jobID == jobID }!
        let installation = registry.installations.first { $0.id == reservation.installationID }!
        precondition(installation.store == store && installation.platform.rawValue == job["platform"] as? String)
        self.ran.append(store)
        if store == .steam, self.deniedSteam {
          job["state"] = "authorization_required"
          job["errorCode"] = "authentication_required"
        } else {
          job["state"] = "completed"
          job["downloadComplete"] = true
          job["installedVariant"] = ["installed": true]
        }
        job["sequence"] = (job["sequence"] as! Int) + 1
        self.jobs[jobID] = job
        event(["type": "result", "job": job])
      case "download_status":
        event(["type": "result", "job": self.jobs[options["jobID"] as! String]!])
      case "download_control":
        let id = options["jobID"] as! String
        self.jobs[id]!["state"] = "queued"
        self.jobs[id]!["sequence"] = (self.jobs[id]!["sequence"] as! Int) + 1
        event(["type": "result", "job": self.jobs[id]!])
      default: fatalError(operation)
      }
    }
    return request
  }

  func cancel(_ id: UUID) {}
}

@MainActor final class AppDelegate {
  let storageLibraries: StorageLibraryRepository
  let storageWork = DispatchQueue(label: "ready.synthetic.storage")
  let activeOtherStorageJobs = Set<String>()
  init(libraries: StorageLibraryRepository) { storageLibraries = libraries }
}

@main struct Check {
  @MainActor static func wait(_ condition: () -> Bool) async {
    for _ in 0..<600 {
      if condition() { return }
      try? await Task.sleep(nanoseconds: 10_000_000)
    }
    fatalError("The expected queue condition did not arrive")
  }

  @MainActor static func main() async throws {
    let fixture = URL(fileURLWithPath: CommandLine.arguments[1]).resolvingSymlinksInPath()
    let state = fixture.appendingPathComponent("ready")
    let paths = LauncherPaths(root: state)
    try paths.prepare()
    let registry = StorageLibraryRepository(paths: paths)
    let initial = try registry.installationLibraries()
    precondition(initial.count == 1 && initial[0].isStandard && initial[0].isDefault)
    let standard = initial[0].library
    let reopened = try StorageLibraryRepository(paths: paths).installationLibraries()
    precondition(reopened.map(\.id) == [standard.id])
    let automatic = try registry.reserve(store: .epic, gameID: "Automatic", platform: .windows, bytes: 1)
    precondition(automatic.libraryID == standard.id)
    try registry.release(reservationID: automatic.id)
    let firstDisk = fixture.appendingPathComponent("first-disk")
    let secondDisk = fixture.appendingPathComponent("second-disk")
    for disk in [firstDisk, secondDisk] { try FileManager.default.createDirectory(at: disk, withIntermediateDirectories: false) }
    let first = try registry.create(in: firstDisk)
    let second = try registry.create(in: secondDisk)
    let repeated = try registry.create(in: secondDisk)
    precondition(repeated.id == second.id && second.rootPath.hasSuffix("/second-disk/Ready Games"))
    try registry.setDefault(id: second.id)
    let preferred = try registry.installationLibraries()
    precondition(preferred.map(\.id) == [second.id, standard.id, first.id])

    let profile = UUID(), app = AppDelegate(libraries: registry)
    let helper = StoreClient(registry: registry)
    let downloads = ReadyDownloads(profile: profile, client: helper, stores: [.steam, .epic])
    app.configureStorageDownloads(downloads)
    var completed = Set<String>()
    downloads.onInstalled = { job in
      precondition(job.raw["variantID"] as? String == job.platform)
      completed.insert(job.store.rawValue + job.platform)
      return true
    }
    downloads.onChange = { jobs in app.handleStorageDownloadProgress(jobs, profile: profile) }
    downloads.restore()

    for store in [Store.steam, .epic] {
      for platform in [GamePlatform.windows, .macOS] {
        let gameID = store == .steam ? "123" : "EpicTitle"
        let variant = GameVariant(id: platform.rawValue, platform: platform)
        let game = Game(id: store.rawValue + gameID, store: store, storeID: gameID, title: "Test", variants: [variant])
        let reservation = try registry.reserve(libraryID: second.id, store: store, gameID: gameID,
          platform: platform, bytes: 64, profileID: profile)
        let target = try registry.installationURL(for: reservation)
        let plan: [String: JSONValue] = ["verified": .bool(true), "platform": .string(platform.rawValue)]
        let queued: Result<ReadyDownloadJob, Error> = await withCheckedContinuation { wait in
          downloads.enqueue(game: game, variant: variant, installation: target, reservationID: reservation.id,
            installPlan: plan) { result in wait.resume(returning: result) }
        }
        if case .failure(let error) = queued {
          fatalError("Preparing \(store.rawValue) \(platform.rawValue): \(error.localizedDescription)")
        }
      }
    }
    await wait { completed.contains("epicwindows") && completed.contains("epicmacOS") }
    precondition(!completed.contains("steamwindows") && helper.ran.filter { $0 == .steam }.count == 1)
    helper.deniedSteam = false
    downloads.resumeAfterAuthorization(store: .steam)
    await wait { completed.count == 4 }
    await wait { (try? registry.load().reservations.isEmpty) == true }
    let installed = try registry.load().installations.filter { $0.state == .installed }
    precondition(installed.count == 4 && installed.allSatisfy { $0.state == .installed && $0.libraryID == second.id })
    downloads.stop()
    let record = installed[0]
    let folder = URL(fileURLWithPath: second.rootPath).appendingPathComponent(record.relativePath)
    let exe = folder.appendingPathComponent("Game")
    try Data("fixture".utf8).write(to: exe)
    let variant = GameVariant(id: "fixture", platform: record.platform, executable: exe.path,
                              workingDirectory: folder.path, installationRoot: folder.path,
                              arguments: ["-from-store"], installed: true)
    try registry.rememberLaunch(store: record.store, gameID: record.gameID, variant: variant)
    var catalog = LibraryState.initial()
    catalog.games = [Game(id: "fixture", store: record.store, storeID: record.gameID, title: "Game", variants: [variant])]
    let queue = state.appendingPathComponent("Profiles/p/Stores/steam/DownloadQueue")
    try FileManager.default.createDirectory(at: queue, withIntermediateDirectories: true)
    let job = queue.appendingPathComponent("completed.json")
    try JSONSerialization.data(withJSONObject: ["state":"completed","installDir":folder.path]).write(to:job)
    let offline = fixture.appendingPathComponent("offline")
    try FileManager.default.moveItem(at: secondDisk, to: offline)
    let (preserved, report) = LibraryIntegrityReconciler.reconcile(state: catalog, paths: paths, storageLibraries: registry)
    precondition(preserved.games == catalog.games && report.unavailable[exe.path] != nil)
    precondition(FileManager.default.fileExists(atPath: job.path))
    let fallback = try registry.reserve(store: .steam, gameID: "Fallback", platform: .windows, bytes: 1)
    precondition(fallback.libraryID == standard.id)
    try registry.release(reservationID: fallback.id)
    let saved = try registry.load()
    precondition(saved.defaultLibraryID == second.id && saved.installations.contains { $0.id == record.id })
    try FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
    try Data("wrong volume".utf8).write(to:exe)
    do { try registry.validateLaunch(variant); fatalError("Replacement directory accepted") }
    catch StorageLibraryFailure.changedVolume {}
    try FileManager.default.moveItem(at: secondDisk, to: fixture.appendingPathComponent("replacement"))
    try FileManager.default.moveItem(at: offline, to: secondDisk)
    try registry.validateLaunch(variant)
    catalog.games[0].variants = [GameVariant(id: "fixture", platform: record.platform)]
    let (restored, online) = LibraryIntegrityReconciler.reconcile(state: catalog, paths: paths, storageLibraries: registry)
    precondition(online.unavailable.isEmpty && restored.games[0].variants == [variant])
    print("Standard library, four admissions, offline retention, wrong disk rejection and remount recovery passed")
  }
}
'''


def main():
    subprocess.run(["swift", "build", "--product", "LauncherCore"], cwd=ROOT, check=True)
    output = Path(subprocess.check_output(
        ["swift", "build", "--show-bin-path"], cwd=ROOT, text=True
    ).strip())
    modules = output if (output / "LauncherCore.swiftmodule").exists() else output / "Modules"
    with tempfile.TemporaryDirectory(prefix="ready-storage-download-") as work:
        fixture = Path(work)
        source = fixture / "Probe.swift"
        source.write_text(FIXTURE)
        binary = fixture / "probe"
        subprocess.run(["swiftc", "-swift-version", "5", "-parse-as-library", "-I", str(modules),
                        str(DOWNLOADS / "ReadyDownloads.swift"), str(DOWNLOADS / "StorageDownloadIntegration.swift"),
                        str(ROOT / "Sources/ReadyLauncher/Stores/ReadyEpicBackendSelector.swift"),
                        str(source), str(output / "libLauncherCore.a"), "-framework", "IOKit", "-o", str(binary)],
                       cwd=ROOT, check=True)
        subprocess.run([binary, fixture], check=True, timeout=30)


if __name__ == "__main__":
    main()
