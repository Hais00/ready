// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import CoreGraphics
import Foundation
import Metal
import QuartzCore
import LauncherCore
import ReadyHostedView

/// Starts the display library and keeps its output alive across game sessions.
@MainActor
final class DisplayLibraryProbe {
  private weak var window: NSWindow?
  private let placement: HostedWindowPlacement
  private typealias ResidentSend = @convention(c) (UnsafeMutableRawPointer?, UnsafePointer<CChar>?) -> Void
  private typealias ResidentConnect = @convention(c) (UnsafeMutableRawPointer?, UnsafeMutableRawPointer?, ResidentSend?) -> Void
  private typealias ResidentReceive = @convention(c) (UnsafeMutableRawPointer?, UnsafePointer<CChar>?) -> Void
  private typealias ResidentRun = @convention(c) (
    UnsafePointer<CChar>?, UnsafePointer<UnsafePointer<CChar>?>?, Int,
    UnsafeMutableRawPointer?, ResidentConnect?, ResidentReceive?) -> Int32

  private static var residentRun: ResidentRun? {
    guard let handle = dlopen(nil, RTLD_NOW) else { return nil }
    defer { dlclose(handle) }
    guard let symbol = dlsym(handle, "ready_run_embedded_display_v1") else { return nil }
    return unsafeBitCast(symbol, to: ResidentRun.self)
  }
  static var hasResidentHost: Bool { residentRun != nil }

  // An interrupted process can be relaunched by macOS after a reboot.
  // Never automatically reclaim the same GPU in that recovery launch.
  private static let activeKey = "ready.external-display.resident-in-progress"
  private static var preferences: UserDefaults {
    if let suite = ProcessInfo.processInfo.environment["READY_DISPLAY_LIBRARY_TEST_PREFERENCES"],
       let isolated = UserDefaults(suiteName: suite) { return isolated }
    return .standard
  }

  /// An orderly quit is no interruption, even when it ends the app while the resident
  /// library still runs (closing a game and Ready together): the next start claims the card.
  static func quitInOrder() {
    guard preferences.bool(forKey: activeKey) else { return }
    preferences.removeObject(forKey: activeKey)
    preferences.synchronize()
  }

  static func recoverOnMac(_ launch: DisplayLibraryLaunch) -> Bool {
    guard launch.resident, launch.automatic, preferences.bool(forKey: activeKey) else { return false }
    preferences.removeObject(forKey: activeKey)
    return true
  }

  private var residentActive = false
  var isResidentDisplay: Bool { residentActive }
  var hasResidentOutput: Bool { residentActive && ready && finish == nil && pendingOutput == nil }
  private var pendingOutput: DisplayOutputConfiguration?

  func reconfigure(_ configuration: DisplayOutputConfiguration) -> Bool {
    var wire = configuration
    wire.scale = interfaceScale
    // The size on the same monitor in the new mode. Another one answers with
    // its own capabilities first.
    if fixedScale == nil, let outputInventory, let mode = configuration.mode,
       configuration.connector == nil || configuration.connector == outputInventory.connector,
       let monitor = outputInventory.monitor(mode: mode) {
      wire.scale = InterfaceScaleSettings.load().scale(on: monitor).effective
    }
    guard residentActive, !gameSessionActive, finish == nil, pendingOutput == nil,
          let data = try? JSONEncoder().encode(wire), data.count <= 4096,
          send("configure-output " + data.base64EncodedString()) else { return false }
    pendingOutput = configuration
    return true
  }
  var onResidentOverlayToggle: (() -> Void)?
  private(set) var residentOverlayVisible = false
  private var residentControl: (UnsafeMutableRawPointer, ResidentSend)?
  private typealias LinuxFrame = @convention(c) (UnsafeMutableRawPointer, UnsafePointer<CChar>,
    UnsafeRawPointer?, UInt32, UInt32, UInt32, UInt32) -> Int32
  private var linuxFrame: LinuxFrame?
  private(set) var linuxMode: ReadyLinuxDisplayMode?
  private var linuxLaunch: UUID?
  private typealias LinuxStart = @convention(c) (UnsafeMutableRawPointer, UnsafePointer<CChar>, UnsafeRawPointer, Int) -> Int32
  private typealias LinuxSteamStart = @convention(c) (UnsafeMutableRawPointer, UnsafePointer<CChar>,
    UnsafeRawPointer, Int, UnsafeRawPointer, Int, Int32, Int32) -> Int32
  private typealias LinuxStop = @convention(c) (UnsafeMutableRawPointer, UnsafePointer<CChar>) -> Void
  private var linuxStart: LinuxStart?
  private var linuxSteamStart: LinuxSteamStart?
  private var linuxStop: LinuxStop?
  private var linuxExit: ((Int32) -> Void)?
  var installedLaunchGeneration: UUID?
  private var installedLaunch: (() -> Void)?

  var needsGameMonitor: Bool { residentActive && macLibrary && !streamsLinux && !ready }

  func whenResidentLibraryReady(_ launch: @escaping () -> Void) {
    guard installedLaunch == nil else { return }
    installedLaunch = launch
    if needsGameMonitor, residentControl != nil { send("start-output") }
    deliverInstalledLaunch()
  }

  private func deliverInstalledLaunch() {
    guard let launch = installedLaunch, hasResidentOutput, directLibrary || linuxMode != nil,
          placement.isFullscreen, !fullscreenRequestPending, !gameSessionActive else { return }
    installedLaunch = nil
    DispatchQueue.main.async { [weak self] in
      guard let self, self.hasResidentOutput, self.directLibrary || self.linuxMode != nil, !self.gameSessionActive else { return }
      launch()
    }
  }

  var onLinuxFirstFrame: ((UUID) -> Void)?
  var onLinuxDisplayLost: ((UUID) -> Void)?
  #if DEBUG
  var onLinuxFixtureReady: ((ReadyLinuxDisplayMode) -> Void)?
  #endif

  private(set) var streamsLinux = false
  private(set) var streamsPyroWave = false
  private(set) var macLibrary = false
  /// Another process owns the card and the library draws on it by itself. Ready can start it again.
  private(set) var directLibrary = false
  /// Holds the card for the direct library and for every game, until the library ends.
  private var service: ReadyGPUService?
  var webGPUService: ReadyGPUService? { rendersLibraryOnMonitor ? service : nil }
  /// The service ended under the library and its games.
  var onServiceLoss: (() -> Void)?
  private var streamObserver: NSObjectProtocol?
  private var streamBind: BindStream?
  private var streamLayer: CAMetalLayer?
  private typealias BindStream = @convention(c) (UnsafeMutableRawPointer, UnsafePointer<CChar>,
                                                  UnsafeMutableRawPointer?, UInt32, UInt32) -> Int32

  func prepareStreamView(_ view: NSView) throws {
    guard streamsLinux else { return }
    guard linuxLaunch != nil, let mode = linuxMode, let parent = view.layer,
          let device = MTLCreateSystemDefaultDevice() else {
      throw LauncherError.unavailable(loc("Uscita Metal per PyroWave non disponibile."))
    }
    let layer = CAMetalLayer()
    layer.device = device
    layer.pixelFormat = .bgra8Unorm
    layer.framebufferOnly = false
    layer.displaySyncEnabled = true
    layer.allowsNextDrawableTimeout = true
    layer.maximumDrawableCount = 3
    layer.isOpaque = true
    layer.colorspace = CGColorSpace(name: CGColorSpace.sRGB)
    layer.frame = view.bounds
    layer.autoresizingMask = [.layerWidthSizable, .layerHeightSizable]
    layer.drawableSize = CGSize(width: Int(mode.width), height: Int(mode.height))
    parent.insertSublayer(layer, at: 0)
    streamLayer = layer
  }

