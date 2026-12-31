// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import WebKit

/// One isolated world per document. Only frames that actually play video
/// register. A frame never supplies a URL, a script or the routing decision.
@MainActor final class ReadyRemoteVideo: NSObject, WKScriptMessageHandler {
  static let world = WKContentWorld.world(name: "ReadyRemote")
  private static let channel = "readyVideoFrame"
  private static let bundled: String? = {
    guard let url = Bundle.main.url(forResource: "ReadyRemote", withExtension: "js") else { return nil }
    return try? String(contentsOf: url, encoding: .utf8)
  }()
  private static let bootstrap = """
    (() => {
      const id = Array.from(crypto.getRandomValues(new Uint32Array(4))).join('-');
      const report = active => webkit.messageHandlers.readyVideoFrame.postMessage({id, active});
      let registered = false;
      function register() {
        if (registered) return;
        registered = true;
        report(true);
      }
      document.addEventListener('playing', event => {
        if (event.isTrusted && event.target instanceof HTMLVideoElement) register();
      }, true);
      addEventListener('pagehide', () => {
        if (registered) report(false);
        registered = false;
      });
      addEventListener('pageshow', () => {
        if (Array.from(document.querySelectorAll('video')).some(v => !v.paused)) register();
      });
    })();
    """
  private weak var view: WKWebView?
  private var frames = [String: WKFrameInfo]()
  private var external = false
  private let script: String

  init?(view: WKWebView, source: String? = nil) {
    guard let script = source ?? Self.bundled, !script.isEmpty else { return nil }
    self.script = script
    self.view = view
    super.init()
    let controller = view.configuration.userContentController
    controller.add(self, contentWorld: Self.world, name: Self.channel)
    controller.addUserScript(WKUserScript(source: Self.bootstrap, injectionTime: .atDocumentStart,
                                         forMainFrameOnly: false, in: Self.world))
  }

  func userContentController(_ controller: WKUserContentController, didReceive message: WKScriptMessage) {
    guard let view, message.webView === view, message.world == Self.world,
          let info = message.body as? [String: Any], let id = info["id"] as? String,
          let active = info["active"] as? Bool else { return }
    guard active else { frames[id] = nil; return }
    guard frames.count < 64 else { return }
    frames[id] = message.frameInfo
    if external { apply(to: message.frameInfo) }
  }

  func select(_ enabled: Bool) {
    guard enabled != external else { return }
    external = enabled
    for frame in frames.values { apply(to: frame) }
  }

  private func apply(to frame: WKFrameInfo) {
    let source = external ? "globalThis.__readyExternal = true;\n" + script
      : "globalThis.__readyExternal = false; globalThis.__readyRoute?.(false)"
    view?.evaluateJavaScript(source, in: frame, in: Self.world, completionHandler: nil)
  }

  func reset() { frames.removeAll() }

  func close() {
    view?.configuration.userContentController.removeScriptMessageHandler(forName: Self.channel, contentWorld: Self.world)
    frames.removeAll()
    view = nil
  }
}
