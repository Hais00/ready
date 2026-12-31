// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import ReadyHostedView
import WebKit

/// The bitmap and its comparison pass live on one worker. The only traffic
/// after an unchanged picture is the completion back to the main thread.
final class WebAppSurface: @unchecked Sendable {
  let name = "/rw-" + UUID().uuidString.replacingOccurrences(of: "-", with: "").prefix(24).lowercased()
  let width: Int
  let height: Int
  private let writer: OpaquePointer
  private var raster: CanvasRaster?
  private let worker = DispatchQueue(label: "app.ready.web.raster", qos: .userInitiated)

  init?(width: Int, height: Int) {
    guard width > 0, width <= ReadyWebMaxWidth, height > 0, height <= ReadyWebMaxHeight,
          let writer = ReadyWebFrameCreate(name, UInt32(width), UInt32(height)) else { return nil }
    self.width = width
    self.height = height
    self.writer = writer
  }

  deinit { ReadyWebFrameClose(writer) }

  // The capture controller serializes GPU notices with pixel publication.
  func publish(_ image: ReadyWebRaster.Image) {
    ReadyWebFramePublishImage(writer, image.stream, image.serial)
  }

  func publish(_ image: CGImage, completion: @escaping @MainActor (Int?) -> Void) {
    worker.async { [self] in
      let length = autoreleasepool { publishPixels(image) }
      DispatchQueue.main.async { completion(length) }
    }
  }

  // QRhi samples BGRA8 on the card that owns the library. Matching frames
  // need no CGContext or draw pass. The provider may have padded rows.
  private func publishPixels(_ image: CGImage) -> Int? {
    if image.width == width, image.height == height,
       image.bitsPerComponent == 8, image.bitsPerPixel == 32,
       image.byteOrderInfo == .order32Little,
       image.alphaInfo == .premultipliedFirst || image.alphaInfo == .noneSkipFirst,
       image.colorSpace?.name == CGColorSpace.sRGB, image.decode == nil,
       image.bytesPerRow >= width * 4, let data = image.dataProvider?.data,
       CFDataGetLength(data) == image.bytesPerRow * height {
      return ReadyWebFramePublish(writer, CFDataGetBytePtr(data), image.bytesPerRow, CFDataGetLength(data))
    }
    // A snapshot can have a different scale, pixel layout or color space.
    if raster == nil { raster = CanvasRaster(width: width, height: height) }
    guard let raster else { return nil }
    let context = raster.context
    context.setBlendMode(.copy)
    context.interpolationQuality = .low
    context.draw(image, in: CGRect(x: 0, y: 0, width: width, height: height))
    return ReadyWebFramePublish(writer, raster.data, raster.bytesPerRow, raster.bytesPerRow * height)
  }
}

/// Only GPU draws overlap. A memory fallback owns the shared writer
/// exclusively until its pixels have been copied to the surface.
@MainActor final class WebAppCapture {
  typealias Compositor = @MainActor (WKWebView, Int, Int, @escaping @MainActor (CGImage?) -> Void) -> Bool
  private let composite: Compositor
  private let makeRaster: (String) -> ReadyWebRaster
  private var socket: String?
  private var resident: ReadyResidentTransport?
  private var display = ReadyWebDisplay.native
  private var raster: ReadyWebRaster?
  private var displayedImage: ReadyWebRaster.Image?
  private var draws = WebAppDrawQueue<ReadyWebRaster.Image>()
  private var pacing = WebAppPacing()
  private var retryDrawAfter: TimeInterval = 0
  private weak var view: WKWebView?
  private var timer: DispatchSourceTimer?
  private var generation = UUID()
  private var publishingPixels = false
  private var refusals = 0
  private var failures = 0
  private var retryCompositorAfter: TimeInterval = 0
  private(set) var surface: WebAppSurface?
  private(set) var hasFrame = false
  var mayCapture: (() -> Bool)?
  var onFrame: ((WebAppSurface, Int) -> Void)?
  var onFailure: (() -> Void)?

