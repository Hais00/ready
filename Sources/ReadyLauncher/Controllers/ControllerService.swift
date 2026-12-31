// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore
import ReadyInput

/// The address of the controller bus, readable from the threads that prepare a launch.
enum ControllerBus {
  private static let lock = NSLock()
  private static var value = ""
  static var address: String {
    get { lock.lock(); defer { lock.unlock() }; return value }
    set { lock.lock(); value = newValue; lock.unlock() }
  }

  /// What every Wine process of a session receives. Empty without a running service.
  static func environment(_ address: String) -> [String: String] {
    address.isEmpty ? [:] : [READY_INPUT_BUS_ENV: address]
  }
  /// Nothing for an engine whose Wine has no bus: it keeps reading macOS's controllers.
  static func environment(for runtime: RuntimeConfiguration) -> [String: String] {
    runtime.supportsControllerBus ? environment(address) : [:]
  }

  /// Seatbelt rules that let a confined Wine session use the bus and no other
  /// shared memory. They follow the rule that denies it.
  static func sandboxRules(_ address: String) -> String {
    func quoted(_ text: Substring) -> String? {
      guard text.hasPrefix("/"), text.unicodeScalars.allSatisfy({
        $0.isASCII && $0.value > 32 && $0 != "\"" && $0 != "\\" && $0.value != 127
      }) else { return nil }
      return "\"" + text + "\""
    }
    if address.hasPrefix("shm:"), let name = quoted(address.dropFirst(4)) {
      return "(allow ipc-posix-shm-read* ipc-posix-shm-write-data (ipc-posix-name \(name)))\n"
    }
    if address.hasPrefix("file:"), let path = quoted(address.dropFirst(5)) {
      return "(allow file-read* file-write-data (literal \(path)))\n"
    }
    return ""
  }
}

/// Owner of the controller framework in the launcher: which pads are there, the
/// profile each one runs, who receives their input, and what is remembered.
@MainActor final class ControllerService {
  static let changed = Notification.Name("app.ready.controllers.changed")

  /// The game whose profile is in use.
  struct Session: Equatable {
    let key: String
    /// The game reads Ready's bus. Otherwise it needs the pads in macOS.
    let usesBus: Bool
  }

  let store: ControllerStore
  private(set) var controllers = [ControllerDevice]()
  /// The pad pressed last, otherwise the first one.
  var inUse: ControllerDevice? { controllers.first { $0.id == router?.latest } ?? controllers.first }
  private(set) var session: Session?
  private(set) var backend: ControllerBackend?
  private(set) var failure: String?
  var onEvent: ((ControllerNavigator.Event) -> Void)?
  var onShare: (() -> Void)?
  /// Whether Ready is the app in front.
  var isFront: () -> Bool = { NSApp?.isActive != false }

  private let makeBackend: (@escaping (ControllerBackendEvent) -> Void) -> ControllerBackend?
  private var router: ControllerInputRouter!
  private var fallback: ControllerFallback?
  private struct Applied: Equatable { let profile: ControllerProfile; let calibration: ControllerCalibration? }
  private var applied = [UInt64: Applied]()
  private var capturing = Set<UInt64>()
  private var beforeCapture = [UInt64: ready_controller_config]()
  private var interfaceActive = true
  private var gameHasFocus = false
  /// True while the pads are Ready's alone. The service starts as the setting says.
  private(set) var exclusive: Bool
  private var activity: NSObjectProtocol?
  private var observers = [NSObjectProtocol]()
  private var backgroundRelease: DispatchWorkItem?
  private var learned = Set<UInt64>()
  private var edited: UUID?

