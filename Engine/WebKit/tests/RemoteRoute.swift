// SPDX-License-Identifier: GPL-3.0-only
// Compile the same frame registration and route control as the launcher.
import WebKit

@objc(ReadyTestRoute) @MainActor public final class ReadyTestRoute: NSObject {
  private let remote: ReadyRemoteVideo

  @objc(initWithView:source:)
  public init?(view: WKWebView, source: String) {
    guard let remote = ReadyRemoteVideo(view: view, source: source) else { return nil }
    self.remote = remote
    super.init()
  }

  @objc public func select(_ active: Bool) { remote.select(active) }
  @objc public func close() { remote.close() }
}
