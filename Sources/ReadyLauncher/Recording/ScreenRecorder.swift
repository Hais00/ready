// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore

/// What a header or a menu shows. Also in the state of the library on the external monitor.
struct RecordingIndicator: Equatable, Encodable {
  var recording = false
  /// Preparing or closing the file: the button waits.
  var busy = false
  var enabled = true
  /// Pressed or counted down, and waiting for the first picture.
  var starting = false
  /// Seconds since 1970, for the elapsed time.
  var since: Double?
  /// The end of the countdown, in the same seconds.
  var until: Double?
}

@MainActor protocol ScreenRecorderHost: RecordingWindowHost {
  /// The library or the game is on a monitor of the external card, not in Ready's window.
  var pictureIsOnExternalMonitor: Bool { get }
}

/// Records Ready, its games and its web pages, wherever they are shown.
@MainActor final class ScreenRecorder {
  enum State: Equatable {
    case idle, counting(until: Date), preparing, recording(since: Date), finishing, failed(String)
  }
  enum Notice: Equatable {
    /// The sound of games and web pages needs macOS's consent.
    case soundPermission
    /// A game in its own window needs the screen recording consent.
    case windowPermission
  }
  private enum Place { case window, external }
  /// Built by tests in place of the capture.
  struct Factory {
    var window: (@MainActor (RecordingWindowHost) -> RecordingPictureSource)?
    var sound: (@MainActor () -> RecordingSoundSource?)?
    var size: (width: Int, height: Int, refresh: Double)?
  }

  private(set) var state = State.idle { didSet { if state != oldValue { onChange?() } } }
  var onChange: (() -> Void)?
  /// Problems that end a recording. `failed` keeps the last one.
  var onFailure: ((String) -> Void)?
  /// Problems the recording survives.
  var onNotice: ((Notice) -> Void)?
  var onFinished: (([URL]) -> Void)?
  /// The encoder of the external card, asked when the picture is on its monitor. Nil when the
  /// picture is not there after all; an error when the card cannot encode, with the reason.
  var externalStream: (() async throws -> RecordingStreamEndpoint?)?
  private(set) var url: URL?
  private(set) var files = [URL]()
  /// How many pictures of the last recording are missing, when the encoder fell clearly behind.
  private(set) var missing: (dropped: Int, of: Int)?
  /// The moment of the first picture of the newest file, on `RecordingClock`.
  private(set) var origin: UInt64?
  var settings: () -> RecordingSettings = { .load() }
  /// Tests leave the user's disk and clock alone.
  var fileOptions: ((RecordingSettings) -> RecordingFileSession.Options)?
  var factory = Factory()

  private let host: ScreenRecorderHost
  private var session: RecordingFileSession?
  private var source: RecordingPictureSource?
  private var place = Place.window
  private var generation = 0
  private var attempts = 0
  private var switching = false
  private var used = RecordingSettings()
  private var request: RecordingRequest?
  private var sound: RecordingSoundSource?
  private var soundIsComplete = false
  private var soundCheck: Timer?
  private var activity: NSObjectProtocol?
  private var observers = [(NotificationCenter, NSObjectProtocol)]()
  private var stopReason: String?
  private var whenFinished = [() -> Void]()
  /// Read from a thread that waits while the main one is blocked by quitting.
  private let closed = Closed()

  init(host: ScreenRecorderHost) { self.host = host }

  var indicator: RecordingIndicator {
    switch state {
    case .idle, .failed: .init()
    case .counting(let until): .init(until: until.timeIntervalSince1970)
    case .preparing: .init(busy: true, enabled: false, starting: true)
    case .finishing: .init(busy: true, enabled: false)
    case .recording(let since): .init(recording: true, since: since.timeIntervalSince1970)
    }
  }
  var elapsed: TimeInterval { if case .recording(let since) = state { return max(0, -since.timeIntervalSinceNow) } else { return 0 } }
  var isActive: Bool {
    switch state { case .preparing, .recording, .finishing: true; case .idle, .counting, .failed: false }
  }

