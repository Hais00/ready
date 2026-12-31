// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import QuartzCore
@preconcurrency import ScreenCaptureKit
import VideoToolbox

/// A web page receives one private Ready window. Neither the browser nor
/// this producer selects a display, a system picker or an audio source.
@MainActor final class ReadyShareSurface {
  enum Source {
    case ready
    case game(windowID: CGWindowID, pid: pid_t, isCurrent: @MainActor () -> Bool)
  }

  private enum Route: Equatable {
    case launcher(CGWindowID)
    case external(String)
    case game(CGWindowID, pid_t)
  }

  enum Failure: Error { case unavailable }

  private weak var app: AppDelegate?
  private let source: Source
  private let profile: UUID
  private var route: Route?
  private var ended = false
  private var revision = UUID()
  private var pending: CheckedContinuation<NSWindow, Error>?
  private var panel: SharePanel?
  private var stream: SCStream?
  private var sink: ShareWindowSink?
  private var external: ReadyShareExternal?
  private var observer: Timer?
  private var firstFrameDeadline: TimeInterval?
  var onStop: (() -> Void)?

  init(app: AppDelegate, source: Source) {
    self.app = app
    self.source = source
    profile = app.state.activeProfile
  }

  // Bind the candidate to this launch and to the lifetimes of both the
  // session host and the window owner, even if a PID is later recycled.
  private struct ProcessIdentity: Equatable {
    let pid: pid_t
    let seconds, micros: UInt64

