// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import AuthenticationServices
import LauncherCore
import WebKit

enum MicrosoftLoginResult: Equatable {
  case callback(URL)
  case cancelled
  case failed
}

/// Microsoft's page in the system's sign-in window. macOS gives the redirect only to this session, so the
/// address needs no entry in Info.plist and no other app can receive it.
@MainActor final class MicrosoftSystemLogin: NSObject, ASWebAuthenticationPresentationContextProviding {
  private var session: ASWebAuthenticationSession?
  private var result: ((MicrosoftLoginResult) -> Void)?
  private let anchor: NSWindow

  init(page: XboxSignInPage, window: NSWindow, result: @escaping (MicrosoftLoginResult) -> Void) {
    anchor = window
    self.result = result
    super.init()
    let session = ASWebAuthenticationSession(url: page.url, callbackURLScheme: page.callbackScheme) {
      [weak self] callback, error in
      let outcome: MicrosoftLoginResult
      if let callback { outcome = .callback(callback) }
      else { outcome = (error as? ASWebAuthenticationSessionError)?.code == .canceledLogin ? .cancelled : .failed }
      DispatchQueue.main.async { MainActor.assumeIsolated { self?.finish(outcome) } }
    }
    session.presentationContextProvider = self
    // Two profiles of Ready must not share the browser's account.
    session.prefersEphemeralWebBrowserSession = true
    self.session = session
  }

  func start() {
    if session?.start() != true { finish(.failed) }
  }

  func stop() {
    result = nil
    session?.cancel()
    session = nil
  }

  private func finish(_ outcome: MicrosoftLoginResult) {
    let reply = result
    result = nil
    session = nil
    reply?(outcome)
  }

  nonisolated func presentationAnchor(for session: ASWebAuthenticationSession) -> ASPresentationAnchor {
    MainActor.assumeIsolated { anchor }
  }
}

/// The same page for a library on an external display, where macOS cannot put its sign-in window. Like
/// the Epic page it has a private session, which ends with the attempt.
@MainActor final class MicrosoftBrowserLogin: NSObject, StoreBrowserLogin, WKNavigationDelegate, WKUIDelegate {
  let view: WKWebView
  var onHost: ((String) -> Void)?
  private let page: XboxSignInPage
  private var result: ((MicrosoftLoginResult) -> Void)?

  init(page: XboxSignInPage, result: @escaping (MicrosoftLoginResult) -> Void) {
    self.page = page
    self.result = result
    let configuration = WKWebViewConfiguration()
    configuration.websiteDataStore = .nonPersistent()
    configuration.applicationNameForUserAgent = WebDesktopAgent.product
    configuration.preferences.javaScriptCanOpenWindowsAutomatically = false
    configuration.preferences.tabFocusesLinks = true
    view = WKWebView(frame: .zero, configuration: configuration)
    super.init()
    view.navigationDelegate = self
    view.uiDelegate = self
    view.setAccessibilityLabel(loc("Accedi a Microsoft"))
    view.underPageBackgroundColor = .white
  }

  func start() {
    guard result != nil else { return }
    view.load(URLRequest(url: page.url, cachePolicy: .reloadIgnoringLocalCacheData))
  }

  func stop() {
    result = nil
    view.navigationDelegate = nil
    view.uiDelegate = nil
    view.stopLoading()
    view.removeFromSuperview()
  }

  private func finish(_ outcome: MicrosoftLoginResult) {
    let reply = result
    stop()
    reply?(outcome)
  }

  func webView(_ webView: WKWebView, decidePolicyFor action: WKNavigationAction,
               decisionHandler: @escaping (WKNavigationActionPolicy) -> Void) {
    guard result != nil, !action.shouldPerformDownload else { decisionHandler(.cancel); return }
    if action.targetFrame?.isMainFrame == false {
      decisionHandler(action.request.url?.scheme == page.callbackScheme ? .cancel : .allow)
      return
    }
    guard let url = action.request.url else { decisionHandler(.cancel); return }
    if url.scheme == page.callbackScheme {
      decisionHandler(.cancel)
      finish(.callback(url))
      return
    }
    guard url.scheme == "https", url.host != nil, url.user == nil, url.password == nil else {
      decisionHandler(.cancel)
      return
    }
    if action.targetFrame == nil {
      decisionHandler(.cancel)
      view.load(action.request)
    } else {
      decisionHandler(.allow)
    }
  }

  func webView(_ webView: WKWebView, didCommit navigation: WKNavigation!) {
    onHost?(webView.url?.host ?? "")
  }

  func webView(_ webView: WKWebView, didFail navigation: WKNavigation!, withError error: Error) { failed(error) }
  func webView(_ webView: WKWebView, didFailProvisionalNavigation navigation: WKNavigation!, withError error: Error) {
    failed(error)
  }
  func webViewWebContentProcessDidTerminate(_ webView: WKWebView) { finish(.failed) }

  private func failed(_ error: Error) {
    let error = error as NSError
    // A page left for another one, or for the redirect that is not loaded.
    let replaced = error.code == NSURLErrorCancelled || (error.domain == "WebKitErrorDomain" && error.code == 102)
    if !replaced { finish(.failed) }
  }
}
