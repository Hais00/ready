// SPDX-License-Identifier: GPL-3.0-only
import Foundation

/// The service and its SDK peer have no GPU. Their only local IPC endpoints
/// are those of this Wine prefix, display and LKD process family.
public enum LinuxSteamPolicy {
  public static func make(engine: URL, guardian: URL, readRoots: [URL], home: URL, ipc: URL,
                          family: URL, temporary: URL, offline: Bool, wineNetworkPolicy: URL? = nil) -> String {
    func quoted(_ path: String) -> String {
      let data = try! JSONSerialization.data(withJSONObject: path, options: [.fragmentsAllowed, .withoutEscapingSlashes])
      return String(decoding: data, as: UTF8.self)
    }
    func paths(_ roots: [URL]) -> String {
      roots.map { "(subpath \(quoted($0.path)))" }.joined(separator: " ")
    }
    var rules = "(version 1)\n(allow default)\n(deny appleevent-send)\n(deny network*)\n"
    if !offline {
      rules += SteamSandboxPolicy.kernelEventNotifications
      rules += SteamSandboxPolicy.steamDatagramReception
      rules += SteamSandboxPolicy.wineGameLoopback
      rules += "(allow network-outbound (require-not (remote ip \"localhost:*\")))\n"
      rules += "(deny network-outbound (remote unix-socket (path-regex #\".*\")))\n"
      rules += "(allow network-outbound (remote unix-socket (path-literal \"/private/var/run/mDNSResponder\")) " +
        "(remote unix-socket (path-literal \"/var/run/mDNSResponder\")))\n(allow network-bind)\n"
    }
    for folder in [ipc, family, temporary] {
      let prefix = quoted(folder.path + "/")
      rules += "(allow network-bind network-inbound network-outbound (local unix-socket (path-prefix \(prefix))) " +
        "(remote unix-socket (path-prefix \(prefix))))\n"
    }
    let restricted = ["/Users", "/Volumes", "/private/var/root", "/Library/Keychains", "/private/var/folders",
                      "/private/tmp", "/tmp", "/opt/homebrew", "/usr/local"]
    rules += "(deny ipc-posix-shm ipc-posix-sem)\n"
    rules += "(deny file-read* " + restricted.map { "(subpath \(quoted($0)))" }.joined(separator: " ") + ")\n"
    rules += "(allow file-read-metadata)\n"
    rules += "(allow file-read* \(paths(readRoots + [home, ipc, family, temporary])) (literal \(quoted(guardian.path))))\n"
    if let wineNetworkPolicy {
      rules += "(allow file-read-data (literal \(quoted(wineNetworkPolicy.path))))\n"
    }
    let writable = [home, family, temporary, ipc.appendingPathComponent("tmp"), ipc.appendingPathComponent("shm")]
    rules += "(deny file-write*)\n(allow file-write* \(paths(writable)) (literal \"/dev/null\"))\n"
    rules += "(deny process-exec)\n(allow process-exec (literal \(quoted(engine.path))) (literal \(quoted(guardian.path))))\n"
    return rules
  }
}