    init?(_ pid: pid_t) {
      guard pid > 1, pid != getpid() else { return nil }
      var info = proc_bsdinfo()
      let size = Int32(MemoryLayout<proc_bsdinfo>.size)
      guard proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &info, size) == size else { return nil }
      self.pid = pid
      seconds = info.pbi_start_tvsec
      micros = info.pbi_start_tvusec
    }
  }

  /// Embedded games do not have a private window. Never substitute Ready's
  /// library, a launcher dialog or a different game's window for a game.
  static func gameSource(app: AppDelegate) async -> Source? {
    guard #available(macOS 14.4, *), let identity = app.activeGameSession,
          identity.profile == app.state.activeProfile, app.session?.running == true,
          !app.gameCloseActive, let root = app.session?.sessionProcessIdentifier,
          let host = ProcessIdentity(root), CGPreflightScreenCaptureAccess(),
          let content = try? await SCShareableContent.excludingDesktopWindows(true, onScreenWindowsOnly: true)
    else { return nil }
    let candidates = content.windows.filter { window in
      guard window.windowID != 0, window.windowLayer == 0, window.frame.width >= 320, window.frame.height >= 200,
            let pid = window.owningApplication?.processID, pid != getpid() else { return false }
      return ReadyProcessFamily.contains(pid, of: root)
    }
    guard candidates.count == 1, let window = candidates.first, let pid = window.owningApplication?.processID,
          let owner = ProcessIdentity(pid) else { return nil }
    let current: @MainActor () -> Bool = { [weak app] in
      guard let app, app.activeGameSession == identity, app.state.activeProfile == identity.profile,
            !app.gameCloseActive, app.session?.running == true, app.session?.sessionProcessIdentifier == root,
            ProcessIdentity(root) == host, ProcessIdentity(pid) == owner else { return false }
      return ReadyProcessFamily.contains(pid, of: root)
    }
    guard current() else { return nil }
    return .game(windowID: window.windowID, pid: pid, isCurrent: current)
  }

  private var destination: Route? {
    guard let app, app.state.activeProfile == profile, !ended else { return nil }
    switch source {
    case .ready:
      if let probe = app.displayLibraryProbe, probe.rendersLibraryOnMonitor {
        return probe.webGPUService.map { .external($0.socket) }
      }
      guard let window = app.window, window.windowNumber > 0, window.contentView != nil else { return nil }
      return .launcher(CGWindowID(window.windowNumber))
    case .game(let id, let pid, let current):
      guard id != 0, pid > 1, pid != getpid(), current() else { return nil }
      return .game(id, pid)
    }
  }

  func start() async throws -> NSWindow {
    guard !ended, observer == nil, let app, !app.dialogs.isPresenting, let destination,
          !Task.isCancelled else { throw Failure.unavailable }
    // The selection overlay has been removed. Commit its removal before
    // starting the feed, so it cannot become the first shared picture.
    CATransaction.flush()
    return try await withTaskCancellationHandler {
      try await withCheckedThrowingContinuation { answer in
        pending = answer
        let watch = Timer(timeInterval: 0.2, repeats: true) { [weak self] timer in
          MainActor.assumeIsolated {
            guard let self else { timer.invalidate(); return }
            self.check()
          }
        }
        observer = watch
        RunLoop.main.add(watch, forMode: .common)
        connect(destination)
      }
    } onCancel: { [weak self] in
      Task { @MainActor in self?.stop() }
    }
  }

  func stop() {
    guard !ended else { return }
    ended = true
    observer?.invalidate()
    observer = nil
    disconnect()
    panel?.close()
    panel = nil
    let answer = pending
    pending = nil
    answer?.resume(throwing: Failure.unavailable)
    let notify = onStop
    onStop = nil
    notify?()
  }

  private func disconnect() {
    revision = UUID()
    route = nil
    panel?.displayFrame(nil)
    external?.stop()
    external = nil
    stream?.stopCapture { _ in }
    stream = nil
    sink = nil
  }

  private func check() {
    guard let next = destination else { stop(); return }
    if let panel, !panel.staysOffscreen { stop(); return }
    if next != route { connect(next); return }
    if let firstFrameDeadline, ProcessInfo.processInfo.systemUptime > firstFrameDeadline { stop() }
  }

  private func connect(_ next: Route) {
    disconnect()
    guard let app, !ended else { return }
    route = next
    let token = revision
    let frame: @MainActor (CGImage) -> Void = { [weak self] image in
      guard let self, self.revision == token, self.destination == next else { return }
      self.present(image)
    }
    let failed: @MainActor () -> Void = { [weak self] in
      guard let self, self.revision == token else { return }
      if let fresh = self.destination, fresh != next { self.connect(fresh) }
      else { self.stop() }
    }
    firstFrameDeadline = ProcessInfo.processInfo.systemUptime + 16
    if case .external = next {
      let feed = ReadyShareExternal(app: app, frame: frame, failed: failed)
      external = feed
      feed.start()
      return
    }
    Task { @MainActor [weak self] in
      do {
        let window = try await Self.window(for: next)
        guard let self, self.revision == token, self.destination == next else { return }
        let filter = SCContentFilter(desktopIndependentWindow: window)
        let config = try Self.configuration(size: window.frame.size, scale: CGFloat(filter.pointPixelScale))
        let sink = ShareWindowSink(frame: frame, failed: failed)
        let stream = SCStream(filter: filter, configuration: config, delegate: sink)
        try stream.addStreamOutput(sink, type: .screen, sampleHandlerQueue: sink.queue)
        self.stream = stream
        self.sink = sink
        try await stream.startCapture()
        if self.revision != token { try? await stream.stopCapture() }
      } catch { failed() }
    }
  }

  private static func window(for route: Route) async throws -> SCWindow {
    guard #available(macOS 14.4, *) else { throw Failure.unavailable }
    let content: SCShareableContent
    let id: CGWindowID, pid: pid_t
    switch route {
    case .launcher(let number):
      id = number
      pid = getpid()
      content = try await SCShareableContent.currentProcess
    case .game(let number, let process):
      guard CGPreflightScreenCaptureAccess() else { throw Failure.unavailable }
      id = number
      pid = process
      content = try await SCShareableContent.excludingDesktopWindows(true, onScreenWindowsOnly: true)
    case .external: throw Failure.unavailable
    }
    guard let window = content.windows.first(where: { $0.windowID == id && $0.owningApplication?.processID == pid })
    else { throw Failure.unavailable }
    return window
  }

  static func configuration(size: CGSize, scale: CGFloat) throws -> SCStreamConfiguration {
    guard #available(macOS 14.4, *), size.width.isFinite, size.height.isFinite, scale.isFinite,
          size.width > 0, size.height > 0, scale > 0 else { throw Failure.unavailable }
    let fit = min(scale, 1920 / size.width, 1080 / size.height)
    let c = SCStreamConfiguration()
    c.width = max(1, Int((size.width * fit).rounded()))
    c.height = max(1, Int((size.height * fit).rounded()))
    c.pixelFormat = kCVPixelFormatType_32BGRA
    c.preservesAspectRatio = true
    c.scalesToFit = true
    c.backgroundColor = .black
    c.shouldBeOpaque = true
    c.ignoreShadowsSingleWindow = true
    c.ignoreGlobalClipSingleWindow = true
    c.includeChildWindows = false
    c.showsCursor = false
    c.capturesAudio = false
    if #available(macOS 15, *) { c.captureMicrophone = false }
    c.minimumFrameInterval = CMTime(value: 1, timescale: 30)
    c.queueDepth = 3
    return c
  }

  private func present(_ image: CGImage) {
    if panel == nil {
      let panel = SharePanel(image: image)
      self.panel = panel
      guard panel.staysOffscreen else { stop(); return }
      let answer = pending
      pending = nil
      answer?.resume(returning: panel)
    } else {
      panel?.displayFrame(image)
    }
    firstFrameDeadline = nil
  }
}