  /// The button of the header: it counts down first, for all to see. Another
  /// press gives up.
  func press() {
    switch state {
    case .idle, .failed: count()
    default: toggle()
    }
  }

  /// The menu, its shortcut and the controller begin at once: they are for
  /// what happens now, and in a game nobody would see the seconds.
  func toggle() {
    switch state {
    case .idle, .failed: start()
    case .counting: cancelCountdown()
    case .recording: stop()
    case .preparing, .finishing: break
    }
  }

  // MARK: Start

  var countdown: TimeInterval = 5
  private var counting: Timer?

  private func count() {
    let end = Date().addingTimeInterval(countdown)
    let timer = Timer(fire: end, interval: 0, repeats: false) { [weak self] _ in
      MainActor.assumeIsolated {
        guard let self, case .counting = self.state else { return }
        self.start()
      }
    }
    RunLoop.main.add(timer, forMode: .common)
    counting = timer
    state = .counting(until: end)
  }

  private func cancelCountdown() {
    guard case .counting = state else { return }
    counting?.invalidate()
    counting = nil
    state = .idle
  }

  func start() {
    guard !isActive else { return }
    counting?.invalidate()
    counting = nil
    state = .preparing
    url = nil
    files = []
    missing = nil
    origin = nil
    stopReason = nil
    request = nil
    closed.clear()
    used = settings()
    let options = fileOptions?(used) ?? .init(folder: used.directory, sound: used.sound)
    let session = RecordingFileSession(options) { [weak self] event in
      DispatchQueue.main.async { MainActor.assumeIsolated { self?.receive(event) } }
    }
    do { try session.prepare() } catch { abandon(locError(error)); return }
    self.session = session
    // The display must not sleep in the middle of a film nobody touches.
    activity = ProcessInfo.processInfo.beginActivity(options: [.userInitiated, .idleDisplaySleepDisabled], reason: "Ready recording")
    observeInterruptions()
    if used.sound { startSound() }
    place = host.pictureIsOnExternalMonitor ? .external : .window
    beginSource()
  }

  private func beginSource() {
    guard let session else { return }
    generation += 1
    let current = generation, place = place
    session.begin(source: current)
    Task { @MainActor [weak self, weak session] in
      guard let self else { return }
      do {
        let source: RecordingPictureSource, size: (width: Int, height: Int, refresh: Double)
        switch place {
        case .window:
          source = factory.window?(host) ?? makeWindowSource(host)
          size = factory.size ?? WindowPictureSource.pixels(of: host.recordingWindow?.screen ?? NSScreen.main)
        case .external:
          guard let externalStream else {
            throw RecordingError(loc("Questa scheda esterna non può ancora registrare l’immagine del suo monitor."))
          }
          guard let endpoint = try await externalStream() else {
            // The library moved while the card was asked.
            guard current == generation, isActive, state != .finishing else { return }
            self.place = .window
            beginSource()
            return
          }
          source = StreamPictureSource(endpoint)
          size = (endpoint.width, endpoint.height, endpoint.refresh)
        }
        guard current == generation, state != .finishing, isActive else { source.stop {}; return }
        let request = request ?? makeRequest(size)
        self.request = request
        self.source = source
        source.start(request) { [weak self, weak session] event in
          switch event {
          case .picture(let picture): session?.append(picture, source: current)
          case .dropped(let count): session?.dropped(count)
          case .ended(let end):
            DispatchQueue.main.async { MainActor.assumeIsolated { self?.sourceEnded(end, generation: current) } }
          }
        }
      } catch {
        guard current == generation else { return }
        sourceEnded(.failed(locError(error)), generation: current)
      }
    }
  }

  private func makeWindowSource(_ host: RecordingWindowHost) -> RecordingPictureSource {
    let source = WindowPictureSource(host: host)
    source.onPermissionNeeded = { [weak self] in self?.onNotice?(.windowPermission) }
    return source
  }

  private func makeRequest(_ size: (width: Int, height: Int, refresh: Double)) -> RecordingRequest {
    let file = used.fileSize(width: size.width, height: size.height)
    let rate = min(size.refresh > 0 ? size.refresh : 60, Double(used.frameRate))
    return RecordingRequest(width: file.width, height: file.height, codec: used.codec,
      interval: Double(used.frameRate) < size.refresh ? UInt64(1e9 / Double(used.frameRate)) : 0,
      bitsPerSecond: used.bitsPerSecond(width: file.width, height: file.height, frameRate: rate))
  }

