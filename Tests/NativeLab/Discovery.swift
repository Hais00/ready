// SPDX-License-Identifier: GPL-3.0-only
// Compile once with the existing LauncherCore module. No personal library writes.
import Foundation
import LauncherCore

let env = ProcessInfo.processInfo.environment
guard let rootPath = env["CP"], rootPath.hasPrefix("/"),
      let gamePath = env["CP_GAME"], gamePath.hasPrefix("/") else { exit(64) }
let root = URL(fileURLWithPath: rootPath, isDirectory: true)
let app = URL(fileURLWithPath: gamePath, isDirectory: true).appendingPathComponent("Cyberpunk2077.app")
let paths = LauncherPaths(root: root.appendingPathComponent("test-library", isDirectory: true))
let repository = LibraryRepository(paths: paths)
if !FileManager.default.fileExists(atPath: paths.library.path) {
    let profile = Profile(name: "Benchmark")
    var game = try LocalDiscovery.importGame(app)
    game.profileIDs = [profile.id]
    game.selectedVariant = game.variants.first?.id
    let state = LibraryState(profiles: [profile], activeProfile: profile.id, games: [game])
    try repository.save(state)
}
let state = try repository.load()
guard state.games.count == 1, state.profiles.count == 1 else { exit(3) }
let game = state.configured(state.games[0])
guard game.store == .local, let variant = game.currentVariant,
      variant.platform == .macOS, variant.architecture == .arm64, variant.installed,
      variant.executable == (try NativeBinaryProbe.applicationExecutable(app)).path else { exit(4) }
try StorageLibraryRepository(paths: paths).validateLaunch(variant)
let route = ["key": "nativeGPU." + state.activeProfile.uuidString + "." + game.id,
             "game": game.id, "root": paths.root.path]
try JSONSerialization.data(withJSONObject: route)
    .write(to: root.appendingPathComponent("benchmark-route.json"), options: .atomic)
print("Local discovery verified Cyberpunk 2077 for macOS arm64")
