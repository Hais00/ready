// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import LauncherCore

// Use the application's ordinary, read-only binding loader. There is no
// game, SDK or authentication provider involved in this check.
@main struct SteamBindingProbe {
  static func main() throws {
    let args = CommandLine.arguments
    let contents = URL(fileURLWithPath: args[1]).appendingPathComponent("Contents")
    let state = URL(fileURLWithPath: args[2], isDirectory: true)
    let config = contents.appendingPathComponent("Resources/Engine/runtime.json")
    let document = try RuntimeConfigurationPaths.readDocument(config)
    let wine = URL(fileURLWithPath: document["wine"] as! String)
    let server = URL(fileURLWithPath: document["wineServer"] as! String)
    let binding = try SteamWineHostBinding.load(stateRoot: state, architecture: .x86_64,
                                                wine: wine, wineserver: server)
    guard binding.usesInProcessEngine, binding.guardianProtocol == 2, binding.supportsDistinctLogonInstance,
          binding.path("wine").path == contents.appendingPathComponent("MacOS/ReadyEngine").path,
          binding.path("wineserver").path == server.path,
          binding.path("host").deletingLastPathComponent().path == args[3],
          binding.path("guardian").deletingLastPathComponent().path == args[3] else {
      throw SteamWineHostBinding.Failure.invalid
    }
    try binding.revalidate()
    do {
      _ = try SteamWineHostBinding.load(stateRoot: state, architecture: .x86_64,
                                         wine: wine, wineserver: wine)
      preconditionFailure("Accepted an unbound runtime pair")
    } catch SteamWineHostBinding.Failure.missing { }
    print("READY_LINUX_STORE binding=1 distinct_logon=1 guardian_protocol=2 wrong_pair_rejected=1")
  }
}