  private func receive(_ event: RecordingFileSession.Event) {
    switch event {
    case .began(let file, let time):
      url = file
      origin = time
      files.append(file)
      if state == .preparing { state = .recording(since: Date()) }
    case .failed(let message): finish(message)
    }
  }

  // MARK: The picture moves

  /// Called when the library or a game changes between the Mac and the external monitor.
  func pictureSourceChanged() {
    guard isActive, state != .finishing, !switching else { return }
    let wanted: Place = host.pictureIsOnExternalMonitor ? .external : .window
    guard wanted != place else { return }
    replaceSource(wanted)
  }

  /// The last picture stays in the file until the other source has its first one.
  private func replaceSource(_ wanted: Place) {
    switching = true
    let old = source
    source = nil
    let next = { @MainActor [weak self] in
      guard let self else { return }
      self.switching = false
      guard self.isActive, self.state != .finishing else { return }
      self.place = wanted
      self.beginSource()
      // It may have moved back meanwhile.
      self.pictureSourceChanged()
    }
    guard let old else { next(); return }
    old.stop { DispatchQueue.main.async { MainActor.assumeIsolated { next() } } }
  }

  private func sourceEnded(_ end: RecordingEnd, generation current: Int) {
    guard current == generation, isActive, state != .finishing, !switching else { return }
    if end == .byUser { stop(); return }
    let reason = if case .failed(let text) = end { text } else { loc("la registrazione dell’immagine si è interrotta") }
    FileHandle.standardError.write(Data("READY_RECORDING source=\(place) ended reason=\(reason)\n".utf8))
    if session?.hasPictures(from: current) == true { attempts = 0 }
    guard state != .preparing, attempts < 4 else {
      finish(place == .external
        ? loc("La scheda esterna non può registrare: %1$@", reason)
        : loc("La finestra di Ready non può essere registrata: %1$@", reason))
      return
    }
    // A game that starts or ends restarts the owner of the monitor, and Ready learns a little
    // later where the picture went.
    attempts += 1
    switching = true
    DispatchQueue.main.asyncAfter(deadline: .now() + retryDelay) { [weak self] in
      MainActor.assumeIsolated {
        guard let self, current == self.generation else { return }
        self.switching = false
        guard self.isActive, self.state != .finishing else { return }
        self.replaceSource(self.host.pictureIsOnExternalMonitor ? .external : .window)
      }
    }
  }
  var retryDelay: TimeInterval = 1.2

  // MARK: Sound

