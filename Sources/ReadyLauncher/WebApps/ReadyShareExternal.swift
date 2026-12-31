// SPDX-License-Identifier: GPL-3.0-only
import CoreGraphics
import CoreMedia
import Foundation
import VideoToolbox

/// "Schermo Ready" only. The OpenPCI owner supplies the library, overlays,
/// web apps and games it presents. Never fall back to a desktop capture or
/// use this source for sharing an individual application.
@MainActor final class ReadyShareExternal {
  typealias Owner = @MainActor () -> String?
  typealias Open = @MainActor (String) async throws -> RecordingStreamEndpoint?
  private let current: Owner
  private let open: Open
  private let original: String?
  private let frame: @MainActor (CGImage) -> Void
  private let failed: @MainActor () -> Void
  private var opening: Task<Void, Never>?
  private var watchdog: Task<Void, Never>?
  private var source: StreamPictureSource?
  private var deadline: TimeInterval = 0
  private var stopped = false

  convenience init(app: AppDelegate, frame: @escaping @MainActor (CGImage) -> Void,
                   failed: @escaping @MainActor () -> Void) {
    let profile = app.state.activeProfile
    self.init(current: { [weak app] in
      guard let app, app.state.activeProfile == profile,
            let probe = app.displayLibraryProbe, probe.rendersLibraryOnMonitor,
            let service = probe.webGPUService, let card = probe.gpuRegistryID,
            ReadyGPUService.socket(for: card) == service.socket else { return nil }
      return service.socket
    }, open: { socket in
      guard let launch = ExternalCardRecorder.Launch(service: socket) else { return nil }
      return try await ExternalCardRecorder.open(launch, patience: 10)
    }, frame: frame, failed: failed)
  }

  init(current: @escaping Owner, open: @escaping Open, frame: @escaping @MainActor (CGImage) -> Void,
       failed: @escaping @MainActor () -> Void) {
    self.current = current
    self.original = current()
    self.open = open
    self.frame = frame
    self.failed = failed
  }

  func start() {
    guard !stopped, opening == nil else { return }
    guard let original, original == current() else { fail(); return }
    deadline = ProcessInfo.processInfo.systemUptime + 14
    watchdog = Task { [weak self] in
      while !Task.isCancelled {
        do { try await Task.sleep(nanoseconds: 250_000_000) } catch { return }
        guard let self, !self.stopped else { return }
        guard self.current() == original, ProcessInfo.processInfo.systemUptime < self.deadline else {
          self.fail()
          return
        }
      }
    }
    let consentTime = RecordingClock.now
    opening = Task { [weak self, open] in
      guard !Task.isCancelled else { return }
      guard let endpoint = try? await open(original) else { self?.fail(); return }
      guard let self, !self.stopped, !Task.isCancelled, self.current() == original,
            (2...16384).contains(endpoint.width), (2...16384).contains(endpoint.height) else {
        close(endpoint.socket)
        self?.fail()
        return
      }
      self.begin(endpoint, consentTime: consentTime)
    }
  }

  private func begin(_ endpoint: RecordingStreamEndpoint, consentTime: UInt64) {
    let scale = min(1, 1920.0 / Double(endpoint.width), 1080.0 / Double(endpoint.height))
    let width = max(2, Int(Double(endpoint.width) * scale) & ~1)
    let height = max(2, Int(Double(endpoint.height) * scale) & ~1)
    let request = RecordingRequest(width: width, height: height, codec: .h264,
                                   interval: 1_000_000_000 / 30, bitsPerSecond: 0)
    let source = StreamPictureSource(endpoint)
    self.source = source
    let decoder = ShareDecoder()
    source.start(request) { [weak self] event in
      switch event {
      case .picture(let picture):
        guard let image = autoreleasepool(invoking: { decoder.decode(picture) }) else {
          DispatchQueue.main.async { [weak self] in self?.fail() }
          return
        }
        // The card's first flip may predate the user's choice. Decode the
        // reference, but publish only newer frames and bound the UI backlog.
        guard picture.time >= consentTime, decoder.enqueue(image) else { return }
        DispatchQueue.main.async { [weak self] in
          guard let self, !self.stopped, let image = decoder.take() else { return }
          guard self.current() == self.original else { self.fail(); return }
          self.deadline = ProcessInfo.processInfo.systemUptime + 4
          self.frame(image)
        }
      case .dropped: break
      case .ended: DispatchQueue.main.async { [weak self] in self?.fail() }
      }
    }
  }

