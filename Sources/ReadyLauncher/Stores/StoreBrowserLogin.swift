// SPDX-License-Identifier: GPL-3.0-only
import WebKit

/// A sign-in page inside Ready, which the library on an external display can show as well.
@MainActor protocol StoreBrowserLogin: AnyObject {
  var view: WKWebView { get }
  var onHost: ((String) -> Void)? { get set }
  func start()
  func stop()
}
