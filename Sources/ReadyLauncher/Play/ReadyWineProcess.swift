// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import Darwin
import LauncherCore
import QuartzCore
import ReadyHostedView

/// Which process holds the card of a title. Never Ready: it keeps the window, the interface and the
/// input, and holds neither the card nor a Vulkan object of the game.
struct ReadyWineRoute {
  /// Nil: no card, the Mac's own GPU through KosmicKrisp. A route only for a Linux title.
  let card: ExternalGPUDeviceInfo?
  /// The picture goes to the card's own monitor, not to the Mac.
  let monitor: Bool
  /// The service that holds the card for the library too. The title joins it.
  let service: String?
  /// Wine is a client of an owner, the service or one for this title alone. Otherwise Wine's process
  /// holds the card: for one the owner does not serve yet, or its monitor without the service.
  var shared: Bool { service != nil || (ownerServes && !monitor && Self.packaged) }

  /// A Linux title joins the service, or starts one for itself when there is none.
  var sharedLinux: Bool { shared || (Self.perProcess && ownerServes && Self.packaged) }
  /// Cards whose clients the owner serves: NVIDIA (RM) and AMD (amdgpu), on the Mac and on the card's monitor.
  var ownerServes: Bool { card?.vendorID == 0x10de || card?.vendorID == 0x1002 }
  /// Each process of a Linux title opens the driver for itself. READY_LINUX_PER_PROCESS=0: the first one draws for all.
  static let perProcess = ProcessInfo.processInfo.environment["READY_LINUX_PER_PROCESS"] != "0"

  static let packaged = ["Helpers/ReadyGPUOwner", "Frameworks/ReadyGPUOwner.dylib", "Frameworks/ReadyGPUClient.dylib"]
    .allSatisfy { FileManager.default.isReadableFile(atPath: Bundle.main.bundleURL.appendingPathComponent("Contents/" + $0).path) }

  /// The library is on the card's monitor, so an automatic game goes there too. Main thread.
  nonisolated(unsafe) static var libraryOnMonitor = false

  /// A Linux title on the Mac's own GPU: the same renderer as on a card, with nothing to own.
  static let apple = ReadyWineRoute()
  private init() {
    card = nil
    monitor = false
    service = nil
  }

  private static func switches(profile: UUID, game: Game) -> [String: String] {
    var environment = SessionManager.developmentEngineOverrides
    EngineGPUChoice.load(profile: profile, gameID: game.id).apply(to: &environment)
    return environment
  }

  /// Whether a Linux title uses the Vulkan prefix, also while the card it is set to is not connected.
  static func linuxTitleUsesVulkan(profile: UUID, game: Game, root: URL) -> Bool {
    switches(profile: profile, game: game)["READY_WINE_GPU"] == "1" || linuxTitle(profile: profile, game: game, root: root) != nil
  }

  /// Where a Linux title of this profile draws. Nil: on the Mac's GPU with DXMT, or nowhere when its card is missing.
  static func linuxTitle(profile: UUID, game: Game, root: URL) -> ReadyWineRoute? {
    let environment = switches(profile: profile, game: game)
    if let route = ReadyWineRoute(environment) { return route }
    guard environment["READY_WINE_GPU"] != "1" else { return nil }
    let home = root.appendingPathComponent(LinuxWinePrefix.home(profile: profile, store: game.store, appID: game.storeID), isDirectory: true)
    return EngineRendererChoice.resolved(profile: profile, gameID: game.id, wine: .linux, gpu: .apple,
                                         current: ReadyLinuxWineProfile.lastRenderer(home: home)) == .vulkan ? apple : nil
  }

  /// For a title with these engine switches. Nil: it uses the Mac's GPU.
  init?(_ environment: [String: String]) {
    guard environment["READY_WINE_GPU"] != "0" else { return nil }
    let id = environment["READY_LINUX_GPU_PCI_ID"].flatMap(UInt64.init)
    let vendor = DisplayLibraryProbe.vendorID(environment["READY_LINUX_GPU_VENDOR"])
    let cards = EngineGPUChoice.supported(ExternalGPUMonitor.connectedHardware()).filter { one in
      (id == nil || one.pciRegistryID == id) && (vendor == nil || UInt32(one.vendorID) == vendor)
    }
    guard let card = Self.first(cards, library: { Self.libraryOnMonitor && ReadyGPUService.socket(for: $0) != nil }) else { return nil }
    self.card = card
    service = ReadyGPUService.socket(for: card.pciRegistryID)
    switch EngineVideoOutput.current {
    case .mac: monitor = false
    case .monitor: monitor = true
    case .automatic: monitor = Self.libraryOnMonitor
    }
  }

