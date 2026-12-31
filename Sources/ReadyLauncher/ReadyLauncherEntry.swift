// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import Foundation
import Metal
import LauncherCore

/// The native host calls this after configuring the Windows address layout.
@_cdecl("ready_launcher_run")
public func readyLauncherRun() -> Int32 {
  let args = CommandLine.arguments
  if let index=args.firstIndex(of:"--launch-installed-game") {
    guard args.filter({$0=="--launch-installed-game"}).count==1,args.indices.contains(index+1),
      !args[index+1].isEmpty,!args[index+1].hasPrefix("--"),args[index+1].utf8.count<=1024,
      !args[index+1].unicodeScalars.contains(where:CharacterSet.controlCharacters.contains) else{
      FileHandle.standardError.write(Data("--launch-installed-game requires one explicit library game ID.\n".utf8));exit(64)
    }
  }
  if let index=args.firstIndex(of:"--host-game-transport") {
    guard args.filter({$0=="--host-game-transport"}).count==1,args.indices.contains(index+1),
      ["surface","remote-layer"].contains(args[index+1]),args.contains("--host-game-view") else{
      FileHandle.standardError.write(Data("--host-game-transport requires surface or remote-layer and --host-game-view.\n".utf8));exit(64)
    }
  }
  // The native remote layer owns the HUD; the surface transport uses Ready's.
  let remoteLayerHUD=args.firstIndex(of:"--host-game-transport").map{args[$0+1]=="remote-layer"} ?? args.contains("--host-game-view")
  if args.contains("--metal-hud"){setenv("MTL_HUD_ENABLED",remoteLayerHUD ? "0":"1",1)}
  if args.contains("--ready-metrics-hud") || ProcessInfo.processInfo.environment["READY_METRICS_MODE"] == "2" || ProcessInfo.processInfo.environment["READY_METRICS_MODE"] == "hud" {
    setenv("READY_METRICS_MODE", "2", 1)
  } else if args.contains("--ready-metrics") || ProcessInfo.processInfo.environment["READY_METRICS_MODE"] == "1" || ProcessInfo.processInfo.environment["READY_METRICS_MODE"] == "passive" {
    setenv("READY_METRICS_MODE", "1", 1)
  }
  if let index=args.firstIndex(of:"--host-game-view") {
    guard args.filter({$0=="--host-game-view"}).count==1,args.indices.contains(index+1),
      !args[index+1].isEmpty,!args[index+1].hasPrefix("--"),args[index+1].utf8.count<=256,
      !args[index+1].unicodeScalars.contains(where:CharacterSet.controlCharacters.contains) else{
      FileHandle.standardError.write(Data("--host-game-view requires one explicit storeID.\n".utf8));exit(64)
    }
  }
  if args.contains("--exclusive-hosted-view"),!args.contains("--host-game-view") {
    FileHandle.standardError.write(Data("--exclusive-hosted-view requires --host-game-view.\n".utf8));exit(64)
  }
  if args.contains("--host-game-gpu-blur"),(!args.contains("--host-game-view") || !remoteLayerHUD){
    FileHandle.standardError.write(Data("--host-game-gpu-blur requires the remote hosted-game view.\n".utf8));exit(64)
  }
  var dataPaths = LauncherPaths()
  if let index = args.firstIndex(of: "--data-root") {
    guard args.indices.contains(index + 1), args[index + 1].hasPrefix("/"), args[index + 1] != "/"
    else {
      FileHandle.standardError.write(
        Data("--data-root requires an absolute application-data directory.\n".utf8))
      exit(64)
    }
    dataPaths = LauncherPaths(root: URL(fileURLWithPath: args[index + 1]))
  }else{
    do{
      if let saved=try ApplicationDataLocation.resolve(savedPath:UserDefaults.standard.string(forKey:ApplicationDataLocation.preferenceKey)){
        dataPaths=LauncherPaths(root:saved)
      }
    }catch{
      FileHandle.standardError.write(Data((error.localizedDescription+"\n").utf8));exit(78)
    }
  }
  let runtimeLocationActions = [
    "--set-runtime-root", "--reset-runtime-root", "--restore-runtime-root",
  ]
  if runtimeLocationActions.contains(where: args.contains) {
    do {
      let actions = runtimeLocationActions.filter(args.contains)
      guard actions.count == 1, let dataIndex = args.firstIndex(of: "--data-root"),
        args[dataIndex + 1] == dataPaths.root.path
      else {
        throw LauncherError.invalid(
          "Runtime location changes require exactly one action and an explicit canonical --data-root."
        )
      }
      if let index = args.firstIndex(of: "--set-runtime-root") {
        guard args.indices.contains(index + 1), args[index + 1].hasPrefix("/") else {
          throw LauncherError.invalid("--set-runtime-root requires an absolute runtime directory.")
        }
        try RuntimeLocationStore.set(URL(fileURLWithPath: args[index + 1]), paths: dataPaths)
      } else if args.contains("--restore-runtime-root") {
        try RuntimeLocationStore.restorePrevious(paths: dataPaths)
      } else {
        try RuntimeLocationStore.reset(paths: dataPaths)
      }
    } catch {
      FileHandle.standardError.write(Data((error.localizedDescription + "\n").utf8))
      exit(64)
    }
  }
  if let flag = args.firstIndex(of: "--performance-overlay-preview"), flag + 1 < args.count {
    exit(MainActor.assumeIsolated { PerformancePreview.run(directory: URL(fileURLWithPath: args[flag + 1])) })
  }
  let support = FrontendSupportPaths(paths: dataPaths)
  let project = support.codeRoot
  if args.dropFirst().first == "--import-epic-windows" || args.dropFirst().first == "--verify-epic-windows" {
    guard args.count == 4, args[3].hasPrefix("/"), !args[2].hasPrefix("-") else { return 64 }
    return EpicExternalImport.run(app: args[2], folder: args[3], paths: dataPaths, support: support,
                                  verifyOnly: args[1] == "--verify-epic-windows")
  }
  if runtimeLocationActions.contains(where: args.contains) || args.contains("--diagnostics")
    || args.contains("--frontend-self-test")
  {
    // Report generation is headless and read-only. Only an explicit location
    // action above writes its owned pointer/history; no accounts or engines run.
    let config = FrontendSupportPaths.configuration(
      paths: dataPaths, runtimeRoot: support.runtimeRoot)
    let fm = FileManager.default
    let complete =
      [
        support.sessionHost, support.overlay, support.storeBridge,
        project.appendingPathComponent("StoreBridge/supervisor.py"),
        project.appendingPathComponent("LICENSE"), project.appendingPathComponent("Docs/LICENSES.md"),
      ].allSatisfy { fm.isReadableFile(atPath: $0.path) }
      && fm.isExecutableFile(atPath: support.sessionHost.path)
    var record: [String: Any] = [
      "prefixRoot": dataPaths.root.appendingPathComponent("Prefixes").path,
      "dataRoot": dataPaths.root.path, "project": project.path,
      "codeRoot": project.path, "runtimeRoot": support.runtimeRoot.path,
      "runtimeConfiguration": config.path,
      "runtimeConfigurationAvailable": fm.isReadableFile(atPath: config.path),
      "runtimeLocationOrigin": support.runtimeLocationOrigin,
      "runtimeLocationIssue": support.runtimeLocationIssue ?? "",
      "bundledFrontend": support.isBundled, "frontendSupportAvailable": complete,
      "readyWebKitAvailable": MainActor.assumeIsolated { ReadyWebKit.available },
      "readyWebRasterPresent": fm.isExecutableFile(atPath: Bundle.main.bundleURL.appendingPathComponent("Contents/MacOS/ReadyWebRaster").path),
      "readyWebGLPresent": fm.isExecutableFile(atPath: Bundle.main.bundleURL.appendingPathComponent("Contents/MacOS/ReadyWebGL").path),
      "readyWebGPUPresent": fm.isExecutableFile(atPath: Bundle.main.bundleURL.appendingPathComponent("Contents/MacOS/ReadyWebGPU").path),
      "readyRemoteVideoPresent": Bundle.main.url(forResource: "ReadyRemote", withExtension: "js") != nil,
      "readyWebVideoPresent": fm.isExecutableFile(atPath: Bundle.main.bundleURL.appendingPathComponent("Contents/MacOS/ReadyWebVideo").path),
      "sessionHost": support.sessionHost.path, "overlay": support.overlay.path,
      "storeBridge": support.storeBridge.path,
      "readySteamHostPresent": ReadySteamHostAdapter.nativeHostBinaryURL(
        project: project, runtimeRoot: support.runtimeRoot) != nil,
      "readySteamNativeAvailable": ReadySteamBackendSelector.isNativeAvailable,
      "readySteamBackendMode": "native",
      "readySteamFrameworkPresent": ReadySteamHostAdapter.frameworkPresent(project: project),
      "readyEpicNativeAvailable": ReadyEpicBackendSelector.isNativeAvailable,
      "readyEpicABICompatible": ReadyEpicBackendSelector.isNativeABICompatible,
      "readyEpicBackendMode": "native",
      "readyXboxNativeAvailable": XboxAccountAccess.isNativeAvailable,
      "readyXboxClientConfigured": !XboxClientConfiguration().clientID.isEmpty,
    ]
    if let runtime = try? RuntimeConfiguration.read(config) {
      record["runtimeIdentity"] = runtime.runtimeIdentity
      record["runtimeGraphicsPolicy"] = runtime.graphicsPolicy
      record["wineExecutable"] = runtime.wine
    }
    do {
      let tools = try StoreToolsLocation.resolve(stateRoot: dataPaths.root, runtimeRoot: support.runtimeRoot)
      record["storeToolsRoot"] = tools.path
      record["storeToolsSelectionValid"] = true
    } catch {
      record["storeToolsSelectionValid"] = false
      record["storeToolsIssue"] = "invalid-component-selection"
    }
    record["steamServiceAvailable"] = ReadySteamBackendSelector.isNativeAvailable
    if let index = args.firstIndex(of: "--native-steam-app") {
      var available = false
      if args.indices.contains(index + 1) {
        do {
          let binding = try SteamNativeHostSelection.load(runtimeRoot: support.runtimeRoot,
            gameID: args[index + 1], stateRoot: dataPaths.root)
          _ = try binding.verifiedGameAssets()
          available = true
        } catch { record["nativeSteamBindingIssue"] = "missing-or-invalid-component" }
      }
      record["nativeSteamBindingAvailable"] = available
      record["nativeSteamComponentCheckExecutedCode"] = false
    }
    if args.contains("--diagnostics") {
      let device = MTLCreateSystemDefaultDevice()
      record["device"] = device?.name ?? "none"
      record["unifiedMemory"] = device?.hasUnifiedMemory ?? false
      record["gpuAllocatedBytes"] = device?.currentAllocatedSize ?? 0
      record["recommendedWorkingSet"] = device?.recommendedMaxWorkingSetSize ?? 0
    }
    do {
      let data = try JSONSerialization.data(withJSONObject: record, options: [.prettyPrinted, .sortedKeys])
      print(String(decoding: data, as: UTF8.self))
    } catch {
      FileHandle.standardError.write(Data((error.localizedDescription + "\n").utf8))
      return 70
    }
    if args.contains("--frontend-self-test") && !complete { exit(1) }
    if args.contains("--native-steam-app") && (record["nativeSteamBindingAvailable"] as? Bool != true) { exit(1) }
  } else {
    let app = NSApplication.shared
    app.setActivationPolicy(.regular)
    let delegate = AppDelegate(project: project, runtimeRoot: support.runtimeRoot, paths: dataPaths)
    app.delegate = delegate
    withExtendedLifetime(delegate) { app.run() }
  }
  return 0
}
