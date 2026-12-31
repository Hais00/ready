// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import WebKit

/// Never walk sign-in subviews when serializing projected controls. The
/// QR and the browser are transient, just like Ready's web page surfaces.
@MainActor final class StoreLoginContent: ReadyFlippedView {}

struct StoreLoginDisplay: Encodable {
  let surface: String
  let width, height: Int
  let x, y, displayWidth, displayHeight: CGFloat
  let interactive: Bool
}

@MainActor final class StoreLoginMirror {
  private let capture = WebAppCapture()
  private var symbol: CGImage?
  private var frame: WebAppSurface?
  var onChange: (() -> Void)?
  var send: ((String) -> Void)?

  func display(in bounds: CGRect, interactive: Bool) -> StoreLoginDisplay? {
    guard let frame else { return nil }
    return StoreLoginDisplay(surface: frame.name, width: frame.width, height: frame.height,
      x: bounds.minX, y: bounds.minY, displayWidth: bounds.width, displayHeight: bounds.height,
      interactive: interactive)
  }

  func show(_ image: CGImage) {
    guard image !== symbol else { return }
    stop()
    guard let surface = WebAppSurface(width: image.width, height: image.height) else { return }
    symbol = image
    surface.publish(image) { [weak self] bytes in
      guard let self, self.symbol === image, bytes != nil else { return }
      self.publish(surface)
    }
  }

  func show(_ view: WKWebView) {
    let width = Int(view.bounds.width.rounded()), height = Int(view.bounds.height.rounded())
    guard width > 0, height > 0 else { return }
    if symbol != nil || frame?.width != width || frame?.height != height { stop() }
    // Keep login frames in the private shared-memory transport. The
    // external display uses the same ReadyWebSurface as other web views.
    capture.mayCapture = { [weak view] in view?.window != nil && view?.isHidden == false }
    capture.onFrame = { [weak self] surface, _ in self?.publish(surface) }
    capture.start(view: view, width: width, height: height)
  }

  private func publish(_ surface: WebAppSurface) {
    let changed = frame !== surface
    frame = surface
    if changed { onChange?() }
    send?(surface.name)
  }

  func pointer(_ value: String, view: WKWebView) {
    let parts = value.split(separator: ",")
    guard parts.count == 6, let frame, frame.name == parts[0], capture.hasFrame else { return }
    capture.wake()
    view.readyPointer(parts)
  }

  func wake() { capture.wake() }

  func stop() {
    capture.stop()
    frame = nil
    symbol = nil
  }
}
