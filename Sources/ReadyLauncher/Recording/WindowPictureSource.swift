// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore
@preconcurrency import ScreenCaptureKit

/// Which window holds the picture. Ready answers on the main thread.
@MainActor protocol RecordingWindowHost: AnyObject {
  var recordingWindow: NSWindow? { get }
  /// A running game that opened windows of its own and hid Ready's.
  var gameOwnsItsWindow: Bool { get }
}

/// Records one window with ScreenCaptureKit and the media engine. The window's layers, those that
/// games in other processes draw and web pages are composed by macOS, so moving between library,
/// game and overlay changes nothing here. The file keeps one size: another shape gets borders.
///
/// Ready's own window needs no consent (`SCShareableContent.currentProcess`). A game in its own
/// window belongs to another process and needs the screen recording permission.
final class WindowPictureSource: NSObject, RecordingPictureSource, @unchecked Sendable {
  @MainActor private weak var host: RecordingWindowHost?
  /// A game's window cannot be recorded without the permission: said once per recording.
  @MainActor var onPermissionNeeded: (() -> Void)?

  private let queue = DispatchQueue(label: "app.ready.recording.capture", qos: .userInitiated)
  // On the queue.
  private var encoder: PictureEncoder?
  private var deliver: ((RecordingSourceEvent) -> Void)?
  private var last: (image: CVPixelBuffer, time: UInt64)?
  private var heartbeat: DispatchSourceTimer?
  private var stopped = false
  // On the main thread.
  @MainActor private var stream: SCStream?
  @MainActor private var configuration = SCStreamConfiguration()
  @MainActor private var request: RecordingRequest?
  @MainActor private var recordedWindow: CGWindowID = 0
  @MainActor private var recordedSize = CGSize.zero
  @MainActor private var observers = [NSObjectProtocol]()
  @MainActor private var watch: Timer?
  @MainActor private var updating = false
  @MainActor private var searching = false
  @MainActor private var refused = false
  // Behind the lock: quitting stops the capture while it blocks the main thread.
  private let lock = NSLock()
  private var running: SCStream?
  private var cancelled = false

  @MainActor init(host: RecordingWindowHost) { self.host = host }

  /// The pixels of the panel the window is on. A scaled mode can compose more than the panel shows.
  @MainActor static func pixels(of screen: NSScreen?) -> (width: Int, height: Int, refresh: Double) {
    let refresh = screen.map { Double($0.maximumFramesPerSecond) } ?? 60
    guard let screen, let id = screen.deviceDescription[NSDeviceDescriptionKey("NSScreenNumber")] as? CGDirectDisplayID else {
      return (1920, 1080, 60)
    }
    let backing = screen.convertRectToBacking(screen.frame).size
    var size = (width: Int(backing.width), height: Int(backing.height))
    let native: UInt32 = 0x0200_0000 // kDisplayModeNativeFlag of IOGraphicsTypes.h
    let modes = CGDisplayCopyAllDisplayModes(id, nil) as? [CGDisplayMode] ?? []
    if let panel = modes.first(where: { $0.ioFlags & native != 0 }), panel.pixelWidth > 0, panel.pixelHeight > 0,
       panel.pixelWidth < size.width, panel.pixelWidth * size.height == panel.pixelHeight * size.width {
      size = (panel.pixelWidth, panel.pixelHeight)
    }
    return (size.width, size.height, refresh > 0 ? refresh : 60)
  }

  /// The largest rectangle of SIZE's shape in the file, on even pixels because of 4:2:0.
  static func placement(of size: CGSize, width: Int, height: Int) -> CGRect {
    guard size.width > 0, size.height > 0 else { return CGRect(x: 0, y: 0, width: width, height: height) }
    let scale = min(Double(width) / size.width, Double(height) / size.height)
    var w = Int((size.width * scale / 2).rounded()) * 2, h = Int((size.height * scale / 2).rounded()) * 2
    // A title bar's worth of difference would only blur the picture by rescaling it.
    if width - w <= 2 { w = width }
    if height - h <= 2 { h = height }
    return CGRect(x: (width - w) / 4 * 2, y: (height - h) / 4 * 2, width: w, height: h)
  }

  func start(_ request: RecordingRequest, deliver: @escaping (RecordingSourceEvent) -> Void) {
    queue.sync { self.deliver = deliver }
    Task { @MainActor in
      do { try await begin(request) }
      catch { end(.failed(locError(error))) }
    }
  }