  private func bindStream(_ id: UUID, _ control: UnsafeMutableRawPointer) throws {
    guard let layer = streamLayer, layer.superlayer != nil,
          let path = Bundle.main.privateFrameworksURL?.appendingPathComponent("libReadyResidentDisplay.dylib"),
          let module = dlopen(path.path, RTLD_NOLOAD | RTLD_LAZY | RTLD_FIRST) else {
      throw LauncherError.unavailable(loc("Superficie di streaming non disponibile."))
    }
    defer { dlclose(module) }
    guard let entry = dlsym(module, "ready_resident_linux_stream_v1") else {
      throw LauncherError.unavailable(loc("Modulo residente privo di PyroWave per Wine Linux."))
    }
    let bind = unsafeBitCast(entry, to: BindStream.self)
    let setting = StreamSettings.load()
    let rate = setting.requestedRate
    let status = id.uuidString.withCString {
      bind(control, $0, Unmanaged.passUnretained(layer).toOpaque(), rate, UInt32(setting.chroma))
    }
    guard status == 0 else { throw LauncherError.unavailable(loc("Avvio di PyroWave non riuscito (%1$@).", "\(status)")) }
    streamBind = bind
    streamObserver = NotificationCenter.default.addObserver(forName: StreamSettings.changed, object: nil, queue: .main) { [weak self] _ in
      MainActor.assumeIsolated {
        guard let self, self.linuxLaunch == id, let entry = self.streamBind,
              let (context, _) = self.residentControl else { return }
        let settings = StreamSettings.load()
        _ = id.uuidString.withCString {
          entry(context, $0, nil, settings.requestedRate, UInt32(settings.chroma))
        }
      }
    }
  }

  func beginLinuxDisplay(_ generation: UUID, mode: ReadyLinuxDisplayMode) throws {
    guard ready, residentActive, residentControl != nil, linuxLaunch == nil, linuxMode == mode,
          let path = Bundle.main.privateFrameworksURL?.appendingPathComponent("libReadyResidentDisplay.dylib"),
          let module = dlopen(path.path, RTLD_NOLOAD | RTLD_LAZY | RTLD_FIRST) else {
      throw LauncherError.unavailable(loc("Il monitor esterno di Ready non è disponibile."))
    }
    defer { dlclose(module) }
    guard let symbol = dlsym(module, "ready_resident_linux_frame_v1") else {
      throw LauncherError.unavailable(loc("Il modulo residente di Ready richiede il supporto per i frame Linux."))
    }
    linuxFrame = unsafeBitCast(symbol, to: LinuxFrame.self)
    if let start = dlsym(module, "ready_resident_linux_start_v1"),
       let stop = dlsym(module, "ready_resident_linux_stop_v1") {
      linuxStart = unsafeBitCast(start, to: LinuxStart.self)
      if let steam = dlsym(module, "ready_resident_linux_steam_start_v1") {
        linuxSteamStart = unsafeBitCast(steam, to: LinuxSteamStart.self)
      }
      linuxStop = unsafeBitCast(stop, to: LinuxStop.self)
    }
    linuxLaunch = generation
  }

  func runLinuxTitle(_ generation: UUID, request: Data, steam: LinuxSteamPlayLease?,
                     onExit: @escaping (Int32) -> Void) throws {
    guard linuxLaunch == generation, ready, let (control, _) = residentControl, let linuxStart,
          linuxExit == nil, !request.isEmpty else {
      throw LauncherError.unavailable(loc("La libreria non può avviare questa sessione Linux."))
    }
    if streamsLinux { try bindStream(generation, control) }
    let status = request.withUnsafeBytes { bytes in
      generation.uuidString.withCString { id -> Int32 in
        if let steam {
          guard let linuxSteamStart, !steam.payload.isEmpty else { return ENOTSUP }
          return steam.payload.withUnsafeBytes { payload in
            linuxSteamStart(control, id, bytes.baseAddress!, bytes.count, payload.baseAddress!, payload.count,
                            steam.health.fileDescriptor, steam.lifetime.fileDescriptor)
          }
        }
        return linuxStart(control, id, bytes.baseAddress!, bytes.count)
      }
    }
    guard status == 0 else {
      throw LauncherError.unavailable(loc("La GPU residente ha rifiutato la sessione Linux (codice %1$@).", "\(status)"))
    }
    // A KMS display is invisible to WindowServer. Keep the resident guest
    // interactive even when the Mac window is occluded. Both normal exit
    // and display loss consume this completion exactly once.
    let activity = ProcessInfo.processInfo.beginActivity(
      options: .userInitiated, reason: "Playing a Wine Linux title on the external display")
    linuxExit = { status in
      ProcessInfo.processInfo.endActivity(activity)
      onExit(status)
    }
  }

  func bindLinuxCounters(_ id: UUID, telemetry: GameTelemetrySession, hud: URL) -> Bool {
    typealias Bind = @convention(c) (UnsafeMutableRawPointer, UnsafePointer<CChar>,
      UnsafePointer<CChar>, UnsafePointer<CChar>, Int32) -> Int32
    guard linuxLaunch == id, linuxExit != nil, let (control, _) = residentControl,
          let path = Bundle.main.privateFrameworksURL?.appendingPathComponent("libReadyResidentDisplay.dylib"),
          let module = dlopen(path.path, RTLD_NOLOAD | RTLD_LAZY | RTLD_FIRST) else { return false }
    defer { dlclose(module) }
    guard let symbol = dlsym(module, "ready_resident_linux_stats_v1") else { return false }
    let bind = unsafeBitCast(symbol, to: Bind.self)
    let sensors: Int32 = ProcessInfo.processInfo.environment["READY_HUD_GPU_SENSORS"] == "0" ? 0 : 1
    return id.uuidString.withCString { generation in
      telemetry.path.withCString { file in
        hud.path.withCString { layers in bind(control, generation, file, layers, sensors) == 0 }
      }
    }
  }

  func updateQtHUD(_ id: UUID, bytes: Data) -> Bool {
    typealias Update = @convention(c) (UnsafeMutableRawPointer, UnsafePointer<CChar>,
      UnsafeRawPointer?, Int) -> Int32
    guard linuxLaunch == id, linuxExit != nil, let (control, _) = residentControl,
          let path = Bundle.main.privateFrameworksURL?.appendingPathComponent("libReadyResidentDisplay.dylib"),
          let module = dlopen(path.path, RTLD_NOLOAD | RTLD_LAZY | RTLD_FIRST) else { return false }
    defer { dlclose(module) }
    guard let symbol = dlsym(module, "ready_resident_linux_qt_hud_v1") else { return false }
    let update = unsafeBitCast(symbol, to: Update.self)
    return id.uuidString.withCString { generation in
      bytes.withUnsafeBytes { update(control, generation, $0.baseAddress, $0.count) == 0 }
    }
  }

  func stopLinuxTitle(_ generation: UUID) {
    guard linuxLaunch == generation, linuxExit != nil, let (control, _) = residentControl, let linuxStop else { return }
    FileHandle.standardError.write(Data("READY_LINUX_CLOSE forced=1\n".utf8))
    generation.uuidString.withCString { linuxStop(control, $0) }
  }

  func submitLinuxFrame(_ image: CGImage, generation: UUID) {
    guard generation == linuxLaunch, ready, let (control, _) = residentControl, let linuxFrame,
          let data = image.dataProvider?.data, CFDataGetLength(data) >= image.bytesPerRow * image.height else { return }
    let format: UInt32 = image.bitmapInfo.contains(.byteOrder32Little) ? 1 : 2
    let accepted = generation.uuidString.withCString {
      linuxFrame(control, $0, CFDataGetBytePtr(data), UInt32(image.width), UInt32(image.height),
                 UInt32(image.bytesPerRow), format)
    }
    if accepted == 0 { onLinuxDisplayLost?(generation) }
  }

  func endLinuxDisplay(_ generation: UUID) {
    guard generation == linuxLaunch, linuxExit == nil else { return }
    if let (control, _) = residentControl, let linuxFrame {
      _ = generation.uuidString.withCString { linuxFrame(control, $0, nil, 0, 0, 0, 0) }
    }
    if let streamObserver { NotificationCenter.default.removeObserver(streamObserver) }
    streamObserver = nil
    streamBind = nil
    streamLayer?.removeFromSuperlayer()
    streamLayer = nil
    linuxLaunch = nil
    linuxFrame = nil
    linuxStart = nil
    linuxSteamStart = nil
    linuxStop = nil
  }