  /// With several cards to choose from: the one that already shows the library, then NVIDIA.
  static func first(_ cards: [ExternalGPUDeviceInfo], library: (UInt64) -> Bool) -> ExternalGPUDeviceInfo? {
    cards.first { library($0.pciRegistryID) } ?? cards.first { $0.vendorID == 0x10de } ?? cards.first
  }

  /// Ready needs a card only for what it draws on that card's monitor.
  static var libraryNeedsNoCard: Bool { ResidentVideoRoute.current.macLibrary && Self([:]) != nil }

  var selection: [String: String] {
    guard let card else { return ["READY_WINE_GPU": "0", "READY_APPLE_VULKAN": "1"] }
    return ["READY_WINE_GPU": "1", "READY_LINUX_GPU_VENDOR": card.vendorID == 0x10de ? "nvidia" : "amd",
            "READY_LINUX_GPU_PCI_ID": String(card.pciRegistryID)]
  }

  /// What a Darwin Wine title needs. ReadySessionHost stays its supervisor, above the owner.
  var engineEnvironment: [String: String] {
    if let service {
      return selection.merging(["READY_SEPARATE_WINE": "1", "READY_GPU_SERVICE": service,
                                "READY_VULKAN_PRESENT": monitor ? "display" : "pyrowave"]) { $1 }
    }
    if shared && !monitor { return selection.merging(["READY_SEPARATE_WINE": "1", "READY_VULKAN_PRESENT": "pyrowave"]) { $1 } }
    // Each Windows process opens the driver for itself, through a service of the title's own.
    let family = Self.perProcess && ownerServes && Self.packaged
    if family && !monitor { return selection.merging(["READY_SEPARATE_WINE": "1", "READY_VULKAN_PRESENT": "pyrowave"]) { $1 } }
    guard monitor else { return selection }
    // The game keeps the mode and the output the user chose for the library,
    // unless its own settings name another mode (ReadyWineLauncher.m).
    var values = selection.merging(["READY_VULKAN_PRESENT": "display"]) { $1 }
    if family { values.merge(["READY_SEPARATE_WINE": "1", "READY_TITLE_MONITOR": "1"]) { $1 } }
    let saved = DisplayOutputConfiguration.load()
    guard let card, saved.isFor(card) else { return values }
    if let mode = saved.mode { values["READY_DISPLAY_LIBRARY_MODE"] = mode }
    if let connector = saved.connector { values["READY_DISPLAY_CONNECTOR"] = connector }
    return values
  }
}

/// A Linux title in a process of its own, with its own driver and Vulkan device.
/// The process this class starts becomes the owner of the card (Engine/Host/ReadySeparateWine.m) and
/// starts Wine as its client, or runs Wine and holds the card itself. It ends after the card is free.
@MainActor final class ReadyWineProcess {
  /// Ready's own environment as it started. The library changes it for itself while it runs.
  nonisolated static let inherited = ProcessInfo.processInfo.environment
  /// The screen a Linux title sees on the Mac: the one the window is on, in points for a picture that a card
  /// sends here and in the panel's own pixels for one drawn here, or the development override.
  static func mode(for window: NSWindow?, route: ReadyWineRoute) -> ReadyLinuxDisplayMode {
    if let text = ProcessInfo.processInfo.environment["READY_DISPLAY_LIBRARY_LINUX_STREAM_MODE"] {
      let part = text.split(whereSeparator: { "x@".contains($0) }).compactMap { UInt32($0) }
      if part.count == 3 { return ReadyLinuxDisplayMode(width: part[0], height: part[1], refreshHz: part[2]) }
    }
    let screen = window?.screen ?? NSScreen.main
    if route.card == nil, let screen, let panel = pixels(of: screen) {
      return ReadyLinuxDisplayMode(width: panel.width, height: panel.height, refreshHz: UInt32(max(1, screen.maximumFramesPerSecond)))
    }
    return ReadyLinuxDisplayMode(width: UInt32(screen?.frame.width ?? 1920), height: UInt32(screen?.frame.height ?? 1080),
                                 refreshHz: UInt32(max(1, screen?.maximumFramesPerSecond ?? 60)))
  }

