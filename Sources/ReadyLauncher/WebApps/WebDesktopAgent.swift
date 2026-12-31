// SPDX-License-Identifier: GPL-3.0-only
import Foundation

/// Some sites give an unbranded WKWebView the mobile app landing page.
/// Keep WebKit's Mac platform tokens and add the desktop Safari product.
enum WebDesktopAgent {
  static let product: String = {
    let safari = Bundle(path: "/Applications/Safari.app")
    let version = safari?.object(forInfoDictionaryKey: "CFBundleShortVersionString") as? String
    return "Version/\(majorMinor(version)) Safari/605.1.15"
  }()

  static func majorMinor(_ version: String?) -> String {
    let parts = (version ?? "").split(separator: ".", omittingEmptySubsequences: false)
    guard parts.count >= 2, let major = UInt(parts[0]), major > 0, let minor = UInt(parts[1]) else {
      return "27.0" // Safari generation targeted by the bundled macOS 27 WebKit.
    }
    return "\(major).\(minor)"
  }

  /// Icon downloads use URLSession, which does not supply WebKit's prefix.
  static let httpHeader = "Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/605.1.15 (KHTML, like Gecko) " + product
}
