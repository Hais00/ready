// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import Foundation
import LauncherCore
import WebKit

/// Match the callback selected by ReadyEpic, including its client ID.
/// A page's own scripts, subframes and arbitrary Epic links cannot submit a code.
struct EpicBrowserRequest {
  let login: URL
  private let clientID: String

  init?(_ value: String) {
    guard value.utf8.count <= 2048, let login = URL(string: value),
          let parts = Self.endpoint(login, path: "/id/login"),
          let items = parts.queryItems, items.count == 1, items[0].name == "redirectUrl",
          let redirect = items[0].value.flatMap(URL.init(string:)),
          let id = Self.client(redirect) else { return nil }
    self.login = login
    clientID = id
  }

  private static func endpoint(_ url: URL, path: String) -> URLComponents? {
    guard let parts = URLComponents(url: url, resolvingAgainstBaseURL: false),
          parts.scheme == "https", parts.percentEncodedHost == "www.epicgames.com",
          parts.user == nil, parts.password == nil, parts.port == nil,
          parts.percentEncodedPath == path, parts.fragment == nil else { return nil }
    return parts
  }

  private static func client(_ url: URL) -> String? {
    guard let items = endpoint(url, path: "/id/api/redirect")?.queryItems,
          items.count == 2, items.contains(URLQueryItem(name: "responseType", value: "code")),
          let id = items.first(where: { $0.name == "clientId" })?.value,
          !id.isEmpty, id.utf8.count <= 256, id.utf8.allSatisfy({ (33...126).contains($0) && $0 != 58 }) else { return nil }
    return id
  }

  func matches(_ url: URL?) -> Bool {
    guard let url else { return false }
    return Self.client(url) == clientID
  }

  func accepts(_ response: URLResponse, mainFrame: Bool) -> Bool {
    guard mainFrame, let http = response as? HTTPURLResponse,
          http.statusCode == 200, matches(http.url), http.mimeType?.lowercased() == "application/json" else { return false }
    return true
  }

  static func code(in text: String) -> String? {
    guard text.utf8.count <= 8192,
          let object = try? JSONSerialization.jsonObject(with: Data(text.utf8)) as? [String: Any],
          object["error"] == nil, object["errorCode"] == nil, object["errors"] == nil,
          let code = (object["authorizationCode"] ?? object["code"]) as? String,
          !code.isEmpty, code.utf8.count <= 512,
          code.utf8.allSatisfy({ (48...57).contains($0) || (65...90).contains($0) || (97...122).contains($0) || $0 == 45 || $0 == 95 })
    else { return nil }
    return code
  }
}

/// One private WebKit session per attempt. No website data, JavaScript
/// message handlers or navigation history shared with the user's web apps.
@MainActor final class EpicBrowserLogin: NSObject, StoreBrowserLogin, WKNavigationDelegate, WKUIDelegate {
  let view: WKWebView
  private let request: EpicBrowserRequest
  private var result: ((String?) -> Void)?
  private var receivingJSON = false
  var onHost: ((String) -> Void)?
  var onReceiving: (() -> Void)?

  init(request: EpicBrowserRequest, result: @escaping (String?) -> Void) {
    self.request = request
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
    view.setAccessibilityLabel(loc("Accedi a Epic Games"))
    view.underPageBackgroundColor = .black
  }

  func start() {
    guard result != nil else { return }
    view.load(URLRequest(url: request.login, cachePolicy: .reloadIgnoringLocalCacheData))
  }

  func stop() {
    result = nil
    view.navigationDelegate = nil
    view.uiDelegate = nil
    view.stopLoading()
    view.removeFromSuperview()
  }

  private func finish(_ code: String?) {
    let reply = result
    stop()
    reply?(code)
  }

  func webView(_ webView: WKWebView, decidePolicyFor action: WKNavigationAction,
               decisionHandler: @escaping (WKNavigationActionPolicy) -> Void) {
    guard result != nil, webView === view, !action.shouldPerformDownload else { decisionHandler(.cancel); return }
    // Authentication can include federated HTTPS destinations. No custom
    // protocol may open a different application or a system browser.
    if action.targetFrame?.isMainFrame == false { decisionHandler(.allow); return }
    guard !receivingJSON, let url = action.request.url, url.scheme == "https",
          url.host != nil, url.user == nil, url.password == nil else { decisionHandler(.cancel); return }
    if action.targetFrame == nil {
      decisionHandler(.cancel)
      view.load(action.request)
      return
    }
    decisionHandler(.allow)
  }

  func webView(_ webView: WKWebView, decidePolicyFor response: WKNavigationResponse,
               decisionHandler: @escaping (WKNavigationResponsePolicy) -> Void) {
    guard result != nil, webView === view else { decisionHandler(.cancel); return }
    guard response.isForMainFrame else { decisionHandler(.allow); return }
    if request.matches(response.response.url) {
      guard request.accepts(response.response, mainFrame: true), response.canShowMIMEType else {
        decisionHandler(.cancel)
        finish(nil)
        return
      }
      // Hide the whole surface before WebKit commits the JSON document.
      receivingJSON = true
      view.isHidden = true
      onReceiving?()
    }
    decisionHandler(response.canShowMIMEType ? .allow : .cancel)
  }

  func webView(_ webView: WKWebView, didCommit navigation: WKNavigation!) {
    if !receivingJSON { onHost?(webView.url?.host ?? "") }
  }

  func webView(_ webView: WKWebView, didFinish navigation: WKNavigation!) {
    guard receivingJSON, webView === view, request.matches(view.url), let endpoint = view.url else { return }
    Self.readResponse(view, endpoint: endpoint) { [weak self] code in
      guard let self, self.result != nil, self.request.matches(self.view.url) else { return }
      self.finish(code)
    }
  }

  // Read the one-time response in place. A second request could issue
  // another grant. Never evaluate code supplied by the page.
  static func readResponse(_ view: WKWebView, endpoint: URL, completion: @escaping (String?) -> Void) {
    view.callAsyncJavaScript("""
      if (location.href !== expected || document.contentType !== 'application/json') return null;
      const body = document.querySelector('pre') || document.body;
      const text = body?.textContent || '';
      return text.length <= 8192 ? text : null;
      """, arguments: ["expected":endpoint.absoluteString], in: nil, in: .defaultClient) { value in
      guard case .success(let data) = value, let text = data as? String else { completion(nil); return }
      completion(EpicBrowserRequest.code(in: text))
    }
  }

  func webView(_ webView: WKWebView, didFail navigation: WKNavigation!, withError error: Error) {
    if (error as NSError).code != NSURLErrorCancelled { finish(nil) }
  }

  func webView(_ webView: WKWebView, didFailProvisionalNavigation navigation: WKNavigation!, withError error: Error) {
    if (error as NSError).code != NSURLErrorCancelled { finish(nil) }
  }

  func webViewWebContentProcessDidTerminate(_ webView: WKWebView) { finish(nil) }
}