  /// As the Darwin Wine sees it (READY_WINE_SCREEN=mac): the largest native mode, else what is on screen now.
  private static func pixels(of screen: NSScreen) -> (width: UInt32, height: UInt32)? {
    guard let id = screen.deviceDescription[NSDeviceDescriptionKey("NSScreenNumber")] as? CGDirectDisplayID else { return nil }
    let options = [kCGDisplayShowDuplicateLowResolutionModes: true] as CFDictionary
    let native = (CGDisplayCopyAllDisplayModes(id, options) as? [CGDisplayMode])?
      .filter { $0.ioFlags & UInt32(kDisplayModeNativeFlag) != 0 }.max { $0.pixelWidth * $0.pixelHeight < $1.pixelWidth * $1.pixelHeight }
    guard let mode = native ?? CGDisplayCopyDisplayMode(id), mode.pixelWidth >= 320, mode.pixelHeight >= 200 else { return nil }
    return (UInt32(mode.pixelWidth), UInt32(mode.pixelHeight))
  }

  private let mode: ReadyLinuxDisplayMode
  private let folder: URL
  private let route: ReadyWineRoute
  private weak var view: ReadyLinuxGameView?
  private var remote: CALayer?
  private var listener: Int32 = -1
  private var connection: Int32 = -1
  private var accepts: DispatchSourceRead?
  private var reads: DispatchSourceRead?
  private let writes = DispatchQueue(label: "app.ready.wine-process")
  private var received = Data()
  private var owner: Process?
  private var generation: UUID?
  private var status: Int32?
  private var completion: ((Int32) -> Void)?
  private var observers: [NSObjectProtocol] = []
  private var activity: NSObjectProtocol?
  private(set) var winePID: pid_t?
  var supervisorPID: pid_t? { owner?.processIdentifier }
  var onFirstFrame: (() -> Void)?
  var caches: [String: String] = [:]
  var telemetryPath: String?

  init(mode: ReadyLinuxDisplayMode, folder: URL, route: ReadyWineRoute) {
    self.mode = mode
    self.folder = folder
    self.route = route
  }