  init(
    store: ControllerStore,
    backend makeBackend: ((@escaping (ControllerBackendEvent) -> Void) -> ControllerBackend?)? = nil
  ) {
    self.store = store
    // Opened the right way from the first moment: no seize and release at launch.
    let startsExclusive = store.library.exclusiveAccess
    exclusive = startsExclusive
    self.makeBackend = makeBackend ?? { ReadyInputBackend(events: $0, exclusive: startsExclusive) }
    router = ControllerInputRouter { [weak self] event in
      MainActor.assumeIsolated { self?.receive(event) }
    }
    router.onShare = { [weak self] in MainActor.assumeIsolated { self?.onShare?() } }
  }

  // MARK: Life

  /// FALLBACK also keeps GameController: for the Home button, and for the pads the service cannot open.
  func start(fallback wantsFallback: Bool = true, environment: [String: String] = ProcessInfo.processInfo.environment) {
    guard backend == nil else { return }
    let router = router!
    backend = makeBackend { [weak self] event in
      switch event {
      case .input(let id, let state): router.receive(id, state)
      case .controllers:
        router.stopRepeats()
        ControllerNavigation.enqueue { MainActor.assumeIsolated { self?.refresh() } }
      case .settings(let id): ControllerNavigation.enqueue { MainActor.assumeIsolated { self?.collectLearned(id) } }
      }
    }
    if let backend {
      router.current = { [weak backend] id in backend?.latest(id)?.processed }
      failure = nil
      ControllerBus.address = backend.bus
      backend.setInterface(true)
      updateExclusive()
      if let specification = environment[READY_INPUT_SIMULATE_ENV], !specification.isEmpty, !backend.simulate(specification) {
        FileHandle.standardError.write(Data("READY_INPUT simulated controller not started: \(specification)\n".utf8))
      }
    } else {
      failure = String(cString: strerror(errno))
      FileHandle.standardError.write(Data("READY_INPUT service unavailable: \(failure ?? "")\n".utf8))
    }
    if wantsFallback {
      let listener = ControllerFallback(router: router, serviceRuns: backend != nil)
      listener.start()
      fallback = listener
    }
    let center = NotificationCenter.default
    observers = [
      center.addObserver(forName: ControllerStore.changed, object: store, queue: .main) { [weak self] _ in
        MainActor.assumeIsolated { self?.applyProfiles() }
      },
      center.addObserver(forName: NSApplication.didBecomeActiveNotification, object: nil, queue: .main) { [weak self] _ in
        MainActor.assumeIsolated { self?.updateExclusive() }
      },
      center.addObserver(forName: NSApplication.didResignActiveNotification, object: nil, queue: .main) { [weak self] _ in
        MainActor.assumeIsolated { self?.updateExclusive() }
      },
    ]
    refresh()
  }

  /// Gives the controllers back to macOS and writes what is pending.
  func stop() {
    backgroundRelease?.cancel(); backgroundRelease = nil
    observers.forEach(NotificationCenter.default.removeObserver)
    observers.removeAll()
    fallback?.stop(); fallback = nil
    for id in learned { storeCalibration(id) }
    learned.removeAll()
    router.stop()
    backend = nil // the last reference: its deinit stops the service
    ControllerBus.address = ""
    endActivity()
    store.flush()
  }

  private var simulated = Set<UInt64>()
  func isSimulated(_ device: ControllerDevice) -> Bool { simulated.contains(device.id) }

  // MARK: Controllers

  func refresh() {
    guard let backend else { return }
    simulated = backend.simulated
    let devices = backend.controllers().sorted { ($0.pad < 0 ? 99 : $0.pad, $0.id) < ($1.pad < 0 ? 99 : $1.pad, $1.id) }
    for gone in controllers where !devices.contains(where: { $0.id == gone.id }) {
      router.remove(gone.id)
      applied[gone.id] = nil
      capturing.remove(gone.id)
      beforeCapture[gone.id] = nil
      learned.remove(gone.id)
    }
    let before = controllers
    for device in devices where before.contains(where: { $0.id == device.id && $0.access != device.access }) {
      router.release(device.id)
    }
    controllers = devices
    fallback?.update(devices: devices, simulated: simulated)
    let families = Set(devices.map(\.family))
    if families.contains(where: { store.library.profiles($0).isEmpty }) {
      store.update { library in families.forEach { library.ensureProfile($0) } }
    }
    applyProfiles()
    if before != devices { NotificationCenter.default.post(name: Self.changed, object: self) }
  }