/// A nonactivating, opaque window outside the union of the Mac displays.
/// It never accepts clicks, keyboard focus or child windows.
@MainActor private final class SharePanel: NSPanel {
  private let picture = CALayer()

  override var canBecomeKey: Bool { false }
  override var canBecomeMain: Bool { false }
  override func constrainFrameRect(_ frameRect: NSRect, to screen: NSScreen?) -> NSRect { frameRect }
  var staysOffscreen: Bool { isVisible && !NSScreen.screens.contains { $0.frame.intersects(frame) } }

  init(image: CGImage) {
    let left = NSScreen.screens.map(\.frame.minX).min() ?? 0
    let size = CGSize(width: image.width, height: image.height)
    let rect = CGRect(x: left - size.width - 256, y: 0, width: size.width, height: size.height)
    super.init(contentRect: rect, styleMask: [.borderless, .nonactivatingPanel], backing: .buffered, defer: false)
    identifier = NSUserInterfaceItemIdentifier("app.ready.share.surface")
    isReleasedWhenClosed = false
    isExcludedFromWindowsMenu = true
    isRestorable = false
    ignoresMouseEvents = true
    hidesOnDeactivate = false
    collectionBehavior = [.transient, .ignoresCycle]
    animationBehavior = .none
    backgroundColor = .black
    hasShadow = false
    let view = NSView(frame: CGRect(origin: .zero, size: size))
    view.layer = picture
    view.wantsLayer = true
    picture.contentsGravity = .resizeAspect
    picture.backgroundColor = CGColor.black
    contentView = view
    displayFrame(image)
    orderBack(nil)
    CATransaction.flush()
  }

  func displayFrame(_ image: CGImage?) {
    CATransaction.begin()
    CATransaction.setDisableActions(true)
    picture.contents = image
    CATransaction.commit()
  }
}

private final class ShareWindowSink: NSObject, SCStreamOutput, SCStreamDelegate, @unchecked Sendable {
  let queue = DispatchQueue(label: "app.ready.share.window", qos: .userInitiated)
  private let slot = DispatchSemaphore(value: 1)
  private let frame: @MainActor (CGImage) -> Void
  private let failed: @MainActor () -> Void

  init(frame: @escaping @MainActor (CGImage) -> Void, failed: @escaping @MainActor () -> Void) {
    self.frame = frame
    self.failed = failed
  }

  func stream(_ stream: SCStream, didOutputSampleBuffer sample: CMSampleBuffer, of type: SCStreamOutputType) {
    guard type == .screen, sample.isValid,
          let info = (CMSampleBufferGetSampleAttachmentsArray(sample, createIfNecessary: false) as? [[SCStreamFrameInfo: Any]])?.first,
          let status = (info[.status] as? Int).flatMap(SCFrameStatus.init(rawValue:)),
          status == .complete || status == .started,
          let buffer = sample.imageBuffer, slot.wait(timeout: .now()) == .success else { return }
    var image: CGImage?
    let result = VTCreateCGImageFromCVPixelBuffer(buffer, options: nil, imageOut: &image)
    DispatchQueue.main.async { [slot, frame, failed, image] in
      defer { slot.signal() }
      if result == noErr, let image { frame(image) } else { failed() }
    }
  }

  func stream(_ stream: SCStream, didStopWithError error: Error) {
    DispatchQueue.main.async { [failed] in failed() }
  }
}