  func start(_ generation: UUID, request: Data, steam: LinuxSteamPlayLease?, view: ReadyLinuxGameView, completion: @escaping (Int32) -> Void) throws {
    guard self.generation == nil, !request.isEmpty, let executable = Bundle.main.executableURL else { throw LauncherError.busy }
    let model = folder.appendingPathComponent("library.json")
    try AtomicFile.writePrivate(Data("{}".utf8), to: model)
    let settings = StreamSettings.load()
    var display = PresentationSettings.load(for: route.monitor ? .monitor : .pyrowave).environment
    for (key, value) in Self.inherited where key.hasPrefix("READY_DISPLAY_") || display[key] != nil {
      display[key] = value
    }
    display["READY_DISPLAY_LIBRARY_LINUX_EMBEDDED_PROBE"] = "0"
    if route.monitor {
      for key in ["READY_DISPLAY_LIBRARY_STREAM", "READY_DISPLAY_LIBRARY_LINUX_STREAM_MODE"] { display.removeValue(forKey: key) }
      display["READY_DISPLAY_LIBRARY_LOCAL"] = "0"
      DisplayOutputConfiguration.load().apply(to: &display, devices: route.card.map { [$0] } ?? [])
    } else {
      display["READY_DISPLAY_LIBRARY_STREAM"] = "pyrowave"
      display["READY_DISPLAY_LIBRARY_LOCAL"] = "1"
      display["READY_DISPLAY_LIBRARY_LINUX_STREAM_MODE"] = "\(mode.width)x\(mode.height)@\(mode.refreshHz)"
    }
    display.merge(route.selection) { _, chosen in chosen }
    var plan: [String: Any] = [
      "generation": generation.uuidString, "model": model.path, "environment": display,
      "request": request.base64EncodedString(), "rate": settings.requestedRate, "chroma": UInt32(settings.chroma),
      "width": mode.width, "height": mode.height, "monitor": route.monitor,
      "viewWidth": Double(view.bounds.width), "viewHeight": Double(view.bounds.height),
    ]
    // The session's two pipes travel with the plan, as descriptors.
    if let steam { plan["steam"] = steam.payload.base64EncodedString() }
    let message = try JSONSerialization.data(withJSONObject: plan)

    let path = folder.appendingPathComponent("title.sock").path
    listener = try Self.listen(at: path)
    let process = Process()
    process.executableURL = executable
    process.arguments = ["--linux-title-host", path]
    var environment = Self.inherited.merging(caches) { set, _ in set }
    environment.removeValue(forKey: "READY_APPLE_VULKAN")
    environment.merge(route.selection) { _, chosen in chosen }
    environment["READY_SEPARATE_WINE"] = route.card == nil ? nil : route.sharedLinux ? "1" : "own"
    if Self.perProcessMonitor(route) { // the title's own service opens the output
      environment["READY_TITLE_MONITOR"] = "1"
      for (key, value) in display where key.hasPrefix("READY_DISPLAY_") { environment[key] = value }
    }
    environment["READY_GPU_SERVICE"] = route.service
    // A private owner lives exactly as long as this title. It must see
    // the file before driver boot, even though frame binding comes later.
    environment[GameTelemetrySession.environmentKey] = route.sharedLinux && route.service == nil &&
      environment["READY_HUD_GPU_SENSORS"] != "0" ? telemetryPath : nil
    for key in ["READY_IN_PROCESS_WINDOWS_REEXEC_PID", "READY_SHARED_OWNER", "READY_SHARED_GPU"] { environment.removeValue(forKey: key) }
    WineNetworkPolicyFile.shared.apply(to: &environment)
    process.environment = environment
    process.standardInput = FileHandle.nullDevice
    process.terminationHandler = { [weak self] task in
      let code = task.terminationStatus
      DispatchQueue.main.async { MainActor.assumeIsolated { self?.ownerEnded(code) } }
    }
    self.view = view
    self.generation = generation
    self.completion = completion
    let source = DispatchSource.makeReadSource(fileDescriptor: listener, queue: .main)
    source.setEventHandler { [weak self] in MainActor.assumeIsolated { self?.accept(message, steam) } }
    accepts = source
    source.activate()
    do { try process.run() } catch {
      self.completion = nil
      finish()
      throw error
    }
    owner = process
    activity = ProcessInfo.processInfo.beginActivity(options: .userInitiated, reason: "Playing a Wine title in its own process")
    view.postsFrameChangedNotifications = true
    observers.append(NotificationCenter.default.addObserver(forName: NSView.frameDidChangeNotification, object: view, queue: .main) {
      [weak self] _ in MainActor.assumeIsolated { self?.resize() }
    })
    observers.append(NotificationCenter.default.addObserver(forName: StreamSettings.changed, object: nil, queue: .main) {
      [weak self] _ in MainActor.assumeIsolated {
        let settings = StreamSettings.load()
        self?.tell("stream \(settings.requestedRate) \(settings.chroma)")
      }
    })
    log("started owner=\(process.processIdentifier) ready=\(getpid())")
  }

  func bindCounters(_ telemetry: GameTelemetrySession, hud: URL) -> Bool {
    guard connection >= 0 || generation != nil else { return false }
    // A shared client has no driver sampler of its own.
    let sensors = route.sharedLinux || Self.inherited["READY_HUD_GPU_SENSORS"] == "0" ? 0 : 1
    counters = "counters \(Data(telemetry.path.utf8).base64EncodedString()) \(Data(hud.path.utf8).base64EncodedString()) \(sensors)"
    if winePID != nil, let counters { tell(counters) }
    return true
  }
  private var counters: String?

  /// Ends the title the way a resident one is ended. If it does not answer, ends its process: the
  /// owner notices, takes everything back and frees the card.
  func stop() {
    guard generation != nil else { return }
    log("stop")
    if connection >= 0 { tell("stop") } else { accepts?.cancel() }
    DispatchQueue.main.asyncAfter(deadline: .now() + 20) { [weak self] in
      guard let self, self.connection >= 0, let pid = self.winePID else { return }
      self.log("forced wine=\(pid)")
      kill(pid, SIGKILL)
    }
  }