  func device(_ id: UInt64?) -> ControllerDevice? { id.flatMap { id in controllers.first { $0.id == id } } }
  func device(key: String?) -> ControllerDevice? { key.flatMap { key in controllers.first { $0.key == key } } }
  func calibration(_ device: ControllerDevice) -> ControllerCalibration? { store.library.calibrations[device.key] }

  /// The profile DEVICE runs now: the game's while one is open, else the default of its family.
  func profile(_ device: ControllerDevice) -> ControllerProfile {
    if session == nil, let edited = store.library.profile(edited), edited.family == device.family { return edited }
    return store.library.profile(device.family, game: session?.key)
  }

  /// The settings page runs the profile it shows until it closes.
  func edit(profile: UUID?) {
    guard edited != profile else { return }
    edited = profile
    applyProfiles()
  }

  private func applyProfiles() {
    guard let backend else { return }
    for device in controllers where device.access != .denied && !capturing.contains(device.id) {
      let wanted = Applied(profile: profile(device), calibration: calibration(device))
      guard applied[device.id] != wanted else { continue }
      applied[device.id] = wanted
      backend.configure(device.id, wanted.profile.configuration(calibration: wanted.calibration))
    }
    updateInterface()
  }

  /// Moves a controller to PAD (player PAD + 1); whoever was there takes its place.
  func assign(_ device: ControllerDevice, pad: Int) {
    guard backend?.assign(device.id, pad: pad) == true else { return }
    refresh()
  }

  // MARK: Calibration

  func beginCapture(_ device: ControllerDevice, step: ready_capture_step) {
    if capturing.insert(device.id).inserted { beforeCapture[device.id] = backend?.configuration(device.id) }
    for stick in 0...1 { backend?.captureBegin(device.id, stick: stick, step: step) }
  }
  func snapshot(_ device: ControllerDevice, stick: Int) -> ready_capture_snapshot? { backend?.captureSnapshot(device.id, stick: stick) }
  func captureCenter(_ device: ControllerDevice, stick: Int) -> Bool { backend?.captureCenterSession(device.id, stick: stick) ?? false }
  func finishCapture(_ device: ControllerDevice, stick: Int) -> ready_flick_result? { backend?.captureFinish(device.id, stick: stick) }
  func cancelCapture(_ device: ControllerDevice) {
    for stick in 0...1 { backend?.captureCancel(device.id, stick: stick) }
  }
  /// SAVE keeps what the finished steps measured. Otherwise the pad goes back to
  /// where the first step found it: cancelling a step only undoes that step.
  func endCapture(_ device: ControllerDevice, save: Bool, flick: Bool = false) {
    let before = beforeCapture.removeValue(forKey: device.id)
    if save {
      if flick, let config = backend?.configuration(device.id) {
        // The flick step switches its tables on and the two manual corrections off.
        let id = profile(device).id
        store.update { library in
          guard let index = library.profiles.firstIndex(where: { $0.id == id }) else { return }
          for (stick, settings) in [config.left, config.right].enumerated() {
            library.profiles[index][stick].bidirectional = settings.bidirectional
            library.profiles[index][stick].bidirectionalAngular = settings.bidirectional_angular
            library.profiles[index][stick].backlash = settings.backlash
            library.profiles[index][stick].returnAggressiveness = settings.return_aggressiveness
          }
        }
      }
      capturing.remove(device.id)
      storeCalibration(device.id)
    } else {
      capturing.remove(device.id)
      if let before { backend?.configure(device.id, before) }
    }
    applyProfiles()
  }

