// SPDX-License-Identifier: GPL-3.0-only
import Foundation

/// Resolves the relocatable app, its optional packaged Wine runtime, and user data.
public struct FrontendSupportPaths {
  public let codeRoot: URL
  public let runtimeRoot: URL
  public let isBundled: Bool
  public let runtimeLocationOrigin: String
  public let runtimeLocationIssue: String?

  public init(
    paths: LauncherPaths, resourceRoot: URL? = Bundle.main.resourceURL,
    executable: URL = URL(fileURLWithPath: CommandLine.arguments[0]),
    workingDirectory: URL = URL(fileURLWithPath: FileManager.default.currentDirectoryPath),
    environment: [String: String] = ProcessInfo.processInfo.environment
  ) {
    let fm = FileManager.default
    let bundled = resourceRoot?.appendingPathComponent("ReadySupport", isDirectory: true)
    if let source = environment["READY_PROJECT_ROOT"], !source.isEmpty {
      codeRoot = URL(fileURLWithPath: source).standardizedFileURL
      isBundled = false
    } else if let bundled, fm.fileExists(atPath: bundled.appendingPathComponent("frontend-package.json").path) {
      codeRoot = bundled.standardizedFileURL
      isBundled = true
    } else {
      // swift run / a directly invoked .build executable still finds its source
      // checkout when the shell's working directory is elsewhere.
      var candidate = executable.standardizedFileURL.deletingLastPathComponent()
      var source: URL?
      for _ in 0..<7 {
        if fm.fileExists(atPath: candidate.appendingPathComponent("Package.swift").path),
          fm.fileExists(atPath: candidate.appendingPathComponent("StoreBridge/bridge.py").path) {
          source = candidate
          break
        }
        candidate.deleteLastPathComponent()
      }
      codeRoot = (source ?? workingDirectory).standardizedFileURL
      isBundled = false
    }
    let embeddedWine = codeRoot.appendingPathComponent("WineRuntime", isDirectory: true)
    if isBundled, let embedded = resourceRoot?.appendingPathComponent("Engine", isDirectory: true),
      Self.residentAppContents(for: embedded) != nil {
      runtimeRoot = embedded.standardizedFileURL
      runtimeLocationOrigin = "bundle"
      runtimeLocationIssue = nil
      return
    }
    if isBundled, Self.isBundledWineRuntime(embeddedWine) {
      runtimeRoot = embeddedWine
      runtimeLocationOrigin = "bundle"
      runtimeLocationIssue = nil
      return
    }

    var saved: URL?
    var issue: String?
    do { saved = try RuntimeLocationStore.savedRoot(paths: paths) }
    catch { issue = error.localizedDescription }
    runtimeLocationIssue = issue
    if let external = environment["READY_RUNTIME_ROOT"], !external.isEmpty {
      runtimeRoot = URL(fileURLWithPath: external).standardizedFileURL
      runtimeLocationOrigin = "environment"
    } else if let saved {
      runtimeRoot = saved
      runtimeLocationOrigin = "saved"
    } else {
      runtimeRoot = isBundled ? paths.runtimes : codeRoot.appendingPathComponent("Runtime")
      runtimeLocationOrigin = isBundled ? "application-data" : "development"
    }
  }

  public static func isBundledWineRuntime(_ root: URL) -> Bool {
    residentAppContents(for: root) != nil || (root.lastPathComponent == "WineRuntime"
      && root.deletingLastPathComponent().lastPathComponent == "ReadySupport"
      && FileManager.default.fileExists(atPath: root.appendingPathComponent("derivation-manifest.json").path))
  }

  static func residentAppContents(for engine: URL) -> URL? {
    let engine = engine.resolvingSymlinksInPath()
    let resources = engine.deletingLastPathComponent()
    let contents = resources.deletingLastPathComponent()
    guard engine.lastPathComponent == "Engine", resources.lastPathComponent == "Resources",
      contents.lastPathComponent == "Contents", contents.deletingLastPathComponent().pathExtension == "app",
      FileManager.default.isExecutableFile(atPath: contents.appendingPathComponent("MacOS/ReadyEngine").path),
      FileManager.default.isReadableFile(atPath: contents.appendingPathComponent("Frameworks/libReadyLauncherUI.dylib").path),
      let data = try? Data(contentsOf: engine.appendingPathComponent("derivation-manifest.json")),
      let manifest = (try? JSONSerialization.jsonObject(with: data)) as? [String: Any],
      manifest["kind"] as? String == "ready-resident-engine"
    else { return nil }
    return contents
  }

  public static func configuration(paths: LauncherPaths, runtimeRoot: URL) -> URL {
    let selected = runtimeRoot.appendingPathComponent("runtime.json")
    if isBundledWineRuntime(runtimeRoot) { return selected }
    let local = paths.runtimes.appendingPathComponent("runtime.json")
    return FileManager.default.fileExists(atPath: local.path) ? local : selected
  }
  public var sessionHost: URL { codeRoot.appendingPathComponent("Build/ReadySessionHost") }
  public var overlay: URL { codeRoot.appendingPathComponent("Build/libReadyOverlay.dylib") }
  public var storeBridge: URL { codeRoot.appendingPathComponent("StoreBridge/bridge.py") }
}
