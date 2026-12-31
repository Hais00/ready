// SPDX-License-Identifier: GPL-3.0-only
import ReadyHostedView
import WebKit

// These selectors belong to Ready's WebKit patch. The SDK used by SwiftPM
// does not declare them. Use Objective-C dispatch so system WebKit can also
// run the launcher and the fallback tests.
@objc private protocol ReadyFrameProvider {
  @objc(readySetRefreshMilliHz:)
  optional func readySetRefreshMilliHz(_ rate: UInt32)

  @objc(readyDrawWidth:height:completionHandler:)
  optional func readyDraw(width: Int, height: Int, completionHandler: @escaping (NSData?) -> Void)

  @objc(readyCaptureWidth:height:completionHandler:)
  optional func readyCapture(width: Int, height: Int, completionHandler: @escaping (CGImage?) -> Void)
}

@MainActor enum ReadyWebKit {
  static var available: Bool {
    WKWebView.instancesRespond(to: #selector(ReadyFrameProvider.readyCapture(width:height:completionHandler:))) &&
      WKWebView.instancesRespond(to: #selector(ReadyFrameProvider.readyDraw(width:height:completionHandler:))) &&
      WKWebView.instancesRespond(to: NSSelectorFromString("readyStopDisplayCapture")) &&
      WKWebView.instancesRespond(to: NSSelectorFromString("readyDisplayCaptureActive")) &&
      WKWebView.responds(to: NSSelectorFromString("readySetVideoRoute:handler:"))
  }

  // Zero restores the native display link when the page moves back.
  static func refresh(_ view: WKWebView, hertz: Double) {
    guard let set = (view as AnyObject).readySetRefreshMilliHz else { return }
    set((1...1000).contains(hertz) ? UInt32((hertz * 1000).rounded()) : 0)
  }

  static func draw(_ view: WKWebView, width: Int, height: Int,
                   completion: @escaping @MainActor (Data?) -> Void) -> Bool {
    guard width > 0, width <= ReadyWebMaxWidth, height > 0, height <= ReadyWebMaxHeight,
          let send = (view as AnyObject).readyDraw else { return false }
    send(width, height) { commands in
      MainActor.assumeIsolated { completion(commands as Data?) }
    }
    return true
  }

  static func capture(_ view: WKWebView, width: Int, height: Int,
                      completion: @escaping @MainActor (CGImage?) -> Void) -> Bool {
    guard width > 0, width <= ReadyWebMaxWidth, height > 0, height <= ReadyWebMaxHeight,
          let send = (view as AnyObject).readyCapture else { return false }
    send(width, height) { image in
      MainActor.assumeIsolated { completion(image) }
    }
    return true
  }
}