  func forgetCalibration(_ device: ControllerDevice) {
    store.update { $0.calibrations[device.key] = nil }
  }
  func useImportedCalibration(_ device: ControllerDevice, from profile: ControllerProfile) {
    guard var calibration = profile.importedCalibration else { return }
    calibration.controller = device.name
    calibration.family = device.family
    calibration.date = Date()
    store.update { $0.calibrations[device.key] = calibration }
  }

  /// Auto-expand widens the range while playing: written once in a while, not at every step.
  private func collectLearned(_ id: UInt64) {
    guard !capturing.contains(id), learned.insert(id).inserted else { return }
    DispatchQueue.main.asyncAfter(deadline: .now() + 3) { [weak self] in
      MainActor.assumeIsolated {
        guard let self, self.learned.remove(id) != nil else { return }
        self.storeCalibration(id)
      }
    }
  }

  private func storeCalibration(_ id: UInt64) {
    guard let device = device(id), let config = backend?.configuration(id) else { return }
    var calibration = ControllerCalibration()
    calibration.left = StickCalibration(config.left)
    calibration.right = StickCalibration(config.right)
    guard !calibration.isNeutral else { return }
    calibration.controller = device.name
    calibration.family = device.family
    calibration.date = Date()
    // The service already runs these values: storing them must not configure it again.
    applied[id] = Applied(profile: profile(device), calibration: calibration)
    store.update { $0.calibrations[device.key] = calibration }
  }

  // MARK: Game

  func beginGame(_ session: Session) {
    self.session = session
    backend?.clearGameFeedback()
    if session.usesBus, activity == nil {
      // Ready is often not the front app here: no App Nap, no timer coalescing. Playing
      // with a pad does not count as activity for macOS, so the display stays on too.
      activity = ProcessInfo.processInfo.beginActivity(
        options: [.userInitiated, .latencyCritical, .idleDisplaySleepDisabled],
        reason: "Controller in uso nel gioco")
    }
    applyProfiles()
    updateExclusive()
    NotificationCenter.default.post(name: Self.changed, object: self)
  }

  func endGame() {
    guard session != nil else { return }
    session = nil
    gameHasFocus = false
    endActivity()
    applyProfiles()
    backend?.clearGameFeedback()
    updateExclusive()
    NotificationCenter.default.post(name: Self.changed, object: self)
  }

  /// FOCUSED: the game receives the input, Ready only its Guide button.
  func setGameFocus(_ focused: Bool) {
    guard focused != gameHasFocus else { return }
    gameHasFocus = focused
    updateInterface()
  }

  private var wantsInterface: Bool {
    !gameHasFocus || session?.usesBus != true || store.library.disables(game: session?.key)
  }

  private func updateInterface() {
    guard let backend else { return }
    if wantsInterface {
      guard !interfaceActive else { return }
      interfaceActive = true
      router.guideOnly = false
      for device in controllers {
        if let live = backend.latest(device.id) { router.rebase(device.id, live.processed) }
      }
      backend.setInterface(true)
    } else if interfaceActive {
      // The service hides from the game what is still held from the press that closed the interface.
      interfaceActive = false
      router.guideOnly = true
      backend.setInterface(false)
    }
  }

  /// Shared unless the user chose exclusive access. Then a game that does not read the
  /// bus needs the pads in macOS, and so does another app in front when nothing of
  /// Ready is being played.
  private func updateExclusive() {
    backgroundRelease?.cancel()
    backgroundRelease = nil
    if !store.library.exclusiveAccess {
      setExclusive(false)
    } else if let session {
      setExclusive(session.usesBus)
    } else if isFront() || !store.library.releasesInBackground {
      setExclusive(true)
    } else {
      let work = DispatchWorkItem { [weak self] in
        MainActor.assumeIsolated {
          guard let self, self.session == nil, !self.isFront() else { return }
          self.setExclusive(false)
        }
      }
      backgroundRelease = work
      DispatchQueue.main.asyncAfter(deadline: .now() + 1.5, execute: work)
    }
  }
  private func setExclusive(_ value: Bool) {
    guard let backend, value != exclusive else { return }
    exclusive = value
    backend.setExclusive(value)
  }