  convenience init(compositor: Compositor? = nil) {
    self.init(compositor: compositor, makeRaster: ReadyWebRaster.init(socket:))
  }

  init(compositor: Compositor?, makeRaster: @escaping (String) -> ReadyWebRaster) {
    composite = compositor ?? ReadyWebKit.capture
    self.makeRaster = makeRaster
  }

  func select(socket: String?, display: ReadyWebDisplay = .native, resident: ReadyResidentTransport? = nil,
              mode: String? = nil) {
    let enabled = socket != nil ? display : .native
    let cadence = WebAppPacing(mode: mode)
    if self.socket == socket, self.display == enabled, self.resident === resident {
      // A frequency-only change keeps the page and its current image alive.
      if cadence.hertz != pacing.hertz {
        pacing = cadence
        if let view { ReadyWebKit.refresh(view, hertz: pacing.hertz) }
        wake()
      }
      return
    }
    stop()
    self.socket = socket
    self.resident = socket == nil ? nil : resident
    self.display = enabled
    pacing = cadence
  }

  func useMemory(for name: String) {
    guard surface?.name == name, raster != nil else { return }
    fallback()
  }

  func start(view: WKWebView, width: Int, height: Int) {
    if self.view === view, surface?.width == width, surface?.height == height { return }
    stop()
    guard let surface = WebAppSurface(width: width, height: height) else { onFailure?(); return }
    self.surface = surface
    self.view = view
    ReadyWebKit.refresh(view, hertz: pacing.hertz)
    raster = resident.map(ReadyWebRaster.init(resident:)) ?? socket.map(makeRaster)
    let id = generation
    let timer = DispatchSource.makeTimerSource(flags: .strict, queue: .main)
    timer.setEventHandler { [weak self] in
      guard let self, self.generation == id else { return }
      self.capture()
    }
    self.timer = timer
    timer.activate()
    wake()
  }

  func stop() {
    generation = UUID()
    timer?.cancel()
    timer = nil
    pacing.reset()
    displayedImage = nil
    draws.discard()
    raster?.stop()
    raster = nil
    retryDrawAfter = 0
    publishingPixels = false
    if let view { ReadyWebKit.refresh(view, hertz: 0) }
    view = nil
    surface = nil
    hasFrame = false
    refusals = 0
    failures = 0
    retryCompositorAfter = 0
  }

  private var now: TimeInterval { ProcessInfo.processInfo.systemUptime }
  private var limited: Bool { retryCompositorAfter != 0 || failures != 0 }

  func wake() {
    guard surface != nil else { return }
    pacing.wake(at: now)
    schedule()
  }

  private func schedule() {
    guard let timer else { return }
    let time = now
    // The same one-shot timer watches the oldest missing callback. With
    // three requests outstanding no more captures are scheduled.
    var due = draws.timeout ?? .infinity
    if !publishingPixels && !draws.full {
      due = min(due, pacing.next(at: time, limited: limited))
    }
    timer.schedule(deadline: due.isFinite ? .now() + max(0, due - time) : .distantFuture)
  }

  private func capture() {
    guard let view, let surface, mayCapture?() == true else { stop(); return }
    let time = now
    if let timeout = draws.timeout, time >= timeout { fallback(); return }
    guard !publishingPixels, !draws.full, time >= pacing.next(at: time, limited: limited) else {
      schedule()
      return
    }
    pacing.started(at: time, limited: limited)
    guard let raster, time >= retryDrawAfter else {
      compositeOrSnapshot(generation)
      return
    }
    guard let ticket = draws.start(at: time) else { return }
    let id = generation
    let accepted = ReadyWebKit.draw(view, width: surface.width, height: surface.height) { [weak self, weak raster] commands in
      guard let self, self.generation == id, let raster, self.raster === raster,
            self.draws.recorded(ticket, commands: commands ?? Data()) else { return }
      self.submit(raster, id: id)
    }
    guard id == generation else { return }
    if !accepted { fallback(); return }
    schedule()
  }