  func stop() {
    guard !stopped else { return }
    stopped = true
    opening?.cancel()
    watchdog?.cancel()
    if let source {
      self.source = nil
      DispatchQueue.global(qos: .userInitiated).async { source.stop {} }
    }
  }

  private func fail() {
    guard !stopped else { return }
    stop()
    failed()
  }

  deinit {
    opening?.cancel()
    watchdog?.cancel()
    if let source { DispatchQueue.global(qos: .userInitiated).async { source.stop {} } }
  }
}

/// One decoder per recording socket. The source invokes decode serially
/// on its reader queue. Only the single-slot handoff crosses to the UI.
private final class ShareDecoder: @unchecked Sendable {
  private var session: VTDecompressionSession?
  private var format: CMVideoFormatDescription?
  private let lock = NSLock()
  private var pending: CGImage?

  deinit { if let session { VTDecompressionSessionInvalidate(session) } }

  func enqueue(_ image: CGImage) -> Bool {
    lock.withLock {
      let schedule = pending == nil
      pending = image
      return schedule
    }
  }

  func take() -> CGImage? {
    lock.withLock { defer { pending = nil }; return pending }
  }

  func decode(_ picture: RecordingPicture) -> CGImage? {
    if format !== picture.format {
      let size = CMVideoFormatDescriptionGetDimensions(picture.format)
      guard picture.isKey, (1...1920).contains(size.width), (1...1080).contains(size.height) else { return nil }
      if let session { VTDecompressionSessionInvalidate(session) }
      session = nil
      let options = [kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder: true] as CFDictionary
      let output = [kCVPixelBufferPixelFormatTypeKey: kCVPixelFormatType_32BGRA] as CFDictionary
      guard VTDecompressionSessionCreate(allocator: nil, formatDescription: picture.format,
        decoderSpecification: options, imageBufferAttributes: output, outputCallback: nil,
        decompressionSessionOut: &session) == noErr else { return nil }
      format = picture.format
    }
    guard let session, picture.time <= UInt64(Int64.max) else { return nil }
    var timing = CMSampleTimingInfo(duration: .invalid,
      presentationTimeStamp: CMTime(value: Int64(picture.time), timescale: 1_000_000_000), decodeTimeStamp: .invalid)
    var sample: CMSampleBuffer?
    var bytes = picture.bytes
    guard CMSampleBufferCreateReady(allocator: nil, dataBuffer: picture.data, formatDescription: picture.format,
      sampleCount: 1, sampleTimingEntryCount: 1, sampleTimingArray: &timing, sampleSizeEntryCount: 1,
      sampleSizeArray: &bytes, sampleBufferOut: &sample) == noErr, let sample else { return nil }
    // With no asynchronous or temporal processing flags the callback
    // completes before DecodeFrame returns. No frame reordering is needed.
    final class Result: @unchecked Sendable { var image: CGImage? }
    let result = Result()
    let status = VTDecompressionSessionDecodeFrame(session, sampleBuffer: sample, flags: [], infoFlagsOut: nil) {
      status, _, buffer, _, _ in
      guard status == noErr, let buffer else { return }
      var image: CGImage?
      if VTCreateCGImageFromCVPixelBuffer(buffer, options: nil, imageOut: &image) == noErr { result.image = image }
    }
    return status == noErr ? result.image : nil
  }
}