  func showLinuxOverlay(_ visible: Bool) {
    guard linuxLaunch != nil else { return }
    if streamsLinux {
      residentOverlayVisible = visible
      log("pyrowave-overlay visible=\(visible ? 1 : 0)")
    } else { showResidentOverlay(visible) }
  }
  private let process = Process()
  private let input = Pipe()
  private let output = Pipe()
  private var received = Data()
  private var ready = false {
    didSet { if oldValue != ready { onPresentationChange?() } }
  }
  private var fullscreenRequestPending = false
  private var startupSpace: UUID?
  private var openedStartupSpace = false
  private var captured = false
  private var priorMouseCoalescing: Bool?
  private var monitor: Any?
  private var observers: [(NotificationCenter, NSObjectProtocol)] = []
  private let sensorOwner = UUID()
  private var finish: (() -> Void)?
  private var inputClosed = false
  private var priorMouseMoved = false
  private var sentSelfTest = false
  var skipSelfTest = false
  private var refreshScheduled = false
  private var keepSpace = false
  private(set) var outputInventory: DisplayOutputInventory?
  /// Pixels per Ready point on the monitor.
  private(set) var interfaceScale = 1.0
  var interfaceFactor: Double { library?.interfaceFactor ?? 1 }
  /// A development override of the environment ignores the settings.
  private var fixedScale: Double?

  private func describe(_ inventory: DisplayOutputInventory) {
    outputInventory = inventory
    if let monitor = inventory.monitor {
      let before = InterfaceScaleSettings.load()
      var seen = before
      seen.see(monitor)
      if seen != before { seen.save() }
    }
    updateInterfaceScale()
  }

  func updateInterfaceScale() {
    guard fixedScale == nil else { return }
    let settings = InterfaceScaleSettings.load(), scale = settings.scale(on: outputInventory?.monitor ?? settings.monitor)
    library?.hudScale = scale.effective
    let changedDensity = scale.effective != interfaceScale
    if changedDensity {
      interfaceScale = scale.effective
      send("interface-scale \(interfaceScale)")
    }
    if changedDensity || library?.interfaceFactor != scale.factor {
      library?.interfaceFactor = scale.factor
      onPresentationChange?()
    }
    scheduleLibraryRefresh()
  }
  var onInventory: ((DisplayOutputInventory) -> Void)?
  var onConfigurationRejected: (() -> Void)?
  var onUnconnectedGPU: (() -> Bool)?
  private var suspended = false
  private var allowsInterfaceInput = true
  private var gameSessionActive = false
  private var performanceObservation: PerformanceObservation?
  private var relayOverlayKeyRelease = false
  private(set) var gpuVendor: UInt32?
  private(set) var gpuRegistryID: UInt64?
  private let library: DisplayLibraryState?
  private var page = "library"
  private var game = ""
  private var launchMotion: DisplayLibraryState.LaunchMotion?
  var onAction: ((DisplayLibraryAction) -> Void)?
  /// The library cannot read the page of this surface on the card.
  var onWebPixels: ((String) -> Void)?
  var onControlInput: ((NSEvent) -> Bool)?
  var controllerCount: () -> Int = { 0 }
  var routesControlPointer: Bool { focused && captured }
  private(set) var projectionViewport: CGSize?
  static func logicalViewport(_ value: String) -> CGSize? {
    let parts = value.split(separator:",", omittingEmptySubsequences:false)
    // An 8192px mode at the smallest InterfaceScale is 16384 points.
    guard parts.count == 2, let width = Int(parts[0]), let height = Int(parts[1]),
          (300...16384).contains(width), (200...16384).contains(height) else { return nil }
    return CGSize(width:width, height:height)
  }
  var rendersLibraryOnMonitor: Bool {
    isRunning && ready && library != nil && (gameSessionActive ? !streamsLinux : !macLibrary)
  }
  var showingWebApp: Bool { page == "web" }
  var webVisible: Bool { rendersLibraryOnMonitor && focused && captured && showingWebApp }
  var onPresentationChange: (() -> Void)?
  var storeUsesKeyboard: ((NSEvent) -> Bool)?
  var webUsesKeyboard: ((NSEvent) -> Bool)?
  var webConsumesKey: ((NSEvent) -> Bool)?
  private let selfTest = ProcessInfo.processInfo.environment["READY_DISPLAY_LIBRARY_SELF_TEST"] == "1"
  private var selfTestLaunches = 0
  private let quitWhenDone = ProcessInfo.processInfo.environment["READY_DISPLAY_LIBRARY_QUIT_WHEN_DONE"] == "1"

  init(window: NSWindow, placement: HostedWindowPlacement, library: DisplayLibraryState? = nil) {
    self.window = window
    self.placement = placement
    self.library = library
    library?.onChange = { [weak self] in self?.send("model reload") }
    library?.onArtworkChange = { [weak self] in self?.updateLibrary() }
  }

  func updateLibrary() {
    // The game owns presentation. Metadata/notification changes are reflected
    // in the first Home model when the player next opens the interface.
    if gameSessionActive && !residentOverlayVisible && !allowsInterfaceInput && page != "session" && page != "game" { return }
    if ready && (gameSessionActive ? streamsLinux : macLibrary) { return }
    do { try library?.write(page: page, activeGame: game, launchMotion: launchMotion) }
    catch { log("model error=\(error.localizedDescription)") }
  }

  func scheduleLibraryRefresh() {
    guard !gameSessionActive || residentOverlayVisible || allowsInterfaceInput else { return }
    guard library != nil, isRunning, !refreshScheduled else { return }
    refreshScheduled = true
    DispatchQueue.main.async { [weak self] in
      guard let self else { return }
      self.refreshScheduled = false
      self.updateLibrary()
    }
  }

  func showLibrary() {
    guard launchMotion == nil else { updateLibrary(); return }
    page = "library"
    game = ""
    updateLibrary()
  }

  func showWebApp() {
    page = "web"
    game = ""
    updateLibrary()
    onPresentationChange?()
  }

  func setupFrame(_ name: String) {
    guard rendersLibraryOnMonitor else { return }
    send("web-frame " + name)
  }

  func storeLoginFrame(_ name: String) {
    guard rendersLibraryOnMonitor else { return }
    send("web-frame " + name)
  }

  func webFrame(_ name: String) {
    guard webVisible else { return }
    send("web-frame " + name)
  }

  func showSettingsSection(_ section: SettingsPageSection?) {
    switch section {
    case nil: page = "settings-list"
    case .overview: page = "settings"
    case .accounts: page = "accounts"
    case let section?: page = "settings-" + section.rawValue
    }
    game = ""
    updateLibrary()
  }

  func routeSocialControl(_ input: DisplayPageInput) {
    guard page == "social" else { return }
    library?.socialControls.invoke(input)
    scheduleLibraryRefresh()
  }

  func routePageControl(_ input: DisplayPageInput, modal: Bool = false) {
    if modal { library?.modalControls.invoke(input) }
    else { library?.pageControls.invoke(input) }
    updateLibrary()
  }

  func showSocial() {
    page = "social"
    game = ""
    updateLibrary()
  }

  func showDownloads() {
    page = "downloads"
    game = ""
    updateLibrary()
  }

  func showDetail(gameID: String) {
    page = "game"
    game = gameID
    updateLibrary()
  }

  func showSession(gameID: String) {
    page = "session"
    game = gameID
    updateLibrary()
  }

  func setInterfaceInputEnabled(_ enabled: Bool) {
    allowsInterfaceInput = enabled
    refreshCapture()
  }

  /// Ready's menu over a game on the same monitor. Either Wine profile.
  func showGameMenu(_ visible: Bool) {
    guard directLibrary, gameSessionActive, !streamsLinux, residentOverlayVisible != visible else { return }
    showResidentOverlay(visible)
  }

  private func showResidentOverlay(_ visible: Bool) {
    guard send("overlay \(visible ? 1 : 0)") else { return }
    residentOverlayVisible = visible
    if visible {
      observePerformance()
      window?.makeKeyAndOrderFront(nil)
    } else if directLibrary {
      // Separate titles have their own HUD subscription. The library only
      // needs the widget while the menu is actually visible.
      stopObservingPerformance()
    }
    if !visible { library?.pauseShelf() }
    setInterfaceInputEnabled(visible)
  }

