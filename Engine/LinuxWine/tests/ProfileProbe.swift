// SPDX-License-Identifier: GPL-3.0-only
import CryptoKit
import Foundation
import LauncherCore

@main
struct ProfileProbe {
  static func main() throws {
    let args = CommandLine.arguments
    let app = Bundle(url: URL(fileURLWithPath: args[1]))!
    let root = URL(fileURLWithPath: args[2], isDirectory: true)
    let sockets = root.appendingPathComponent("display")
    let gameDir = root.appendingPathComponent("game")
    let image = gameDir.appendingPathComponent("test.exe")
    let sha = SHA256.hash(data: try Data(contentsOf: image)).map { String(format: "%02x", $0) }.joined()
    let scan = InstallationAntiCheat(providers: [.easyAntiCheat], scanComplete: true,
      protectedBootstrap: true, linuxX64Launcher: "test.exe", linuxX64LauncherSHA256: sha)
    let variant = GameVariant(id: "test", platform: .windows, architecture: .x86_64,
      executable: image.path, installationRoot: gameDir.path, installed: true, antiCheat: scan)
    let game = Game(id: "fixture", store: .epic, storeID: "fixture", title: "D3D11")
    let id = UUID()
    let suite = "ready.test.linux." + id.uuidString
    let defaults = UserDefaults(suiteName: suite)!
    defer { defaults.removePersistentDomain(forName: suite) }
    let owner = UUID()
    precondition(ReadyWineBackendChoice.load(owner, game, variant, defaults: defaults) == nil)
    ReadyWineBackendChoice.linuxV1.save(owner, game, variant, defaults: defaults)
    precondition(ReadyWineBackendChoice.load(owner, game, variant, defaults: defaults) == .linuxV1)
    precondition(ReadyWineBackendChoice.load(UUID(), game, variant, defaults: defaults) == nil)
    var changed = variant
    changed.antiCheat = InstallationAntiCheat(providers: [.easyAntiCheat], scanComplete: true,
      protectedBootstrap: true, linuxX64Launcher: "test.exe", linuxX64LauncherSHA256: String(repeating: "0", count: 64))
    precondition(ReadyWineBackendChoice.load(owner, game, changed, defaults: defaults) == nil)
    changed.antiCheat = nil
    precondition(!ReadyWineBackendChoice.canChoose(owner, game, changed))
    let steam = Game(id: game.id, store: .steam, storeID: "123", title: game.title)
    precondition(ReadyWineBackendChoice.load(owner, steam, variant, defaults: defaults) == nil)
    ReadyWineBackendChoice.darwin.save(owner, game, variant, defaults: defaults)
    precondition(ReadyWineBackendChoice.load(owner, game, variant, defaults: defaults) == .darwin)
    var admission = ReadyLinuxLaunchAdmission(generation: id)
    precondition(admission.receive(.framePresented(UUID())) == .pending)
    precondition(admission.receive(.supervisorStarted) == .pending)
    precondition(admission.receive(.framePresented(id)) == .playing)
    precondition(admission.receive(.framePresented(id)) == .pending)
    var early = ReadyLinuxLaunchAdmission(generation: id)
    precondition(early.receive(.framePresented(id)) == .pending)
    precondition(early.receive(.supervisorExited(7)) == .pending)
    precondition(early.receive(.supervisorStarted) == .exited(7))
    let direct = args.contains("--resident")
    let apple = args.contains("--resident-apple")
    let profile = try ReadyLinuxWineProfile.select(game: game, variant: variant, generation: id,
      mode: direct ? ReadyLinuxDisplayMode(width: 1920, height: 1080, refreshHz: 60) : nil, bundle: app)!
    if direct || apple {
      var mismatch = variant
      let other = gameDir.appendingPathComponent("alternate.exe")
      try FileManager.default.copyItem(at: image, to: other)
      defer { try? FileManager.default.removeItem(at: other) }
      mismatch.executable = other.path
      do {
        _ = try ReadyLinuxWineProfile.select(game: game, variant: mismatch, generation: id,
                                              mode: profile.displayMode, bundle: app)
        preconditionFailure("Accepted another executable with identical bytes")
      } catch LauncherError.invalid { }
      precondition(apple ? profile.usesResidentApple : profile.usesResidentVulkan)
      let switched = try ReadyLinuxWineProfile.select(game: steam, variant: variant, generation: id,
        mode: profile.displayMode, bundle: app)!
      let steamData = try switched.residentRequest(paths: LauncherPaths(root: root), profile: owner, sockets: sockets,
        arguments: [], ownership: nil, vsync: false)
      let object = try JSONSerialization.jsonObject(with: steamData) as! [String: Any]
      precondition(object["vsync"] as? Bool == apple)
      precondition(object["store"] as? String == "steam" && object["appID"] as? String == "123")
      precondition(object["STEAMID"] == nil && object["steam_master_ipc_name_override"] == nil)
      let request = try profile.residentRequest(paths: LauncherPaths(root: root), profile: UUID(), sockets: sockets,
        arguments: ["two words", "a$b"], ownership: nil)
      let defaultObject = try JSONSerialization.jsonObject(with: request) as! [String: Any]
      precondition(defaultObject["vsync"] as? Bool == true)
      FileHandle.standardOutput.write(request)
      return
    }
    let plan = try profile.prepare(paths: LauncherPaths(root: root), profile: UUID(), sockets: sockets,
      session: root.appendingPathComponent("session"), launchArguments: ["two words", "a$b"], ownership: nil)
    precondition(!plan.arguments.contains("two words"))
    precondition(plan.arguments.last == "/mnt/ready-game/test.exe")
    precondition(plan.arguments.contains("WINEARCH=win64"))
    let renderer = profile.renderer(sockets: sockets)
    let info: [String: Any] = [
      "renderer": [renderer.executableURL!.path] + renderer.arguments!,
      "rendererEnv": renderer.environment!,
      "guest": ["--installation", gameDir.path, "--installation-lock-root", root.appendingPathComponent("InstallLocks").path,
                "--linux-guest-host-sha256", profile.hostDigest, "--protected-image", image.path,
                "--protected-image-sha256", profile.protectedDigest, "--", plan.program.path] + plan.arguments,
      "guestEnv": plan.environment
    ]
    FileHandle.standardOutput.write(try JSONSerialization.data(withJSONObject: info))
  }
}
