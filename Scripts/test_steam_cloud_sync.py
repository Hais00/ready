#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Exercise the production save sync job with an inert Steam service."""

from pathlib import Path
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[1]
SOURCES = ROOT / "Sources/ReadyLauncher/Stores/Cloud"
FIXTURE = r'''
import Darwin
import Foundation
import LauncherCore

struct ReadyGameSessionIdentity: Equatable {
  let generation = UUID()
  let gameID = "steam:123"
  let profile: UUID
}
struct ReadyDialogAction {
  enum Role { case normal, cancel }
  init(_ title: String, role: Role = .normal) {}
}

struct FixtureStoreState { var steamID = "76561198000000000"; var online = true }
@MainActor protocol ReadyStoreSession: AnyObject {
  var profile: UUID { get }
  var state: FixtureStoreState { get }
  var generation: UUID { get }
  func request(_ operation: String, options: [String: Any], callback: @escaping ([String: Any]) -> Void) -> String
  func cancel(_ id: String)
}

@MainActor final class SteamClientSession: ReadyStoreSession {
  typealias State = FixtureStoreState
  var state = State()
  let profile: UUID
  init(profile: UUID) { self.profile = profile }
  var generation = UUID()
  var files: [String: Data] = [:]
  var operations = [String]()
  var beforeDownload: (() throws -> Void)?
  var pause = false
  var cancelled = false

  func request(_ operation: String, options: [String: Any], callback: @escaping ([String: Any]) -> Void) -> String {
    let input = options["options"] as! [String: Any]
    precondition(input["steamID"] as? String == state.steamID && input["gameID"] as? String == "123")
    let offset = input["offset"] as! UInt32
    operations.append(operation)
    if pause { return "paused" }
    let names = files.keys.sorted()
    let result: [String: Any]
    switch operation {
    case "cloud_list":
      let rows = names.dropFirst(Int(offset)).prefix(1).map { name in
        ["name": name, "sha": digest(files[name]!), "size": files[name]!.count] as [String: Any]
      }
      result = ["nextOffset": Int(offset) + 1 < names.count ? (offset + 1) as Any : NSNull(), "files": rows]
    case "cloud_download", "cloud_upload":
      let name = input["name"] as! String
      precondition(names[Int(offset)] == name && input["sha"] as? String == digest(files[name]!))
      if operation == "cloud_download" {
        try! beforeDownload?()
        try! AtomicFile.writePrivate(files[name]!, to: URL(fileURLWithPath: input["destination"] as! String))
        result = ["status": "downloaded"]
      } else {
        try! AtomicFile.writePrivate(files[name]!, to: URL(fileURLWithPath: input["backup"] as! String))
        files[name] = try! Data(contentsOf: URL(fileURLWithPath: input["source"] as! String))
        result = ["status": "uploaded"]
      }
    default: fatalError(operation)
    }
    callback(["type": "result", "cloud": result])
    return "completed"
  }

  func cancel(_ id: String) { cancelled = id == "paused" }
}

@MainActor final class EpicFixture: ReadyStoreSession {
  let profile: UUID
  let generation = UUID()
  var state = FixtureStoreState(steamID: "abcdefabcdefabcdefabcdefabcdefab")
  var local: String?
  var remote: String?
  var actions = [String]()
  var unsupported = false
  init(profile: UUID) { self.profile = profile }

  func request(_ operation: String, options: [String: Any], callback: @escaping ([String: Any]) -> Void) -> String {
    precondition(options["account"] as? String == state.steamID && options["gameID"] as? String == "EpicTitle")
    precondition(options["platform"] as? String == "windows" && options["directory"] is String)
    if unsupported {
      callback(["type": "result", "cloud": ["status": "unsupported"]])
    } else {
      let state: [String: Any] = ["local": local as Any? ?? NSNull(), "remote": remote as Any? ?? NSNull(),
        "revision": remote == nil ? NSNull() as Any : ["demo.manifest", remote!]]
      switch operation {
      case "epic_cloud_check": callback(["type": "result", "cloud": ["status": "ready"].merging(state) { a, _ in a }])
      case "epic_cloud_apply":
        let expected = options["snapshot"] as! NSDictionary
        precondition(expected == state as NSDictionary)
        let action = options["action"] as! String
        actions.append(action)
        if action == "upload" { remote = local } else { local = remote }
        callback(["type": "result", "cloud": ["status": "synced", "digest": remote!]])
      default: fatalError(operation)
      }
    }
    return "completed"
  }

  func cancel(_ id: String) {}
}

func bytes(_ text: String) -> Data { Data(text.utf8) }
func digest(_ data: Data) -> String {
  SteamCloudLocal.Snapshot(stamp: SteamCloudLocal.Stamp(stat()), bytes: data).sha
}

@main struct Checks {
  @MainActor static func main() async throws {
    let root = URL(fileURLWithPath: CommandLine.arguments[1]).resolvingSymlinksInPath()
    let profile = UUID()
    let network = SteamClientSession(profile: profile)
    let identity = ReadyGameSessionIdentity(profile: profile)
    let store = GameCloudSyncStore(root: root, profile: profile, account: network.state.steamID, appID: 123, variantID: "windows")
    let otherEdition = GameCloudSyncStore(root: root, profile: profile, account: network.state.steamID, appID: 123, variantID: "mac")
    let target = root.appendingPathComponent("player.sav")
    let name = "%WinAppDataLocal%Game/player.sav"
    let initial = bytes("initial")
    let localEdit = bytes("local progress")
    let remoteEdit = bytes("remote progress")

    let beforeBinding = try store.load()
    precondition(beforeBinding.isEmpty)
    try store.bind(name: name, to: target.path)
    let macBindings = try otherEdition.load()
    precondition(macBindings.isEmpty)
    network.files = ["!previous-page": initial, name: initial]
    var choices = [Int]()
    var questionCount = 0
    func run() throws -> GameCloudRun {
      try GameCloudRun(identity: identity, title: "Test", store: store, network: network)
    }
    func job(_ run: GameCloudRun, _ phase: GameCloudSyncJob.Phase, quitting: Bool = false) -> GameCloudSyncJob {
      GameCloudSyncJob(run: run, phase: phase, current: { true },
        present: { _, _, _, reply in
          questionCount += 1
          reply(choices.removeFirst())
          return UUID()
        }, dismiss: { _ in }, deferConflicts: { quitting })
    }
    func expectBackup(_ data: Data) throws {
      let backupRoot = root.appendingPathComponent("Backups/SteamCloud")
      let backups = FileManager.default.enumerator(at: backupRoot, includingPropertiesForKeys: nil)?
        .compactMap { $0 as? URL }.filter { $0.lastPathComponent == target.lastPathComponent } ?? []
      precondition(backups.contains { (try? Data(contentsOf: $0)) == data })
    }
    func expectFile(_ expected: Data) throws {
      let found = try Data(contentsOf: target)
      precondition(found == expected)
    }

    // Fresh install pulls before launch, then a completed game uploads its new progress.
    do {
      let play = try run()
      _ = try await job(play, .beforeLaunch).synchronize()
      try expectFile(initial)
      try AtomicFile.writePrivate(localEdit, to: target)
      network.generation = UUID()
      precondition(!play.sameAccount && play.refreshSessionForExit())
      _ = try await job(play, .afterExit).synchronize()
      precondition(network.files[name] == localEdit)
      let baseline = try store.load().first?.baseline
      precondition(baseline == digest(localEdit))
      try expectBackup(initial)
    }
    precondition(questionCount == 0)

    // A remote-only edit downloads without asking, with the old local file backed up.
    network.files[name] = remoteEdit
    do {
      _ = try await job(run(), .beforeLaunch).synchronize()
      try expectFile(remoteEdit)
      try expectBackup(localEdit)
    }
    precondition(questionCount == 0)

    // Simultaneous edits can be deferred for the entire game session.
    let conflictingLocal = bytes("conflicting local task")
    try AtomicFile.writePrivate(conflictingLocal, to: target)
    network.files[name] = initial
    choices = [2]
    do {
      let play = try run()
      let first = try await job(play, .beforeLaunch).synchronize()
      let second = try await job(play, .afterExit).synchronize()
      precondition(first.deferred == 1 && second.deferred == 1 && questionCount == 1)
      try expectFile(conflictingLocal)
      precondition(network.files[name] == initial)
    }

    // Choosing Cloud preserves the conflicting local file and stores the shared digest.
    choices = [1]
    _ = try await job(run(), .beforeLaunch).synchronize()
    try expectFile(initial)
    try expectBackup(conflictingLocal)
    precondition(questionCount == 2)

    // Choosing local preserves the previous cloud version before replacing it.
    try AtomicFile.writePrivate(localEdit, to: target)
    network.files[name] = remoteEdit
    choices = [0]
    _ = try await job(run(), .beforeLaunch).synchronize()
    precondition(network.files[name] == localEdit)
    try expectBackup(remoteEdit)

    // Missing cloud state never deletes a file, and local changes during a pull stay intact.
    network.files.removeValue(forKey: name)
    let missing = try await job(run(), .afterExit).synchronize()
    precondition(missing.unavailable == 1)
    try expectFile(localEdit)
    network.files[name] = remoteEdit
    network.beforeDownload = { try AtomicFile.writePrivate(bytes("concurrent edit"), to: target) }
    do {
      _ = try await job(run(), .beforeLaunch).synchronize()
      fatalError("A local edit raced with the pull")
    } catch GameCloudSyncFailure.changed {}
    try expectFile(bytes("concurrent edit"))
    network.beforeDownload = nil
    // The following cancellation fixture retains this account's lock until
    // the end of main. Check independent prefix bindings before acquiring it.
    try await epicChecks(root: root, identity: identity)
    try await linuxChecks(root: root, identity: identity)

    // Termination defers conflicts without a prompt. Cancelling an in-flight
    // request resumes the job and never sends an upload.
    let quitting = try await job(run(), .afterExit, quitting: true).synchronize()
    precondition(quitting.deferred == 1 && questionCount == 3)
    network.pause = true
    let waiting = try job(run(), .beforeLaunch)
    let operationCount = network.operations.count
    let task = Task { try await waiting.synchronize() }
    while network.operations.count == operationCount { await Task.yield() }
    waiting.cancel()
    do {
      _ = try await task.value
      fatalError("A cancelled request resolved successfully")
    } catch GameCloudSyncFailure.cancelled {}
    precondition(network.cancelled)
    precondition(network.files[name] == remoteEdit)
    print("Steam and Epic Cloud lifecycle, conflict, backup, cancellation and Linux prefix checks passed")
  }

  @MainActor static func linuxChecks(root: URL, identity: ReadyGameSessionIdentity) async throws {
    let profile = identity.profile
    let steam = SteamClientSession(profile: profile)
    let epic = EpicFixture(profile: profile)
    let store = GameCloudSyncStore(root: root, profile: profile, account: steam.state.steamID,
      appID: 123, variantID: "windows", linuxPrefix: .vulkan)
    let apple = GameCloudSyncStore(root: root, profile: profile, account: steam.state.steamID,
      appID: 123, variantID: "windows", linuxPrefix: .apple)
    let other = GameCloudSyncStore(root: root, profile: profile, account: "76561198000000001",
      appID: 123, variantID: "windows", linuxPrefix: .vulkan)
    let epicStore = GameCloudSyncStore(root: root, profile: profile, account: epic.state.steamID,
      appID: "EpicTitle", variantID: "windows", provider: .epic, platform: "windows", linuxPrefix: .vulkan)
    let manager = FileManager.default
    let folder = "users/test/AppData/Local/Fixture/Saves"
    let saves = store.linuxDrive!.appendingPathComponent(folder)
    let directory = epicStore.linuxDrive!.appendingPathComponent(folder)
    for path in [saves, directory] {
      try manager.createDirectory(at: path, withIntermediateDirectories: true)
    }
    let file = saves.appendingPathComponent("player.sav")
    let name = "player.sav"
    let empty = try store.load()
    let epicEmpty = try epicStore.load()
    precondition(empty.isEmpty && epicEmpty.isEmpty)
    try store.bind(name: name, to: file.path)
    try epicStore.bind(name: "saves", to: directory.path)
    let unrelated = try apple.load() + other.load()
    precondition(unrelated.isEmpty)
    for path in [root, saves, epicStore.linuxDrive!, epicStore.linuxDrive!.appendingPathComponent("users/test/Documents"),
                 epicStore.linuxDrive!.appendingPathComponent("windows/system32")] {
      do {
        try epicStore.bind(name: "saves", to: path.path)
        fatalError("A cross-prefix or system cloud folder was accepted")
      } catch GameCloudSyncFailure.unavailableFile {}
    }
    do {
      try apple.bind(name: name, to: file.path)
      fatalError("A Vulkan save was accepted for the Apple edition")
    } catch GameCloudSyncFailure.unavailableFile {}
    let play = try GameCloudRun(identity: identity, title: "Test", store: store, network: steam)
    let run = try GameCloudRun(identity: identity, title: "Test", store: epicStore, network: epic)
    func job(_ run: GameCloudRun, _ phase: GameCloudSyncJob.Phase) -> GameCloudSyncJob {
      GameCloudSyncJob(run: run, phase: phase, current: { true },
        present: { _, _, _, _ in fatalError("unexpected question") }, dismiss: { _ in }, deferConflicts: { false })
    }
    steam.files[name] = bytes("before")
    _ = try await job(play, .beforeLaunch).synchronize()
    let restored = try Data(contentsOf: file)
    precondition(restored == bytes("before"))
    try AtomicFile.writePrivate(bytes("after"), to: file)
    _ = try await job(play, .afterExit).synchronize()
    precondition(steam.files[name] == bytes("after"))
    _ = try await job(run, .beforeLaunch).synchronize()
    epic.local = String(repeating: "f", count: 64)
    _ = try await job(run, .afterExit).synchronize()
    precondition(epic.actions == ["upload"])
    let outside = root.appendingPathComponent("outside")
    try manager.createDirectory(at: outside, withIntermediateDirectories: false)
    try manager.removeItem(at: directory)
    try manager.createSymbolicLink(at: directory, withDestinationURL: outside)
    epic.local = String(repeating: "b", count: 64)
    do {
      _ = try await job(run, .afterExit).synchronize()
      fatalError("A symlink inserted by a running title was followed")
    } catch {}
    precondition(epic.actions == ["upload"])
    try store.validateLocalSave(file.path)
    try manager.linkItem(at: file, to: outside.appendingPathComponent("link"))
    do {
      try store.validateLocalSave(file.path)
      fatalError("A hard-linked Linux save was accepted")
    } catch GameCloudSyncFailure.unavailableFile {}
  }

  @MainActor static func epicChecks(root: URL, identity: ReadyGameSessionIdentity) async throws {
    let network = EpicFixture(profile: identity.profile)
    let store = GameCloudSyncStore(root: root, profile: identity.profile, account: network.state.steamID,
      appID: "EpicTitle", variantID: "windows", provider: .epic, platform: "windows")
    try store.bind(name: "saves", to: root.appendingPathComponent("epic-folder").path)
    var choices = [Int]()
    var questions = 0
    func run() throws -> GameCloudRun {
      try GameCloudRun(identity: identity, title: "Test", store: store, network: network)
    }
    func job(_ run: GameCloudRun, _ phase: GameCloudSyncJob.Phase) -> GameCloudSyncJob {
      GameCloudSyncJob(run: run, phase: phase, current: { true },
        present: { title, _, _, reply in
          precondition(title == "Conflitto Epic Cloud")
          questions += 1
          reply(choices.removeFirst())
          return UUID()
        }, dismiss: { _ in }, deferConflicts: { false })
    }
    let a = String(repeating: "a", count: 64)
    let b = String(repeating: "b", count: 64)
    let c = String(repeating: "c", count: 64)
    do {
      let play = try run()
      _ = try await job(play, .beforeLaunch).synchronize()
      precondition(network.actions.isEmpty)
      network.local = a
      _ = try await job(play, .afterExit).synchronize()
      precondition(network.actions == ["upload"] && network.remote == a)
    }
    network.local = b
    network.remote = c
    choices = [1]
    _ = try await job(run(), .beforeLaunch).synchronize()
    precondition(network.actions == ["upload", "download"] && network.local == c && questions == 1)

    network.remote = nil
    let disappeared = try await job(run(), .beforeLaunch).synchronize()
    precondition(disappeared.unavailable == 1 && network.actions.count == 2 && network.local == c)
    network.unsupported = true
    let unsupported = try await job(run(), .beforeLaunch).synchronize()
    precondition(unsupported.unavailable == 1 && network.actions.count == 2)
  }
}
'''


def main():
    subprocess.run(["swift", "build", "--product", "LauncherCore"], cwd=ROOT, check=True)
    output = Path(subprocess.check_output(
        ["swift", "build", "--show-bin-path"], cwd=ROOT, text=True
    ).strip())
    modules = output if (output / "LauncherCore.swiftmodule").exists() else output / "Modules"
    with tempfile.TemporaryDirectory(prefix="ready-cloud-sync-") as temp:
        work = Path(temp)
        source = work / "Probe.swift"
        source.write_text(FIXTURE)
        binary = work / "probe"
        subprocess.run([
            "swiftc", "-swift-version", "5", "-parse-as-library", "-I", str(modules),
            str(SOURCES / "GameCloudSyncStorage.swift"), str(SOURCES / "GameCloudSyncJob.swift"),
            str(source), str(output / "libLauncherCore.a"), "-framework", "IOKit", "-o", str(binary),
        ], cwd=ROOT, check=True)
        subprocess.run([binary, work], check=True, timeout=30)


if __name__ == "__main__":
    main()