  private func startSound() {
    if let make = factory.sound {
      sound = make()
      soundIsComplete = true
      runSound()
      return
    }
    if #available(macOS 14.2, *) {
      switch ReadySystemAudioAccess.state {
      case .granted: useTap(); return
      case .unknown:
        // Ready's own sound is recorded while macOS asks.
        ReadySystemAudioAccess.request { [weak self] granted in
          guard let self, self.isActive, self.state != .finishing else { return }
          if granted { self.useTap() } else { self.onNotice?(.soundPermission) }
        }
      case .denied: onNotice?(.soundPermission)
      }
    }
    sound = OwnSoundSource { [weak self] in self?.host.recordingWindow }
    runSound()
    let check = Timer(timeInterval: 3, repeats: true) { [weak self] timer in
      MainActor.assumeIsolated {
        guard let self, !self.soundIsComplete else { timer.invalidate(); return }
        if #available(macOS 14.2, *), ReadySystemAudioAccess.state == .granted { self.useTap() }
      }
    }
    RunLoop.main.add(check, forMode: .common)
    soundCheck = check
  }

  @available(macOS 14.2, *)
  private func useTap() {
    guard !soundIsComplete else { return }
    soundIsComplete = true
    soundCheck?.invalidate()
    soundCheck = nil
    sound?.stop()
    sound = ProcessTapSoundSource()
    runSound()
  }

  private func runSound() {
    guard let sound, let session else { return }
    do { try sound.start { [weak session] in session?.append($0) } }
    catch {
      FileHandle.standardError.write(Data("READY_RECORDING sound error=\(error.localizedDescription)\n".utf8))
      self.sound = nil
      onNotice?(.soundPermission)
    }
  }

  // MARK: Stop

  func stop() {
    cancelCountdown()
    finish(nil)
  }

  /// Ends the recording because of REASON, or because it was asked to.
  private func finish(_ reason: String?) {
    guard isActive, state != .finishing else { return }
    stopReason = reason
    state = .finishing
    let session = session, closed = closed
    closeSources {
      session?.finish { files, error in
        let dropped = session?.droppedPictures ?? 0, all = dropped + (session?.writtenPictures ?? 0)
        closed.set()
        DispatchQueue.main.async { MainActor.assumeIsolated {
          // One in twenty is visible as a stutter; a few at the start are not.
          self.missing = dropped >= 30 && dropped * 20 >= all ? (dropped, all) : nil
          self.finished(files, error)
        } }
      }
    }
  }

  /// COMPLETION runs on any thread, also while the main one waits.
  private func closeSources(_ completion: @escaping () -> Void) {
    generation += 1
    soundCheck?.invalidate()
    soundCheck = nil
    let old = source, sound = sound
    source = nil
    self.sound = nil
    let end = { sound?.stop(); completion() }
    if let old { old.stop(completion: end) } else { end() }
  }

  private func finished(_ files: [URL], _ error: Error?) {
    release()
    self.files = files
    url = files.last
    let message = stopReason ?? error.map { loc("Il file della registrazione non è stato chiuso: %1$@", locError($0)) }
    if let message { state = .failed(message); onFailure?(message) }
    else { state = .idle }
    if !files.isEmpty { onFinished?(files) }
    let waiting = whenFinished
    whenFinished = []
    waiting.forEach { $0() }
  }

  private func abandon(_ message: String) {
    release()
    closed.set()
    state = .failed(message)
    onFailure?(message)
  }

  private func release() {
    session = nil
    if let activity { ProcessInfo.processInfo.endActivity(activity) }
    activity = nil
    observers.forEach { $0.0.removeObserver($0.1) }
    observers = []
  }

  /// Calls COMPLETION on the main thread once no recording is open.
  func finish(then completion: @escaping () -> Void) {
    cancelCountdown()
    guard isActive else { completion(); return }
    whenFinished.append(completion)
    stop()
  }

  /// For the end of the application, which blocks the main thread.
  func finishBeforeExit(timeout: TimeInterval = 6) {
    cancelCountdown()
    guard isActive else { return }
    stop()
    closed.wait(timeout)
  }

  // MARK: What interrupts a recording

  private func observeInterruptions() {
    let workspace = NSWorkspace.shared.notificationCenter
    func observe(_ center: NotificationCenter, _ name: Notification.Name, _ action: @escaping @MainActor () -> Void) {
      observers.append((center, center.addObserver(forName: name, object: nil, queue: .main) { _ in
        MainActor.assumeIsolated { action() }
      }))
    }
    observe(workspace, NSWorkspace.willSleepNotification) { [weak self] in
      guard let self, self.isActive else { return }
      self.finish(loc("Il Mac è andato in stop: la registrazione è stata chiusa e salvata."))
      // macOS waits for this observer before it sleeps.
      self.closed.wait(4)
    }
    observe(workspace, NSWorkspace.sessionDidResignActiveNotification) { [weak self] in
      self?.finish(loc("La sessione del Mac è passata a un altro utente: la registrazione è stata chiusa e salvata."))
    }
  }
}

private final class Closed: @unchecked Sendable {
  private let condition = NSCondition()
  private var value = true
  func clear() { condition.withLock { value = false } }
  func set() { condition.withLock { value = true; condition.broadcast() } }
  func wait(_ seconds: TimeInterval) {
    let limit = Date().addingTimeInterval(seconds)
    condition.lock()
    while !value, condition.wait(until: limit) {}
    condition.unlock()
  }
}