  private static func listen(at path: String) throws -> Int32 {
    var address = sockaddr_un()
    address.sun_family = sa_family_t(AF_UNIX)
    let bytes = Array(path.utf8CString)
    guard bytes.count <= MemoryLayout.size(ofValue: address.sun_path) else {
      throw LauncherError.failed(loc("Percorso del socket di Wine troppo lungo."))
    }
    withUnsafeMutableBytes(of: &address.sun_path) { target in bytes.withUnsafeBytes { target.copyMemory(from: $0) } }
    let fd = socket(AF_UNIX, SOCK_STREAM, 0)
    let length = socklen_t(MemoryLayout<sockaddr_un>.size)
    let bound = fd >= 0 && withUnsafePointer(to: &address) {
      $0.withMemoryRebound(to: sockaddr.self, capacity: 1) { bind(fd, $0, length) == 0 }
    }
    guard bound, chmod(path, 0o600) == 0, Darwin.listen(fd, 1) == 0, fcntl(fd, F_SETFD, FD_CLOEXEC) == 0 else {
      if fd >= 0 { close(fd) }
      throw LauncherError.failed(loc("Impossibile aprire il collegamento con il processo di Wine."))
    }
    return fd
  }

  private func accept(_ message: Data, _ steam: LinuxSteamPlayLease?) {
    let fd = Darwin.accept(listener, nil, nil)
    guard fd >= 0 else { return }
    var pid: pid_t = 0
    var size = socklen_t(MemoryLayout<pid_t>.size)
    var user = uid_t.max, group = gid_t.max
    var path = [CChar](repeating: 0, count: 4 * Int(MAXPATHLEN))
    // Only this app's own engine, as this user, gets the request and its store token.
    guard connection < 0, getpeereid(fd, &user, &group) == 0, user == geteuid(),
          getsockopt(fd, SOL_LOCAL, LOCAL_PEERPID, &pid, &size) == 0,
          proc_pidpath(pid, &path, UInt32(path.count)) > 0,
          let executable = Bundle.main.executableURL?.resolvingSymlinksInPath().path,
          URL(fileURLWithPath: String(cString: path)).resolvingSymlinksInPath().path == executable else {
      log("rejected peer=\(pid)")
      close(fd)
      return
    }
    accepts?.cancel()
    accepts = nil
    _ = fcntl(fd, F_SETFD, FD_CLOEXEC)
    _ = fcntl(fd, F_SETNOSIGPIPE, 1)
    connection = fd
    winePID = pid
    log("wine=\(pid) separate=\(pid != getpid() ? 1 : 0)")
    guard Self.begin(fd, length: UInt32(message.count), steam.map { [$0.health.fileDescriptor, $0.lifetime.fileDescriptor] } ?? []) else {
      disconnect() // Wine ends without a plan, and the owner after it.
      return
    }
    send(message)
    let source = DispatchSource.makeReadSource(fileDescriptor: fd, queue: .main)
    source.setEventHandler { [weak self] in MainActor.assumeIsolated { self?.read() } }
    reads = source
    source.activate()
  }

  /// The length of the plan, and the descriptors that belong to it.
  private static func begin(_ fd: Int32, length: UInt32, _ descriptors: [Int32]) -> Bool {
    let header = MemoryLayout<cmsghdr>.size, bytes = header + descriptors.count * 4
    let control = UnsafeMutableRawPointer.allocate(byteCount: bytes, alignment: MemoryLayout<cmsghdr>.alignment)
    defer { control.deallocate() }
    control.storeBytes(of: cmsghdr(cmsg_len: socklen_t(bytes), cmsg_level: SOL_SOCKET, cmsg_type: SCM_RIGHTS), as: cmsghdr.self)
    for (i, one) in descriptors.enumerated() { control.storeBytes(of: one, toByteOffset: header + i * 4, as: Int32.self) }
    var word = length
    return withUnsafeMutableBytes(of: &word) { data in
      var vector = iovec(iov_base: data.baseAddress, iov_len: 4)
      return withUnsafeMutablePointer(to: &vector) {
        var message = msghdr()
        message.msg_iov = $0
        message.msg_iovlen = 1
        if !descriptors.isEmpty { message.msg_control = control; message.msg_controllen = socklen_t(bytes) }
        return sendmsg(fd, &message, 0) == 4
      }
    }
  }

  private static func perProcessMonitor(_ route: ReadyWineRoute) -> Bool {
    ReadyWineRoute.perProcess && route.monitor && route.service == nil
  }