  func setGameSessionActive(_ active: Bool) {
    let ended = gameSessionActive && !active
    gameSessionActive = active
    onPresentationChange?()
    updateMouseCoalescing()
    if active { selfTestLaunches += 1; library?.pauseShelf() }
    if ended, selfTest, selfTestLaunches < (Int(ProcessInfo.processInfo.environment["READY_DISPLAY_LIBRARY_SELF_TEST_LAUNCHES"] ?? "") ?? 1) {
      // The same process starts the title again from the library.
      log("synthetic-input next launch=\(selfTestLaunches + 1)")
      DispatchQueue.main.asyncAfter(deadline: .now() + 6) { [weak self] in self?.pressSelfTestPlay(attempt: 1) }
    }
    if !active {
      residentOverlayVisible = false
      stopObservingPerformance()
    }
    relayOverlayKeyRelease = false
    // Use this session's route, even when a setting for the next game has
    // changed. A game streamed to the Mac has its menu there too. Suspend
    // the external library until it can retake focus after the game.
    if directLibrary {
      if streamsLinux {
        if active { send("library 0") }
        else if ended { showLibrary(); library?.settle(); send("library 1") }
      } else {
        send(active ? "game 1" : "game 0")
      }
    }
    setInterfaceInputEnabled(!active)
    if !active { scheduleLibraryRefresh() }
  }

  func beginLaunchMotion(gameID: String, duration: Double, returning: Bool = false) {
    guard page == "game", game == gameID else { return }
    launchMotion = .init(gameID: gameID, duration: duration, returning: returning)
    updateLibrary()
  }

  func finishLaunchMotion() {
    guard launchMotion != nil else { return }
    launchMotion = nil
    updateLibrary()
  }

  nonisolated static func vendorID(_ value: String?) -> UInt32? {
    guard let vendor = value?.lowercased() else { return nil }
    switch vendor {
    case "amd": return 0x1002
    case "nvidia": return 0x10de
    default: return UInt32(vendor.hasPrefix("0x") ? String(vendor.dropFirst(2)) : vendor, radix: 16)
    }
  }

  func start(_ launch: DisplayLibraryLaunch) throws {
    process.executableURL = URL(fileURLWithPath: launch.executable)
    var environment = launch.environment
    environment["READY_LANGUAGE"] = Localization.current.rawValue
    WineNetworkPolicyFile.shared.apply(to: &environment)
    let route = ResidentVideoRoute.current
    let requested = environment["READY_DISPLAY_LIBRARY_STREAM"].flatMap(StreamSettings.Return.init(rawValue:))
    streamsLinux = launch.resident && (requested != nil || route.macGame)
    streamsPyroWave = streamsLinux && (requested ?? route.transport) == .pyrowave
    macLibrary = launch.resident && (requested != nil ? environment["READY_DISPLAY_LIBRARY_LOCAL"] != "0" : route.macLibrary)
    if launch.resident { environment["READY_DISPLAY_LIBRARY_LOCAL"] = macLibrary ? "1" : "0" }
    if streamsLinux {
      environment["READY_DISPLAY_LIBRARY_STREAM"] = (requested ?? route.transport).rawValue
      let screen = window?.screen ?? NSScreen.main
      let width = Int(screen?.frame.width ?? 1920)
      let height = Int(screen?.frame.height ?? 1080)
      let hz = max(1, screen?.maximumFramesPerSecond ?? 60)
      environment["READY_DISPLAY_LIBRARY_LINUX_STREAM_MODE"] =
        environment["READY_DISPLAY_LIBRARY_LINUX_STREAM_MODE"] ?? "\(width)x\(height)@\(hz)"
    }
    if launch.resident {
      // Read one profile for the actual route, including an explicit test
      // transport. Stage later edits until the owner is restarted.
      let output: PresentationSettings.Output = streamsLinux
        ? (streamsPyroWave ? .pyrowave : .framebuffer) : .monitor
      let inherited = ProcessInfo.processInfo.environment
      for (key, value) in PresentationSettings.load(for: output).environment {
        environment[key] = inherited[key] ?? value
      }
    }
    environment["READY_DISPLAY_LIBRARY_LINUX_EMBEDDED_PROBE"] = "0"
    #if DEBUG
    if onLinuxFixtureReady != nil { environment["READY_DISPLAY_LIBRARY_LINUX_EMBEDDED_PROBE"] = "1" }
    #endif
    if let library {
      try library.write(page: page, activeGame: game)
      library.settle()
      environment["READY_DISPLAY_LIBRARY_MODEL"] = library.model.path
      environment["READY_DISPLAY_LIBRARY_PERFORMANCE_MODEL"] = library.performanceModel.path
      if launch.resident && !macLibrary {
        DisplayColorSettings(environment: environment).apply(to: &environment)
      }
      fixedScale = environment["READY_DISPLAY_LIBRARY_SCALE"].flatMap(Double.init)
      DisplayOutputConfiguration.load().apply(to: &environment, devices: ExternalGPUMonitor.connectedHardware())
      if let scale = environment["READY_DISPLAY_LIBRARY_SCALE"].flatMap(Double.init),
         InterfaceScale.densities.contains(scale) {
        interfaceScale = scale
        library.hudScale = scale
        let interface = InterfaceScaleSettings.load()
        library.interfaceFactor = fixedScale == nil ? interface.scale(on: interface.monitor).factor : 1
      }
    }
    gpuRegistryID = environment["READY_LINUX_GPU_PCI_ID"].flatMap(UInt64.init)
    gpuVendor = Self.vendorID(environment["READY_LINUX_GPU_VENDOR"])
    if launch.resident, !macLibrary, gpuRegistryID == nil, let vendor = gpuVendor, vendor == 0x10de || vendor == 0x1002,
       let card = ExternalGPUMonitor.connectedHardware().first(where: { UInt32($0.vendorID) == vendor }) {
      // The owner opens one exact card: NVIDIA or AMD. Without it an AMD library drew in Ready's own
      // process, which then gave the card back for every game: one more driver load, detection and
      // mode change on the monitor each time (2026-12-18).
      gpuRegistryID = card.pciRegistryID
      environment["READY_LINUX_GPU_PCI_ID"] = String(card.pciRegistryID)
    }
    if let gpuRegistryID {
      gpuVendor = ExternalGPUMonitor.connectedHardware().first { $0.pciRegistryID == gpuRegistryID }.map { UInt32($0.vendorID) }
    }
    let ownerVendor = gpuVendor == 0x10de || gpuVendor == 0x1002
    directLibrary = launch.resident && !macLibrary && ownerVendor && gpuRegistryID != nil && ReadyWineRoute.packaged &&
      environment["READY_DISPLAY_LIBRARY_LINUX_EMBEDDED_PROBE"] != "1"
    if directLibrary {
      environment["READY_DISPLAY_LIBRARY_DIRECT"] = "1"
      environment["READY_LINUX_GPU_VENDOR"] = gpuVendor == 0x1002 ? "amd" : "nvidia"
    }
    if launch.resident {
      guard let run = Self.residentRun, let model = library?.model.path else {
        throw LauncherError.unavailable(loc("Il modulo residente di Ready non è disponibile."))
      }
      if directLibrary, let card = gpuRegistryID {
        let owner = try ReadyGPUService(card: card, environment: environment)
        owner.onLoss = { [weak self] in self?.onServiceLoss?() }
        environment["READY_GPU_SERVICE"] = owner.socket
        service = owner
      }
      residentActive = true
      let values = environment
      // An embedded Qt loop pumps Cocoa events while the surrounding
      // AppKit launch callback stays on the stack. Complete the native
      // Space transition before entering that loop.
      DispatchQueue.main.async { [weak self] in
        guard let self, self.residentActive else { return }
        guard self.finish == nil else { self.didExit(0); return }
        let external = self.gpuRegistryID.map { $0 != 0 } ?? (self.gpuVendor != nil)
        guard external, launch.mirror, !self.macLibrary, !self.placement.isFullscreen,
              values["READY_DISPLAY_LIBRARY_LINUX_EMBEDDED_PROBE"] != "1" else {
          self.enqueueResident(run, model: model, environment: values)
          return
        }
        self.prepareStartupSpace(run, model: model, environment: values,
                                 started: ProcessInfo.processInfo.systemUptime, retry: false)
      }
    } else {
      process.environment = environment
      process.standardInput = input
      process.standardOutput = output
      process.terminationHandler = { [weak self] task in
        let code = task.terminationStatus
        ControllerNavigation.enqueue { MainActor.assumeIsolated { self?.didExit(code) } }
      }
      output.fileHandleForReading.readabilityHandler = { [weak self] file in
        let data = file.availableData
        if data.isEmpty { file.readabilityHandler = nil; return }
        DispatchQueue.main.async { self?.receive(data) }
      }
      try process.run()
      // Never block the AppKit run loop on renderer backpressure.
      let fd = input.fileHandleForWriting.fileDescriptor
      if fcntl(fd, F_SETNOSIGPIPE, 1) == -1 || fcntl(fd, F_SETFL, O_NONBLOCK) == -1 {
        closeInput()
      }
    }
    priorMouseMoved = window?.acceptsMouseMovedEvents == true
    window?.acceptsMouseMovedEvents = true
    monitor = NSEvent.addLocalMonitorForEvents(matching: [
      .mouseMoved, .leftMouseDragged, .leftMouseDown, .leftMouseUp,
      .rightMouseDragged, .rightMouseDown, .rightMouseUp,
      .otherMouseDragged, .otherMouseDown, .otherMouseUp,
      .keyDown, .keyUp, .scrollWheel
    ]) { [weak self] event in
      MainActor.assumeIsolated { self?.route(event) == true ? nil : event }
    }
    let center = NotificationCenter.default
    if library != nil {
      let layoutObserver = center.addObserver(forName: .readyDialogContentLayoutChanged, object: nil, queue: .main) { [weak self] _ in
        MainActor.assumeIsolated { self?.scheduleLibraryRefresh() }
      }
      observers.append((center, layoutObserver))
    }
    for name in [NSWindow.didEnterFullScreenNotification, NSWindow.willExitFullScreenNotification,
                 NSWindow.didBecomeKeyNotification, NSWindow.didResignKeyNotification] {
      observe(center, name, window)
    }
    for name in [NSApplication.didBecomeActiveNotification, NSApplication.didResignActiveNotification] {
      observe(center, name, NSApp)
    }
    let workspace = NSWorkspace.shared.notificationCenter
    observe(workspace, NSWorkspace.activeSpaceDidChangeNotification, nil)
    observe(workspace, NSWorkspace.sessionDidResignActiveNotification, nil)
    observe(workspace, NSWorkspace.screensDidSleepNotification, nil)
    observe(workspace, NSWorkspace.sessionDidBecomeActiveNotification, nil)
    observe(workspace, NSWorkspace.screensDidWakeNotification, nil)
    log(launch.resident ? "launcher-start resident pid=\(getpid())" : "launcher-start helper=\(process.processIdentifier)")
  }