  private func submit(_ raster: ReadyWebRaster, id: UUID) {
    guard let surface, mayCapture?() == true else { stop(); return }
    while let (ticket, commands) = draws.takeSubmission(at: now) {
      // WebKit can decline a paint containing an unsupported primitive.
      guard !commands.isEmpty else { fallback(retry: 1); return }
      raster.render(commands, width: surface.width, height: surface.height) { [weak self] image in
        guard let self, self.generation == id, self.draws.rendered(ticket, image: image) else { return }
        self.deliver(id)
      }
    }
    schedule()
  }

  private func deliver(_ id: UUID) {
    guard let surface, mayCapture?() == true else { stop(); return }
    while generation == id, let delivery = draws.takeDelivery() {
      guard let image = delivery.image else {
        guard resident != nil else { fallback(); return }
        // A timed video frame can expire before its display list arrives.
        // Prefer a fresh queued picture, then fall back on repeated refusal.
        refusals += 1
        if refusals >= 3 { fallback(retry: 0.1); return }
        continue
      }
      refusals = 0
      failures = 0
      retryCompositorAfter = 0
      if let previous = displayedImage, image.stream == previous.stream, image.serial <= previous.serial {
        if image == previous { pacing.repeated(at: now) }
        continue
      }
      displayedImage = image
      surface.publish(image)
      changed(surface, bytes: 16)
    }
    if generation == id { schedule() }
  }

  private func changed(_ surface: WebAppSurface, bytes: Int) {
    pacing.changed(at: now)
    hasFrame = true
    onFrame?(surface, bytes)
  }

  private func fallback(retry: TimeInterval? = nil) {
    draws.discard()
    refusals = 0
    if let retry { retryDrawAfter = now + retry }
    else {
      raster?.stop()
      raster = nil
    }
    guard !publishingPixels else { return }
    pacing.started(at: now, limited: limited)
    compositeOrSnapshot(generation)
  }

  private func compositeOrSnapshot(_ id: UUID) {
    guard let view, let surface, mayCapture?() == true else { stop(); return }
    publishingPixels = true
    displayedImage = nil
    schedule()
    if now >= retryCompositorAfter {
      let accepted = composite(view, surface.width, surface.height) { [weak self] image in
        guard let self, self.generation == id else { return }
        if let image {
          self.retryCompositorAfter = 0
          self.publish(image, id: id)
        } else {
          // A transient failure (e.g. first frame after a resize) should
          // not stall input, nor disable the compositor for this tab.
          self.retryCompositorAfter = ProcessInfo.processInfo.systemUptime + 1
          self.snapshot(id)
        }
      }
      if accepted { return }
      retryCompositorAfter = .infinity
    }
    snapshot(id)
  }

  private func snapshot(_ id: UUID) {
    guard let view, let surface, mayCapture?() == true else { stop(); return }
    let config = WKSnapshotConfiguration()
    config.rect = view.bounds
    // WKWebView multiplies snapshotWidth by the backing scale on macOS.
    config.snapshotWidth = NSNumber(value: Double(surface.width) / (view.window?.backingScaleFactor ?? 1))
    view.takeSnapshot(with: config) { [weak self] image, _ in
      guard let self, self.generation == id else { return }
      self.publish(image?.cgImage(forProposedRect: nil, context: nil, hints: nil), id: id)
    }
  }

  private func publish(_ image: CGImage?, id: UUID) {
    guard let surface, mayCapture?() == true else { stop(); return }
    guard let image else { finished(id, bytes: nil); return }
    surface.publish(image) { [weak self] count in self?.finished(id, bytes: count) }
  }

  private func finished(_ id: UUID, bytes: Int?) {
    // A resize or a trip to the Mac can invalidate a request while either
    // WebKit or the worker owns its picture. Never unlock the new route.
    guard generation == id, let surface else { return }
    publishingPixels = false
    guard mayCapture?() == true else { stop(); return }
    if let bytes {
      failures = 0
      if bytes > 0 { changed(surface, bytes: bytes) }
    } else {
      failures += 1
      if failures >= 4 { stop(); onFailure?(); return }
    }
    if generation == id { schedule() }
  }
}