  private func tell(_ line: String) { send(Data((line + "\n").utf8)) }

  private func send(_ data: Data) {
    let fd = connection
    guard fd >= 0 else { return }
    writes.async {
      data.withUnsafeBytes { bytes in
        var offset = 0
        while offset < bytes.count {
          let n = write(fd, bytes.baseAddress! + offset, bytes.count - offset)
          if n < 0 && errno == EINTR { continue }
          if n <= 0 { return }
          offset += n
        }
      }
    }
  }

  /// False when nothing more is there now.
  @discardableResult
  private func read(_ flags: Int32 = 0) -> Bool {
    var bytes = [UInt8](repeating: 0, count: 4096)
    let count = recv(connection, &bytes, bytes.count, flags)
    if count < 0 && errno == EINTR { return true }
    if count < 0 && errno == EAGAIN { return false }
    guard count > 0 else { disconnect(); return false }
    received.append(contentsOf: bytes[0..<count])
    while let end = received.firstIndex(of: 10) {
      let line = String(decoding: received[received.startIndex..<end], as: UTF8.self)
      received.removeSubrange(received.startIndex...end)
      handle(line)
    }
    return true
  }

  private func handle(_ line: String) {
    let part = line.split(separator: " ").map(String.init)
    guard let event = part.first, let generation else { return }
    switch event {
    case "context":
      // A title can have more than one process that draws. The one that has just begun is the one to see.
      guard part.count == 2, let id = UInt32(part[1]), id != 0, let parent = view?.layer,
            let host = (NSClassFromString("CALayerHost") as? CALayer.Type)?.init() else { return }
      host.setValue(id, forKey: "contextId")
      remote?.removeFromSuperlayer()
      host.anchorPoint = .zero
      host.frame = parent.bounds
      parent.insertSublayer(host, at: 0)
      remote = host
      resize()
      log("remote-layer context=\(id)")
    case "linux-mode":
      // The monitor's mode is known once its card is open. Wine starts after its input window has it.
      guard part.count == 4, let width = UInt32(part[1]), let height = UInt32(part[2]), let rate = UInt32(part[3]),
            view?.configureResidentDisplay(width: width, height: height, refreshHz: (rate + 500) / 1000) == true else {
        log("monitor mode refused")
        stop()
        return
      }
      tell("go")
    case "started":
      log("title pid=\(part.dropFirst().first ?? "?")")
      if let counters { tell(counters) }
    case "linux-first-frame" where part.last == generation.uuidString:
      log("first-frame")
      onFirstFrame?()
    case "linux-exit" where part.count == 3 && part[1] == generation.uuidString:
      status = Int32(part[2])
      log("title-exit status=\(part[2])")
    case "failed":
      log(line)
      if status == nil { status = 70 }
    default: break
    }
  }

  private func resize() {
    guard let view else { return }
    CATransaction.begin()
    CATransaction.setDisableActions(true)
    remote?.frame = view.layer?.bounds ?? view.bounds
    CATransaction.commit()
    tell("size \(Double(view.bounds.width)) \(Double(view.bounds.height))")
  }

  private func disconnect() {
    guard connection >= 0 else { return }
    reads?.cancel()
    reads = nil
    let fd = connection
    connection = -1
    writes.async { close(fd) }
    remote?.removeFromSuperlayer()
    remote = nil
  }

  private func ownerEnded(_ code: Int32) {
    guard generation != nil else { return }
    // Whatever Wine said last is already in the socket.
    while connection >= 0, read(MSG_DONTWAIT) {}
    log("ended owner-status=\(code) title-status=\(status.map(String.init) ?? "none")")
    let result = status ?? (code == 0 ? 1 : code)
    let done = completion
    completion = nil
    finish()
    done?(result)
  }

  private func finish() {
    disconnect()
    accepts?.cancel()
    accepts = nil
    if listener >= 0 { close(listener); listener = -1 }
    observers.forEach(NotificationCenter.default.removeObserver)
    observers = []
    if let activity { ProcessInfo.processInfo.endActivity(activity) }
    activity = nil
    winePID = nil
    owner = nil
    generation = nil
  }

  private func log(_ message: String) {
    FileHandle.standardError.write(Data("READY_WINE_PROCESS \(message)\n".utf8))
  }
}