  @MainActor private func begin(_ request: RecordingRequest) async throws {
    self.request = request
    let refresh = Self.pixels(of: host?.recordingWindow?.screen).refresh
    let rate = request.interval > 0 ? min(refresh, 1e9 / Double(request.interval)) : refresh
    let encoder = try PictureEncoder(request, frameRate: rate, deliver: { [weak self] picture in
      self?.emit(.picture(picture))
    }, failed: { [weak self] status in
      self?.end(.failed(RecordingError.text("VideoToolbox \(status)")))
    })
    let window = try await currentWindow()
    let c = configuration
    c.width = request.width
    c.height = request.height
    c.scalesToFit = true
    c.preservesAspectRatio = true
    c.pixelFormat = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange
    c.colorMatrix = CGDisplayStream.yCbCrMatrix_ITU_R_709_2
    c.colorSpaceName = CGColorSpace.sRGB
    c.backgroundColor = .black
    c.minimumFrameInterval = 1e9 / Double(max(1, request.interval)) >= refresh || request.interval == 0
      ? .zero : CMTime(value: Int64(request.interval), timescale: 1_000_000_000)
    c.queueDepth = 8
    c.showsCursor = true
    c.capturesAudio = false
    c.ignoreShadowsSingleWindow = true
    // A file panel of macOS shows the user's own folders, not Ready.
    if #available(macOS 14.2, *) { c.includeChildWindows = false }
    c.streamName = "Ready"
    c.destinationRect = Self.placement(of: window.frame.size, width: request.width, height: request.height)
    recordedWindow = window.windowID
    recordedSize = window.frame.size
    let stream = SCStream(filter: SCContentFilter(desktopIndependentWindow: window), configuration: c, delegate: self)
    try stream.addStreamOutput(self, type: .screen, sampleHandlerQueue: queue)
    let proceed = queue.sync { () -> Bool in
      guard !stopped else { return false }
      self.encoder = encoder
      let timer = DispatchSource.makeTimerSource(queue: queue)
      timer.schedule(deadline: .now() + 1, repeating: 0.5, leeway: .milliseconds(100))
      timer.setEventHandler { [weak self] in self?.repeatStillPicture() }
      timer.resume()
      heartbeat = timer
      return true
    }
    guard proceed else { return }
    try await stream.startCapture()
    let late = lock.withLock {
      if !cancelled { running = stream }
      return cancelled
    }
    // Stopped while macOS was starting the capture.
    if late { try? await stream.stopCapture(); return }
    self.stream = stream
    observeWindow()
  }

  @MainActor private func currentWindow() async throws -> SCWindow {
    guard host?.gameOwnsItsWindow == true else { return try await ownWindow() }
    if let game = try await gameWindow() { return game }
    throw RecordingError(refused
      ? loc("questo gioco usa una finestra propria. Autorizza Ready in Impostazioni di Sistema › Privacy e sicurezza › Registrazione schermo e audio di sistema.")
      : loc("la finestra del gioco non è ancora visibile."))
  }

  @MainActor private func ownWindow() async throws -> SCWindow {
    guard let number = host?.recordingWindow?.windowNumber, number > 0 else { throw RecordingError(loc("la finestra di Ready non è disponibile")) }
    let content: SCShareableContent
    if #available(macOS 14.4, *) { content = try await SCShareableContent.currentProcess }
    else { content = try await SCShareableContent.current }
    guard let own = content.windows.first(where: { $0.windowID == CGWindowID(number) }) else {
      throw RecordingError(loc("la finestra di Ready non è disponibile"))
    }
    return own
  }

  // MARK: The window changes

  @MainActor private func observeWindow() {
    let center = NotificationCenter.default
    for name in [NSWindow.didResizeNotification, NSWindow.didEnterFullScreenNotification,
                 NSWindow.didExitFullScreenNotification, NSWindow.didChangeBackingPropertiesNotification] {
      observers.append(center.addObserver(forName: name, object: nil, queue: .main) { [weak self] note in
        MainActor.assumeIsolated {
          guard let self, let window = note.object as? NSWindow, window === self.host?.recordingWindow else { return }
          self.refit()
        }
      })
    }
    let watch = Timer(timeInterval: 1, repeats: true) { [weak self] _ in
      MainActor.assumeIsolated { self?.follow() }
    }
    watch.tolerance = 0.3
    RunLoop.main.add(watch, forMode: .common)
    self.watch = watch
    refit()
  }

  @MainActor private func refit() {
    guard let window = host?.recordingWindow, CGWindowID(max(0, window.windowNumber)) == recordedWindow else { return }
    place(window.frame.size)
  }

  @MainActor private func place(_ size: CGSize) {
    recordedSize = size
    guard let stream, let request, !updating else { return }
    let target = Self.placement(of: size, width: request.width, height: request.height)
    guard target != configuration.destinationRect else { return }
    configuration.destinationRect = target
    updating = true
    Task { @MainActor in
      try? await stream.updateConfiguration(configuration)
      updating = false
      place(recordedSize)
    }
  }