  private func prepareStartupSpace(_ run: @escaping ResidentRun, model: String, environment: [String: String],
                                   started: TimeInterval, retry: Bool) {
    guard residentActive else { return }
    guard finish == nil else { didExit(0); return }
    guard let window else { didExit(1); return }
    let now = ProcessInfo.processInfo.systemUptime
    if !NSApp.isActive || !window.isKeyWindow || !window.isVisible || !window.isOnActiveSpace {
      // Opened from another program, Ready may never be made active by itself:
      // ask for it once instead of only waiting.
      if !retry, now - started < 0.06 { takeFront(window, reason: "startup") }
      // The window server can still be ordering the first window. Do not
      // request another Space while the application is being activated.
      guard now - started < 2 else {
        enqueueResident(run, model: model, environment: environment)
        return
      }
      DispatchQueue.main.asyncAfter(deadline: .now() + .milliseconds(50)) { [weak self] in
        self?.prepareStartupSpace(run, model: model, environment: environment, started: started, retry: retry)
      }
      return
    }
    log("startup-space begin retry=\(retry)")
    startupSpace = placement.enter { [weak self] result in
      guard let self, self.residentActive else { return }
      self.startupSpace = nil
      guard self.finish == nil else { self.didExit(0); return }
      switch result {
      case .success:
        let ms = Int((ProcessInfo.processInfo.systemUptime - now) * 1000)
        self.log("startup-space entered ms=\(ms)")
        self.openedStartupSpace = true
        self.enqueueResident(run, model: model, environment: environment)
      case .failure(HostedWindowPlacement.Failure.failed) where !retry:
        // A rejected request has no transition in flight. A timed-out
        // request is different and must not be toggled a second time.
        DispatchQueue.main.asyncAfter(deadline: .now() + .milliseconds(250)) { [weak self] in
          self?.prepareStartupSpace(run, model: model, environment: environment, started: started, retry: true)
        }
      case .failure(let error):
        self.log("startup-space failed=\(error)")
        self.didExit(1)
      }
    }
  }

  private func enqueueResident(_ run: @escaping ResidentRun, model: String, environment: [String: String]) {
    // Do not run Qt from a main-dispatch callback: the resident session
    // must keep servicing the main queue during its entire lifetime.
    let loop = CFRunLoopGetMain()
    CFRunLoopPerformBlock(loop, CFRunLoopMode.commonModes.rawValue) { [weak self] in
      MainActor.assumeIsolated { self?.runResident(run, model: model, environment: environment) }
    }
    CFRunLoopWakeUp(loop)
  }

  private func runResident(_ run: ResidentRun, model: String, environment: [String: String]) {
    guard residentActive else { return }
    guard finish == nil else { didExit(0); return }
    let videoKeys: Set<String> = ["READY_PRESENT_MODE", "READY_SWAPCHAIN_IMAGES", "READY_RENDER_QUEUE",
                                  "READY_FRAMES_IN_FLIGHT", "READY_PRESENT_ASYNC"]
    let strings = environment.filter { $0.key.hasPrefix("READY_DISPLAY_") || videoKeys.contains($0.key) ||
      ["READY_LINUX_GPU_VENDOR", "READY_LINUX_GPU_PCI_ID", "READY_GPU_SERVICE"].contains($0.key) }
      .map { strdup("\($0.key)=\($0.value)") }
    defer { for string in strings { free(string) } }
    guard strings.allSatisfy({ $0 != nil }) else { didExit(71); return }
    let arguments: [UnsafePointer<CChar>?] = strings.map { $0.map { UnsafePointer($0) } }
    let owner = Unmanaged.passUnretained(self).toOpaque()
    Self.preferences.set(true, forKey: Self.activeKey)
    Self.preferences.synchronize()
    let code = withExtendedLifetime(self) {
      model.withCString { path in
        arguments.withUnsafeBufferPointer { env in
          run(path, env.baseAddress, env.count, owner, { raw, context, send in
            guard let raw else { return }
            MainActor.assumeIsolated {
              let probe = Unmanaged<DisplayLibraryProbe>.fromOpaque(raw).takeUnretainedValue()
              if let context, let send {
                probe.residentControl = (context, send)
                if probe.needsGameMonitor, probe.installedLaunch != nil { probe.send("start-output") }
                if probe.openedStartupSpace {
                  // If a GPU has no usable monitor, return the desktop
                  // window to its previous placement while discovery waits.
                  DispatchQueue.main.asyncAfter(deadline: .now() + 12) { [weak probe] in
                    guard let probe, probe.openedStartupSpace, !probe.ready,
                          probe.residentActive, probe.finish == nil, !probe.gameSessionActive else { return }
                    probe.openedStartupSpace = false
                    probe.placement.restore()
                  }
                }
                if probe.finish != nil { _ = probe.send("quit") }
              } else {
                probe.residentControl = nil
              }
            }
          }, { raw, line in
            guard let raw, let line else { return }
            let probe = Unmanaged<DisplayLibraryProbe>.fromOpaque(raw).takeUnretainedValue()
            let data = Data((String(cString: line) + "\n").utf8)
            DispatchQueue.main.async { [weak probe] in probe?.receive(data) }
          })
        }
      }
    }
    Self.preferences.removeObject(forKey: Self.activeKey)
    didExit(code)
  }

