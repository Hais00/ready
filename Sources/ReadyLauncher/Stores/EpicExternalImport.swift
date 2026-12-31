// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import CryptoKit
import Foundation
import LauncherCore

/// Noninteractive adoption of a complete, explicitly selected store directory.
/// The store request may refresh the current profile through StoreClient only.
enum EpicExternalImport {
  // Foundation may abbreviate /private/var and /private/tmp. Storage keys
  // are the physical paths returned by realpath and F_GETPATH.
  private static func physical(_ path: String) throws -> String {
    guard let resolved = realpath(path, nil) else { throw StorageLibraryFailure.unsafePath }
    defer { free(resolved) }
    return String(cString: resolved)
  }

  static func adopt(app: String, directory: URL, profile: UUID, variant verified: GameVariant,
                    digest: String, paths: LauncherPaths) throws {
    let catalog = LibraryRepository(paths: paths)
    let storage = StorageLibraryRepository(paths: paths)
    var state = try catalog.load()
    let canonical = try physical(directory.path)
    guard profile == state.activeProfile, verified.installed, verified.platform == .windows,
          verified.architecture == .x86_64, let exe = verified.executable,
          let cwd = verified.workingDirectory,
          directory.resolvingSymlinksInPath().path == directory.path,
          exe.hasPrefix(directory.path + "/"), try physical(exe).hasPrefix(canonical + "/"),
          cwd == directory.path || cwd.hasPrefix(directory.path + "/"),
          URL(fileURLWithPath: cwd).resolvingSymlinksInPath().path == cwd,
          let i = state.games.firstIndex(where: { $0.store == .epic && $0.storeID == app }),
          state.games[i].profileIDs?.contains(profile) != false,
          let slot = state.games[i].variants.firstIndex(where: { $0.platform == .windows })
    else { throw StorageLibraryFailure.unsafePath }
    let file = try FileHandle(forReadingFrom: URL(fileURLWithPath: exe))
    defer { try? file.close() }
    var hash = SHA256()
    while let bytes = try file.read(upToCount: 1024 * 1024), !bytes.isEmpty { hash.update(data: bytes) }
    guard hash.finalize().map({ String(format: "%02x", $0) }).joined() == digest,
          verified.antiCheat?.linuxX64LauncherSHA256.map({ $0 == digest }) != false
    else { throw StorageLibraryFailure.unsafePath }
    let previous = state.games[i].variants[slot]
    guard !previous.installed || previous.installationRoot == canonical else {
      throw StorageLibraryFailure.conflict
    }
    var variant = verified
    variant.id = previous.id
    variant.installationRoot = canonical
    variant.executable = try physical(exe)
    variant.workingDirectory = try physical(cwd)
    guard try physical(variant.installationDirectory().path) == canonical else { throw StorageLibraryFailure.unsafePath }
    let registry = try storage.load()
    let registered = registry.libraries.first { !$0.isRemoved && canonical.hasPrefix($0.rootPath + "/") }
    for existing in registry.installations where existing.store == .epic && existing.gameID == app &&
      existing.platform == .windows {
      guard existing.libraryID == registered?.id, existing.state == .installed else {
        throw StorageLibraryFailure.conflict
      }
    }
    let library = try registered ?? storage.add(root: directory.deletingLastPathComponent())
    try storage.validateLaunch(variant)
    let record = try storage.adopt(libraryID: library.id, store: .epic, gameID: app, platform: .windows,
                                   directory: directory)
    guard record.state == .installed else { throw StorageLibraryFailure.busy }
    if record.launchVariant != variant { try storage.rememberLaunch(store: .epic, gameID: app, variant: variant) }
    if previous != variant {
      state.games[i].variants[slot] = variant
      state.clearVariantOverride(profile: profile, gameID: state.games[i].id, variantID: variant.id)
      try catalog.save(state)
    }
    try storage.validateLaunch(variant)
    let reopened = try catalog.load()
    guard reopened.activeProfile == profile,
          reopened.games.first(where: { $0.id == state.games[i].id })?.variants.contains(variant) == true
    else { throw StorageLibraryFailure.invalidRegistry }
  }

  static func run(app: String, folder: String, paths: LauncherPaths, support: FrontendSupportPaths,
                  verifyOnly: Bool) -> Int32 {
    let root = URL(fileURLWithPath: folder, isDirectory: true).standardizedFileURL
    func idle() -> Bool {
      guard let identifier = Bundle.main.bundleIdentifier else { return false }
      return NSRunningApplication.runningApplications(withBundleIdentifier: identifier).allSatisfy {
        $0.processIdentifier == getpid()
      }
    }
    guard idle(), support.isBundled, root.path == folder, root.resolvingSymlinksInPath().path == folder,
          root.deletingLastPathComponent().path != "/",
          let catalog = try? LibraryRepository(paths: paths).load(),
          let game = catalog.games.first(where: { $0.store == .epic && $0.storeID == app }),
          game.profileIDs?.contains(catalog.activeProfile) != false,
          let metadata = game.metadata, metadata["appName"] == .string(app),
          let variant = game.variants.first(where: { $0.platform == .windows }),
          !variant.installed || variant.installationRoot == folder else {
      fputs("READY_EPIC_IMPORT status=check_catalog_profile_or_path\n", stderr)
      return 66
    }
    let client = StoreClient(project: support.codeRoot, stateRoot: paths.root, runtimeRoot: support.runtimeRoot)
    var finished: Int32?
    client.request(operation: "epic_import_windows", store: .epic, profile: catalog.activeProfile,
                   options: ["gameID":app, "platform":"windows", "installDir":folder,
                             "verifyOnly":verifyOnly, "metadata":metadata.mapValues(\.foundation)]) { event in
      guard let kind = event["type"] as? String, ["error", "result"].contains(kind) else { return }
      guard kind == "result" else {
        let code = event["code"] as? String ?? "failed"
        fputs("READY_EPIC_IMPORT status=\(code)\n", stderr)
        finished = 77
        return
      }
      do {
        let metrics = event.filter { ["missingFiles", "missingBytes", "missingPaths", "verifiedFiles",
                                       "verifiedBytes", "version", "launcherSHA256", "launcher", "verifiedOnly",
                                       "verifiedPrerequisite"].contains($0.key) }
        let report = try JSONSerialization.data(withJSONObject: metrics, options: [.sortedKeys])
        FileHandle.standardOutput.write(report + Data([10]))
        guard event["complete"] as? Bool == true, let digest = event["launcherSHA256"] as? String,
              let selected = event["installedVariant"] as? [String: Any], idle() else { finished = 65; return }
        let verified = try JSONDecoder().decode(GameVariant.self, from: JSONSerialization.data(withJSONObject: selected))
        guard event["verifiedOnly"] as? Bool == verifyOnly else { finished = 65; return }
        if verifyOnly {
          fputs("READY_EPIC_IMPORT status=checked_without_registration\n", stderr)
          finished = 0
          return
        }
        try adopt(app: app, directory: root, profile: catalog.activeProfile, variant: verified, digest: digest, paths: paths)
        fputs("READY_EPIC_IMPORT status=verified\n", stderr)
        finished = 0
      } catch {
        fputs("READY_EPIC_IMPORT status=registration_failed\n", stderr)
        finished = 74
      }
    }
    return withExtendedLifetime(client) {
      while finished == nil { RunLoop.main.run(until: Date(timeIntervalSinceNow: 0.25)) }
      return finished!
    }
  }
}