  /// A game in its own window hides Ready's: follow it there and back.
  @MainActor private func follow() {
    guard let stream, let host, !searching else { return }
    let own = host.recordingWindow.map { CGWindowID(max(0, $0.windowNumber)) } ?? 0
    let wantsGame = host.gameOwnsItsWindow
    if !wantsGame, recordedWindow == own { refit(); return }
    if wantsGame, refused {
      // The consent may be given while the recording runs.
      guard CGPreflightScreenCaptureAccess() else { return }
      refused = false
    }
    searching = true
    Task { @MainActor in
      defer { searching = false }
      do {
        let found = wantsGame ? try await gameWindow() : try await ownWindow()
        guard let found, self.stream === stream else { return }
        if found.windowID != recordedWindow {
          try await stream.updateContentFilter(SCContentFilter(desktopIndependentWindow: found))
          recordedWindow = found.windowID
        }
        place(found.frame.size)
      } catch {
        FileHandle.standardError.write(Data("READY_RECORDING follow error=\(error.localizedDescription)\n".utf8))
      }
    }
  }

  @MainActor private func gameWindow() async throws -> SCWindow? {
    guard CGPreflightScreenCaptureAccess() else {
      if !refused { onPermissionNeeded?() }
      refused = true
      return nil
    }
    let content = try await SCShareableContent.excludingDesktopWindows(true, onScreenWindowsOnly: true)
    return content.windows.filter { window in
      guard window.windowLayer == 0, window.frame.width >= 320, window.frame.height >= 200,
            let pid = window.owningApplication?.processID, pid != getpid() else { return false }
      return ReadyProcessFamily.contains(pid)
    }.max { $0.frame.width * $0.frame.height < $1.frame.width * $1.frame.height }
  }

  // MARK: Pictures, on the queue

  private func receive(_ image: CVPixelBuffer, time: UInt64) {
    guard !stopped, let encoder else { return }
    // A repeated picture may carry a time after a display time that arrives later.
    let time = max(time, (last?.time ?? 0) + 1_000_000)
    last = (image, time)
    if encoder.encode(image, time: time) == .busy { deliver?(.dropped(1)) }
  }

  /// macOS sends nothing while the picture stands still. One picture a second keeps the parts of
  /// the file short, so that a cut loses little, and the sound of the file next to its pictures.
  private func repeatStillPicture() {
    let now = RecordingClock.now - 100_000_000
    guard !stopped, let encoder, let last, now > last.time + 900_000_000 else { return }
    self.last = (last.image, now)
    _ = encoder.encode(last.image, time: now)
  }

  private func emit(_ event: RecordingSourceEvent) { deliver?(event) }

  private func end(_ reason: RecordingEnd) {
    queue.async { [self] in
      guard !stopped else { return }
      stopped = true
      heartbeat?.cancel()
      encoder?.finish()
      deliver?(.ended(reason))
      deliver = nil
    }
  }

  func stop(completion: @escaping () -> Void) {
    Task { @MainActor in
      observers.forEach(NotificationCenter.default.removeObserver)
      observers = []
      watch?.invalidate()
      watch = nil
      stream = nil
    }
    let stream = lock.withLock {
      cancelled = true
      defer { running = nil }
      return running
    }
    let finish: () -> Void = { [self] in
      queue.async { [self] in
        stopped = true
        heartbeat?.cancel()
        heartbeat = nil
        encoder?.finish()
        encoder = nil
        last = nil
        deliver = nil
        completion()
      }
    }
    if let stream { stream.stopCapture { _ in finish() } } else { finish() }
  }
}

extension WindowPictureSource: SCStreamOutput, SCStreamDelegate {
  func stream(_ stream: SCStream, didOutputSampleBuffer sample: CMSampleBuffer, of type: SCStreamOutputType) {
    guard type == .screen, sample.isValid, let image = sample.imageBuffer,
          let info = (CMSampleBufferGetSampleAttachmentsArray(sample, createIfNecessary: false) as? [[SCStreamFrameInfo: Any]])?.first,
          let status = (info[.status] as? Int).flatMap(SCFrameStatus.init(rawValue:)), status == .complete || status == .started
    else { return }
    let shown = (info[.displayTime] as? UInt64).map(CMClockMakeHostTimeFromSystemUnits) ?? sample.presentationTimeStamp
    guard let time = RecordingClock.nanoseconds(shown) else { return }
    receive(image, time: time)
  }

  func stream(_ stream: SCStream, didStopWithError error: Error) {
    let code = (error as? SCStreamError)?.code
    end(code == .userStopped ? .byUser : .failed(locError(error)))
  }
}