  private func observe(_ center: NotificationCenter, _ name: Notification.Name, _ object: Any?) {
    let token = center.addObserver(forName: name, object: object, queue: .main) { [weak self] note in
      MainActor.assumeIsolated {
        guard let self else { return }
        switch note.name {
        case NSWindow.willExitFullScreenNotification, NSWorkspace.sessionDidResignActiveNotification,
             NSWorkspace.screensDidSleepNotification:
          self.suspended = true
          self.capture(false)
        case NSWindow.didEnterFullScreenNotification, NSWorkspace.sessionDidBecomeActiveNotification,
             NSWorkspace.screensDidWakeNotification:
          self.suspended = false
          self.refreshCapture()
        case NSApplication.didBecomeActiveNotification:
          // Back from the Dock, ⌘Tab or `open`: the library window comes forward on its
          // own Space too, or nothing would reach the monitor.
          if let window = self.window, self.ready, self.placement.isFullscreen, !self.gameSessionActive,
             !window.isKeyWindow || !window.isOnActiveSpace,
             NSApp.keyWindow == nil || NSApp.keyWindow === window {
            self.takeFront(window, reason: "activated")
          }
          self.refreshCapture()
        default:
          self.refreshCapture()
        }
      }
    }
    observers.append((center, token))
  }

  private func receive(_ data: Data) {
    guard isRunning else { return }
    received.append(data)
    while let newline = received.firstIndex(of: 10) {
      let line = String(decoding: received[..<newline], as: UTF8.self)
      received.removeSubrange(...newline)
      guard line.hasPrefix("READY_DISPLAY_LIBRARY ") else { continue }
      let sensorPrefix = "READY_DISPLAY_LIBRARY gpu-sensors "
      if line.hasPrefix(sensorPrefix) {
        if let profile = GPUCounterProfile(wire: String(line.dropFirst(sensorPrefix.count))) {
          PerformanceMonitor.shared.acquire(profile, owner: sensorOwner)
        }
        continue
      }
      let inventoryPrefix = "READY_DISPLAY_LIBRARY display-capabilities "
      if line.hasPrefix(inventoryPrefix) {
        let data = Data(line.dropFirst(inventoryPrefix.count).utf8)
        if let inventory = try? JSONDecoder().decode(DisplayOutputInventory.self, from: data) {
          describe(inventory)
          onInventory?(inventory)
        }
        continue
      }
      let prefix = "READY_DISPLAY_LIBRARY action "
      if line.hasPrefix(prefix) {
        let data = Data(line.dropFirst(prefix.count).utf8)
        if let action = try? JSONDecoder().decode(DisplayLibraryAction.self, from: data) {
          handle(action)
        }
        continue
      }
      log(line)
      #if DEBUG
      if line == "READY_DISPLAY_LIBRARY linux-offscreen-ready", let run = onLinuxFixtureReady,
         let mode = linuxMode, linuxLaunch == nil, finish == nil {
        ready = true
        run(mode)
        continue
      }
      #endif
      if line == "READY_DISPLAY_LIBRARY configuration-rejected" {
        pendingOutput = nil
        onConfigurationRejected?()
      } else if line == "READY_DISPLAY_LIBRARY configuration-applied" {
        pendingOutput?.save()
        pendingOutput = nil
      } else if (line == "READY_DISPLAY_LIBRARY visible" || line == "READY_DISPLAY_LIBRARY mac-ready"), !ready, finish == nil {
        openedStartupSpace = false
        ready = true
        ReadyWineRoute.libraryOnMonitor = !macLibrary
        enterFullscreen()
      } else if line.hasPrefix("READY_DISPLAY_LIBRARY linux-mode ") {
        let fields = line.split(separator: " ")
        if fields.count == 5, let width = UInt32(fields[2]), let height = UInt32(fields[3]),
           let rate = UInt32(fields[4]), (1...8192).contains(width), (1...8192).contains(height),
           (1000...1_000_000).contains(rate) {
          linuxMode = ReadyLinuxDisplayMode(width: width, height: height, refreshHz: (rate + 500) / 1000)
        } else { linuxMode = nil }
        deliverInstalledLaunch()
      } else if linuxLaunch != nil && line == "READY_DISPLAY_LIBRARY linux-qt-hud" {
        observePerformance()
      } else if let id = linuxLaunch, line == "READY_DISPLAY_LIBRARY linux-first-frame " + id.uuidString {
        onLinuxFirstFrame?(id)
      } else if let id = linuxLaunch, line.hasPrefix("READY_DISPLAY_LIBRARY linux-exit ") {
        let fields = line.split(separator: " ")
        if fields.count == 4, fields[2] == id.uuidString, let status = Int32(fields[3]) {
          let callback = linuxExit
          linuxExit = nil
          callback?(status)
        }
      } else if line == "READY_DISPLAY_LIBRARY unavailable", ready {
        ready = false
        ReadyWineRoute.libraryOnMonitor = false
        linuxMode = nil
        outputInventory = nil
        if let id = linuxLaunch { onLinuxDisplayLost?(id) }
        capture(false)
        window?.makeFirstResponder(window?.contentView)
      }
    }
  }

  private func enterFullscreen() {
    // The DP link can recover while AppKit is still entering its Space.
    // Reuse that request so a second "visible" cannot cancel the display.
    guard !fullscreenRequestPending else { return }
    fullscreenRequestPending = true
    placement.enter { [weak self] result in
      guard let self else { return }
      self.fullscreenRequestPending = false
      guard self.ready, self.isRunning, self.finish == nil else { return }
      switch result {
      case .success:
        self.log("fullscreen space=\(self.window?.isOnActiveSpace == true)")
        // The library is on the monitor: Ready takes pad, mouse and keyboard at once.
        if let window = self.window, !self.gameSessionActive,
           !NSApp.isActive || !window.isKeyWindow || !window.isOnActiveSpace {
          self.takeFront(window, reason: "library-visible")
        }
        self.refreshCapture()
        self.deliverInstalledLaunch()
        self.log("connected-controllers=\(self.controllerCount())")
      case .failure(let error):
        self.log("fullscreen failed=\(error)")
        self.stop {}
      }
    }
  }

  private func observePerformance() {
    guard let library, performanceObservation == nil else { return }
    performanceObservation = PerformanceMonitor.shared.observe(directLibrary ? .mirror : .selected) { [weak self, weak library] snapshot in
      MainActor.assumeIsolated {
        guard let self, self.performanceObservation != nil else { return }
        do { try library?.writePerformance(snapshot) }
        catch { self.log("performance model error=\(error.localizedDescription)") }
      }
    }
  }

  private func stopObservingPerformance() {
    guard let performanceObservation else { return }
    performanceObservation.invalidate()
    self.performanceObservation = nil
    do { try library?.writePerformance(nil) }
    catch { log("performance model error=\(error.localizedDescription)") }
  }

  private func handle(_ action: DisplayLibraryAction) {
    // The initial resize can arrive before input focus. No user command
    // should run until the window actually has control of that monitor.
    if action.name == "viewport" {
      guard let size = Self.logicalViewport(action.value), size != projectionViewport else { return }
      projectionViewport = size
      onPresentationChange?()
      return
    }
    if action.name == "web-pixels" {
      onWebPixels?(action.value)
      return
    }
    guard focused else {
      log("action dropped name=\(action.name) (window not focused)")
      return
    }
    onAction?(action)
  }

  private var focused: Bool {
    !(gameSessionActive ? streamsLinux : macLibrary) && ready && !suspended && allowsInterfaceInput && placement.isFullscreen && NSApp.isActive
      && window?.isKeyWindow == true && window?.isOnActiveSpace == true
  }

  private func refreshCapture() { capture(focused) }