  func setExclusiveAccess(_ value: Bool) {
    store.update { $0.exclusiveAccess = value }
    updateExclusive()
  }

  func setReleasesInBackground(_ value: Bool) {
    store.update { $0.releasesInBackground = value }
    updateExclusive()
  }

  private func endActivity() {
    if let activity { ProcessInfo.processInfo.endActivity(activity) }
    activity = nil
  }

  private func receive(_ event: ControllerNavigator.Event) {
    onEvent?(event)
  }

  // MARK: Feedback

  /// Half a second of both motors, at the strength of the profile.
  func testRumble(_ device: ControllerDevice) {
    var feedback = ready_input_feedback()
    feedback.valid = READY_FEEDBACK_RUMBLE.rawValue
    feedback.low_motor = 0xC000
    feedback.high_motor = 0xC000
    backend?.feedback(device.id, feedback)
    DispatchQueue.main.asyncAfter(deadline: .now() + 0.5) { [weak self] in
      var stop = ready_input_feedback()
      stop.valid = READY_FEEDBACK_RUMBLE.rawValue
      MainActor.assumeIsolated { self?.backend?.feedback(device.id, stop) }
    }
  }

  /// Three seconds of resistance on both triggers (DualSense effect 0x01: start, force).
  func testTriggers(_ device: ControllerDevice) {
    func effect(_ bytes: [UInt8]) -> ready_input_feedback {
      var feedback = ready_input_feedback()
      feedback.valid = READY_FEEDBACK_LEFT_TRIGGER.rawValue | READY_FEEDBACK_RIGHT_TRIGGER.rawValue
      withUnsafeMutableBytes(of: &feedback.left_trigger) { $0.copyBytes(from: bytes) }
      withUnsafeMutableBytes(of: &feedback.right_trigger) { $0.copyBytes(from: bytes) }
      return feedback
    }
    backend?.feedback(device.id, effect([0x01, 40, 200]))
    DispatchQueue.main.asyncAfter(deadline: .now() + 3) { [weak self] in
      MainActor.assumeIsolated { self?.backend?.feedback(device.id, effect([0x05])) }
    }
  }
}

extension ControllerService {
  /// Connection, access, battery and, with RATE, the measured rate of DEVICE.
  func statusText(_ device: ControllerDevice, rate: Bool = true) -> String {
    var parts = [String]()
    if isSimulated(device) { parts.append(loc("Simulato")) }
    parts.append(device.transport == .usb ? "USB" : device.transport == .bluetooth ? "Bluetooth" : loc("Altro collegamento"))
    if !isSimulated(device) { parts.append(accessText(device)) }
    if device.battery != 255 { parts.append(loc("Batteria %1$@ %", "\(device.battery)") + (device.charging ? loc(", in carica") : "")) }
    if rate {
      if device.reportRate > 0 { parts.append("\(wholeNumber(Double(device.reportRate))) Hz") }
      if device.axisBits > 0 { parts.append(loc("levette a %1$@ bit", "\(device.axisBits)")) }
    }
    return parts.joined(separator: " · ")
  }
  func accessText(_ device: ControllerDevice) -> String {
    switch device.access {
    case .denied: return loc("Non accessibile")
    case .shared:
      if exclusive { return loc("Esclusiva rifiutata") }
      return store.library.exclusiveAccess ? loc("Restituito a macOS") : loc("Condiviso con macOS")
    case .exclusive:
      if device.mode == .usb { return loc("In esclusiva via USB a 1000 Hz") }
      return device.confirmed ? loc("In esclusiva") : loc("Accesso riservato richiesto")
    }
  }
}
