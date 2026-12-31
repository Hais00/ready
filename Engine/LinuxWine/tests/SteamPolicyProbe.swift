// SPDX-License-Identifier: GPL-3.0-only
import Foundation

@main struct SteamPolicyProbe {
  static func main() {
    let paths = CommandLine.arguments.dropFirst().map { URL(fileURLWithPath: $0) }
    precondition(paths.count >= 7)
    print(LinuxSteamPolicy.make(engine: paths[0], guardian: paths[1], readRoots: Array(paths[6...]),
      home: paths[2], ipc: paths[3], family: paths[4], temporary: paths[5], offline: true))
  }
}