  private func takeFront(_ window: NSWindow, reason: String) {
    log("take-front reason=\(reason) active=\(NSApp.isActive ? 1 : 0) key=\(window.isKeyWindow ? 1 : 0) space=\(window.isOnActiveSpace ? 1 : 0)")
    window.makeKeyAndOrderFront(nil)
    if !NSApp.isActive { NSApp.activate(ignoringOtherApps: true) }
  }

  /// AppKit can batch mouse moves at the Mac screen's refresh rate. While the
  /// library captures the mouse, the external renderer consumes relative input
  /// on its own clock; during a game session the game view forwards every move
  /// to the guest as it arrives. Either way coalescing is off, and the value
  /// that was there before comes back when neither applies any more.
  private func updateMouseCoalescing() {
    if captured || gameSessionActive {
      guard priorMouseCoalescing == nil else { return }
      priorMouseCoalescing = NSEvent.isMouseCoalescingEnabled
      NSEvent.isMouseCoalescingEnabled = false
    } else {
      releaseMouseCoalescing()
    }
  }

  private func releaseMouseCoalescing() {
    guard let previous = priorMouseCoalescing else { return }
    NSEvent.isMouseCoalescingEnabled = previous
    priorMouseCoalescing = nil
  }

  private func capture(_ enabled: Bool) {
    guard captured != enabled else { return }
    if enabled {
      // Shared with a game view's relative mouse: the pointer stays detached while either holds it.
      guard ReadyMousePointerDetach() else {
        log("capture failed")
        return
      }
      NSCursor.hide()
    } else {
      ReadyMousePointerAttach()
      NSCursor.unhide()
    }
    captured = enabled
    onPresentationChange?()
    updateMouseCoalescing()
    send("focus \(enabled ? 1 : 0)")
    log("capture=\(enabled)")
    if enabled { scheduleSelfTest() }
  }

  private func route(_ event: NSEvent) -> Bool {
    let inLauncherWindow = event.window === window || event.window == nil
    if gameSessionActive && (inLauncherWindow || (residentActive && NSApp.isActive)) {
      if event.type == .keyDown, HostedGameOverlay.isToggleShortcut(event) {
        if residentActive && (event.isARepeat || relayOverlayKeyRelease) { return true }
        relayOverlayKeyRelease = true
        if residentActive { onResidentOverlayToggle?(); return true }
        return false
      }
      if event.type == .keyUp, event.keyCode == 49, relayOverlayKeyRelease {
        relayOverlayKeyRelease = false
        return residentActive
      }
    }
    guard inLauncherWindow, focused else { return false }
    // Keep login keystrokes inside WebKit, never on the display channel.
    if (event.type == .keyDown || event.type == .keyUp), storeUsesKeyboard?(event) == true { return false }
    if (event.type == .keyDown || event.type == .keyUp || event.type == .scrollWheel),
       onControlInput?(event) == true { return true }
    // The second web overlay press occurs on Home, before the Qt client
    // gets the key. A live game's shortcut has already been handled above.
    if (event.type == .keyDown || event.type == .keyUp),
       webVisible || (!gameSessionActive && event.keyCode == 49) {
      if webConsumesKey?(event) == true { return true }
      if webVisible && webUsesKeyboard?(event) == true { return false }
    }
    switch event.type {
    case .mouseMoved, .leftMouseDragged, .rightMouseDragged, .otherMouseDragged:
      guard captured else { return false }
      // Preserve the hardware sample time when the run loop delivers
      // several relative movements together. Keep the helper wire format.
      let movement = "mouse \(event.deltaX) \(event.deltaY)"
      send(residentActive ? "\(movement) \(event.timestamp)" : movement)
    case .leftMouseDown: send("button left 1 \(event.clickCount == 2 ? 2 : 1)")
    case .leftMouseUp: send("button left 0")
    case .rightMouseDown: send("button right 1 \(event.clickCount == 2 ? 2 : 1)")
    case .rightMouseUp: send("button right 0")
    case .otherMouseDown, .otherMouseUp:
      guard event.buttonNumber == 2 else { return false }
      send("button middle \(event.type == .otherMouseDown ? 1 : 0)")
    case .scrollWheel:
      guard captured else { return false }
      let precise = event.hasPreciseScrollingDeltas
      let factor: CGFloat = precise ? 1 : 24
      let x = event.scrollingDeltaX * factor, y = event.scrollingDeltaY * factor
      guard x.isFinite, y.isFinite else { return false }
      // AppKit already applies the user's natural scroll direction.
      // Keep the original pixel-only protocol for standalone helpers.
      if !residentActive { return send("wheel \(x) \(y)") }
      let phase: String
      if !precise { phase = "step" }
      else if event.phase == .cancelled || event.momentumPhase == .cancelled ||
                event.momentumPhase == .ended { phase = "end" }
      else if event.momentumPhase == .began { phase = "begin" }
      else if event.momentumPhase == .changed { phase = "momentum" }
      else if event.phase == .ended { phase = "end" }
      else if event.phase == .began || event.phase == .mayBegin { phase = "begin" }
      else if event.phase == .changed || event.phase == .stationary { phase = "update" }
      else { phase = "pixel" }
      return send("wheel \(x) \(y) \(phase) \(event.timestamp)")
    case .keyDown, .keyUp:
      let command = event.modifierFlags.contains(.command)
      let characters = command ? (event.charactersIgnoringModifiers ?? "").lowercased() : event.characters ?? ""
      if command {
        guard library != nil else { return false }
        if characters == "f" {
          if event.type == .keyDown { send("shortcut search") }
          return true
        }
        guard ["a", "c", "v", "x", "z"].contains(characters) else { return false }
      }
      let text = Data(characters.utf8.prefix(128)).base64EncodedString()
      let shift = event.modifierFlags.contains(.shift) ? 1 : 0
      let alt = event.modifierFlags.contains(.option) ? 2 : 0
      let control = event.modifierFlags.contains(.control) ? 4 : 0
      let modifiers = shift | alt | control | (command ? 8 : 0)
      send("key \(event.keyCode) \(event.type == .keyDown ? 1 : 0) \(text.isEmpty ? "-" : text) \(modifiers)")
    default: return false
    }
    return true
  }

  /// Qt draws the game's page on the external display; a game streamed to the Mac has the Mac's page.
  var drawsControllers: Bool { residentActive && isRunning && !streamsLinux && library != nil }
  func send(_ message: DisplayControllerMessage) {
    guard drawsControllers, residentOverlayVisible else { return }
    send(message.line)
  }

  // MARK: On-screen keyboard

  /// ReadyKeyboard.qml draws what the Mac would.
  func show(_ keyboard: KeyboardPicture) {
    guard library != nil, let line = Self.line(keyboard) else { return }
    send("keyboard " + line)
  }
  func closeKeyboard(leaving: Bool) {
    guard library != nil else { return }
    send(leaving ? "keyboard {\"left\":true}" : "keyboard {}")
  }
  func show(_ focus: KeyboardFocus) {
    guard library != nil, let line = Self.line(focus) else { return }
    send("keyboard-focus " + line)
  }
  private static func line<T: Encodable>(_ value: T) -> String? {
    (try? JSONEncoder().encode(value)).map { String(decoding: $0, as: UTF8.self) }
  }
  /// For the text field of the monitor's own scene, with macOS key codes.
  func type(_ command: OnScreenKeyboard.Command) {
    guard focused, library != nil else { return }
    let code: Int, text: String
    switch command {
    case .insert(let value): (code, text) = (value == " " ? 49 : -1, value)
    case .deleteBackward: (code, text) = (51, "")
    case .left: (code, text) = (123, "")
    case .right: (code, text) = (124, "")
    case .enter: (code, text) = (36, "\r")
    case .close: return
    }
    send("type \(code) \(text.isEmpty ? "-" : Data(text.utf8).base64EncodedString())")
  }

  func routeSettingsTab(_ step: Int) -> Bool {
    guard focused, library != nil else { return false }
    return send(step < 0 ? "controller tab-previous" : "controller tab-next")
  }

  func routeAlphabet() -> Bool {
    guard focused, library != nil else { return false }
    return send("controller alphabet")
  }

  func routeController(_ action: ControllerNavigation.Action, source: String = "controller") -> Bool {
    guard focused else { return false }
    let verb: String
    switch action {
    case .move(.left): verb = "left"
    case .move(.right): verb = "right"
    case .move(.up): verb = "up"
    case .move(.down): verb = "down"
    case .activate: verb = "activate"
    case .cancel: verb = "cancel"
    case .profiles:
      guard library != nil else { return false }
      send("shortcut profiles")
      return true
    default: return false
    }
    send("\(source) \(verb)")
    return true
  }

  @discardableResult private func send(_ line: String) -> Bool {
    if residentActive {
      guard let (context, send) = residentControl else { return false }
      line.withCString { send(context, $0) }
      return true
    }
    guard process.isRunning, !inputClosed else { return false }
    let data = Data((line + "\n").utf8)
    return data.withUnsafeBytes { bytes in
      guard let base = bytes.baseAddress else { return false }
      return Darwin.write(input.fileHandleForWriting.fileDescriptor, base, bytes.count) == bytes.count
    }
  }

  private func scheduleSelfTest() {
    guard selfTest, captured, !skipSelfTest, !sentSelfTest,
          !CommandLine.arguments.contains("--launch-installed-game") else { return }
    sentSelfTest = true
    let view = ProcessInfo.processInfo.environment["READY_DISPLAY_LIBRARY_SELF_TEST_VIEW"] ?? ""
    log("synthetic-input begin")
    if library != nil, ["game", "game-launch", "settings", "accounts", "store-popup", "runtime", "display", "display-scale", "downloads", "import", "social", "options"].contains(view) {
      DispatchQueue.main.asyncAfter(deadline: .now() + 0.4) { [weak self] in
        switch view {
        case "game", "game-launch": self?.postKey(36, characters: "\r")
        case "options": self?.postKey(49, characters: " ")
        case "downloads": self?.postMouse(dx: -924, dy: 389)
        case "import": self?.postMouse(dx: -924, dy: 447)
        case "social": self?.postMouse(dx: -924, dy: 331)
        default: self?.postMouse(dx: -924, dy: 505)
        }
      }
      if view == "game-launch" {
        DispatchQueue.main.asyncAfter(deadline: .now() + 1.15) { [weak self] in
          self?.pressSelfTestPlay(attempt: 1)
        }
      }
      if ["accounts", "store-popup", "runtime", "display", "display-scale"].contains(view) {
        DispatchQueue.main.asyncAfter(deadline: .now() + 1.15) { [weak self] in
          let offset: Int64 = view == "runtime" ? 378 : (view == "display" || view == "display-scale") ? 476 : 187
          self?.postMouse(dx: offset, dy: -880)
        }
      }
      if view == "store-popup" {
        DispatchQueue.main.asyncAfter(deadline: .now() + 1.8) { [weak self] in
          self?.postMouse(dx: 127, dy: 268)
        }
      }
      if view == "display-scale" {
        for (delay, dx, dy) in [(1.75, Int64(-62), Int64(295)), (2.05, 0, 93), (2.40, 1360, -30)] {
          DispatchQueue.main.asyncAfter(deadline: .now() + delay) { [weak self] in
            self?.postMouse(dx: dx, dy: dy)
          }
        }
      }
      return
    }
    DispatchQueue.main.asyncAfter(deadline: .now() + 0.4) { [weak self] in
      self?.postMouse(dx: 32, dy: -12)
    }
    DispatchQueue.main.asyncAfter(deadline: .now() + 1.0) { [weak self] in
      self?.postKey(124, characters: "\u{F703}")
      self?.postKey(36, characters: "\r")
    }
    DispatchQueue.main.asyncAfter(deadline: .now() + 1.6) { [weak self] in
      _ = self?.routeController(.move(.left), source: "test-controller")
      _ = self?.routeController(.activate, source: "test-controller")
    }
  }

  /// Presses Play on the game page. Synthetic keys are dropped while the
  /// window is not focused (a display recovery can take focus away briefly),
  /// so the test presses again until the game session starts.
  private func pressSelfTestPlay(attempt: Int) {
    guard selfTest, !gameSessionActive, isRunning, attempt <= 8 else { return }
    if focused {
      log("synthetic-input play attempt=\(attempt)")
      postKey(123, characters: "\u{F702}")
      postKey(36, characters: "\r")
    }
    DispatchQueue.main.asyncAfter(deadline: .now() + 2.5) { [weak self] in
      self?.pressSelfTestPlay(attempt: attempt + 1)
    }
  }

  private func postMouse(dx: Int64, dy: Int64) {
    guard focused, let moved = CGEvent(mouseEventSource: nil, mouseType: .mouseMoved,
      mouseCursorPosition: .zero, mouseButton: .left) else { return }
    moved.setIntegerValueField(.mouseEventDeltaX, value: dx)
    moved.setIntegerValueField(.mouseEventDeltaY, value: dy)
    if let event = NSEvent(cgEvent: moved) { NSApp.postEvent(event, atStart: false) }
    for type in [NSEvent.EventType.leftMouseDown, .leftMouseUp] {
      if let event = NSEvent.mouseEvent(with: type, location: .zero, modifierFlags: [],
          timestamp: ProcessInfo.processInfo.systemUptime, windowNumber: window?.windowNumber ?? 0,
          context: nil, eventNumber: 0, clickCount: 1, pressure: type == .leftMouseDown ? 1 : 0) {
        NSApp.postEvent(event, atStart: false)
      }
    }
  }

  private func postKey(_ code: UInt16, characters: String) {
    guard focused else { return }
    for type in [NSEvent.EventType.keyDown, .keyUp] {
      if let event = NSEvent.keyEvent(with: type, location: .zero, modifierFlags: [],
          timestamp: ProcessInfo.processInfo.systemUptime, windowNumber: window?.windowNumber ?? 0,
          context: nil, characters: characters, charactersIgnoringModifiers: characters,
          isARepeat: false, keyCode: code) {
        NSApp.postEvent(event, atStart: false)
      }
    }
  }

  private func closeInput() {
    guard !inputClosed else { return }
    inputClosed = true
    input.fileHandleForWriting.closeFile()
  }

  var isRunning: Bool { residentActive || process.isRunning }

  func stop(keepSpace: Bool = false, _ completion: @escaping () -> Void) {
    self.keepSpace = keepSpace
    ready = false
    capture(false)
    guard isRunning else { completion(); return }
    finish = completion
    if let request = startupSpace {
      placement.cancelPending(request)
      return
    }
    if residentActive { send("quit") }
    else { closeInput() }
  }

  private func didExit(_ code: Int32) {
    PerformanceMonitor.shared.release(owner: sensorOwner)
    pendingOutput = nil
    linuxMode = nil
    if let id = linuxLaunch { onLinuxDisplayLost?(id) }
    let ended = linuxExit
    linuxExit = nil
    residentActive = false
    residentControl = nil
    ready = false
    ended?(-ENODEV)
    capture(false)
    // The integration may drop this probe now, before the session ends:
    // do not leave the app-wide setting behind with it.
    releaseMouseCoalescing()
    if !keepSpace {
      placement.restore()
      ReadyWineRoute.libraryOnMonitor = false
    }
    if let monitor { NSEvent.removeMonitor(monitor); self.monitor = nil }
    window?.acceptsMouseMovedEvents = priorMouseMoved
    for (center, token) in observers { center.removeObserver(token) }
    observers.removeAll()
    output.fileHandleForReading.readabilityHandler = nil
    library?.onArtworkChange = nil
    stopObservingPerformance()
    library?.close()
    onPresentationChange?()
    log("display-exit code=\(code)")
    let completion = finish
    finish = nil
    let proceed = { [self] in
      if let completion { completion() }
      else if code == 2 && onUnconnectedGPU?() == true { return }
      if quitWhenDone { NSApp.terminate(nil) }
    }
    // The card is free when the service has ended.
    if let service { self.service = nil; service.stop(proceed) } else { proceed() }
  }

  private func log(_ line: String) {
    FileHandle.standardError.write(Data(("READY_DISPLAY_PROBE " + line + "\n").utf8))
  }
}
