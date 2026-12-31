// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import CryptoKit
import Foundation
import ImageIO
import UniformTypeIdentifiers

/// A saved site's tile. The image keeps the pixels the site published, up to
/// `maximumSide`, including transparency and its color profile. Requests send
/// no cookies, credentials or referring page.
struct WebAppIcon: Sendable {
  /// Bump when the search can find better pictures than before. Profiles
  /// with an older record look again without any action from the user.
  static let searchVersion = 2
  static let maximumSide = 1024
  /// Below this size an enlarged favicon looks blurred. The tile then shows
  /// its monogram on the icon's own color instead.
  static let minimumDisplayed = 64
  static let fileLimit = 8 * 1024 * 1024

  struct Traits: Sendable, Equatable {
    /// Square and opaque in every corner, like an Apple touch icon. Its own
    /// background fills the rounded tile.
    var fullBleed = false
    /// Mostly dark glyph on transparency. It needs a light tile.
    var dark = false
    /// Average color of the visible pixels, sRGB 0...1.
    var accent: (Double, Double, Double) = (0.18, 0.25, 0.44)
    static func == (a: Self, b: Self) -> Bool {
      a.fullBleed == b.fullBleed && a.dark == b.dark && a.accent == b.accent
    }
  }

  let image: CGImage
  let png: Data
  let traits: Traits
  /// Content identity, so a renderer can replace a cached file.
  let revision: String
  var pixels: Int { min(image.width, image.height) }
  var displayable: Bool { pixels >= Self.minimumDisplayed }

  /// The tile color behind the picture, or behind the monogram.
  var background: (Double, Double, Double) {
    let (r, g, b) = traits.accent
    if traits.fullBleed { return (r, g, b) }
    if displayable && traits.dark { return (0.93, 0.93, 0.94) }
    // A deep shade of the brand color keeps white initials readable.
    let k = displayable ? 0.34 : 0.55
    return (0.05 + r * k, 0.05 + g * k, 0.06 + b * k)
  }
  var backgroundHex: String {
    let (r, g, b) = background
    return String(format: "#%02x%02x%02x", Int(r * 255), Int(g * 255), Int(b * 255))
  }

  /// A small copy without transparent margins. A maskable icon keeps a wide
  /// safe area that would shrink its logo beside the header's glyphs.
  func trimmed(_ side: Int = 96) -> CGImage {
    let scale = CGFloat(side) / CGFloat(max(image.width, image.height))
    let width = max(1, Int(CGFloat(image.width) * scale)), height = max(1, Int(CGFloat(image.height) * scale))
    guard let raster = CGContext(data: nil, width: width, height: height, bitsPerComponent: 8, bytesPerRow: width * 4,
                                 space: CGColorSpace(name: CGColorSpace.sRGB)!,
                                 bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue) else { return image }
    raster.interpolationQuality = .high
    raster.draw(image, in: CGRect(x: 0, y: 0, width: width, height: height))
    guard let small = raster.makeImage() else { return image }
    guard !traits.fullBleed, let pixels = raster.data?.assumingMemoryBound(to: UInt8.self) else { return small }
    var left = width, right = -1, top = height, bottom = -1
    for y in 0..<height {
      for x in 0..<width where pixels[(y * width + x) * 4 + 3] > 24 {
        left = min(left, x); right = max(right, x); top = min(top, y); bottom = max(bottom, y)
      }
    }
    guard right >= left, bottom >= top else { return small }
    return small.cropping(to: CGRect(x: left, y: top, width: right - left + 1, height: bottom - top + 1)) ?? small
  }

  static func decode(_ data: Data) -> Self? {
    guard !data.isEmpty, data.count <= fileLimit else { return nil }
    if let image = raster(data) ?? vector(data) { return make(image) }
    return nil
  }

  static func make(_ image: CGImage) -> Self? {
    let png = NSMutableData()
    guard let destination = CGImageDestinationCreateWithData(png, UTType.png.identifier as CFString, 1, nil) else { return nil }
    CGImageDestinationAddImage(destination, image, nil)
    guard CGImageDestinationFinalize(destination) else { return nil }
    let digest = SHA256.hash(data: png as Data).prefix(8).map { String(format: "%02x", $0) }.joined()
    return Self(image: image, png: png as Data, traits: analyze(image), revision: digest)
  }

  /// ICO, PNG, JPEG, GIF, WebP and BMP. A multi-resolution favicon gives
  /// its largest frame. Only pictures above `maximumSide` are reduced.
  private static func raster(_ data: Data) -> CGImage? {
    guard let source = CGImageSourceCreateWithData(data as CFData, [kCGImageSourceShouldCache: false] as CFDictionary),
          let type = CGImageSourceGetType(source) as String?,
          [UTType.ico, .png, .jpeg, .gif, .webP, .bmp, .icns].contains(where: { $0.identifier == type }) else { return nil }
    var selected: Int?, size = 0
    for index in 0..<min(32, CGImageSourceGetCount(source)) {
      guard let properties = CGImageSourceCopyPropertiesAtIndex(source, index, nil) as? [CFString: Any],
            let w = properties[kCGImagePropertyPixelWidth] as? Int, let h = properties[kCGImagePropertyPixelHeight] as? Int,
            (1...8192).contains(w), (1...8192).contains(h), w * h <= 4096 * 4096,
            // Banners and wordmarks are not icons.
            max(w, h) <= min(w, h) * 3, min(w, h) > size else { continue }
      size = min(w, h)
      selected = index
    }
    guard let selected else { return nil }
    let properties = CGImageSourceCopyPropertiesAtIndex(source, selected, nil) as? [CFString: Any]
    let side = max(properties?[kCGImagePropertyPixelWidth] as? Int ?? 0, properties?[kCGImagePropertyPixelHeight] as? Int ?? 0)
    if side <= maximumSide, (properties?[kCGImagePropertyOrientation] as? Int ?? 1) == 1 {
      return CGImageSourceCreateImageAtIndex(source, selected, [kCGImageSourceShouldCacheImmediately: true] as CFDictionary)
    }
    let options = [kCGImageSourceCreateThumbnailFromImageAlways: true,
                   kCGImageSourceCreateThumbnailWithTransform: true,
                   kCGImageSourceShouldCacheImmediately: true,
                   kCGImageSourceThumbnailMaxPixelSize: min(side, maximumSide)] as CFDictionary
    return CGImageSourceCreateThumbnailAtIndex(source, selected, options)
  }

  /// SVG has no pixel size. Draw it once at 512 points with its own aspect.
  private static func vector(_ data: Data) -> CGImage? {
    guard data.count <= 1024 * 1024 else { return nil }
    let head = String(decoding: data.prefix(2048), as: UTF8.self).lowercased()
    guard head.contains("<svg"), let picture = NSImage(data: data),
          picture.representations.contains(where: { String(describing: type(of: $0)).contains("SVG") }),
          picture.size.width > 0, picture.size.height > 0 else { return nil }
    let side = 512.0
    let scale = side / max(picture.size.width, picture.size.height)
    let width = max(1, Int((picture.size.width * scale).rounded())), height = max(1, Int((picture.size.height * scale).rounded()))
    guard let context = CGContext(data: nil, width: width, height: height, bitsPerComponent: 8, bytesPerRow: 0,
                                  space: CGColorSpace(name: CGColorSpace.sRGB)!,
                                  bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue) else { return nil }
    NSGraphicsContext.saveGraphicsState()
    NSGraphicsContext.current = NSGraphicsContext(cgContext: context, flipped: false)
    picture.draw(in: CGRect(x: 0, y: 0, width: width, height: height))
    NSGraphicsContext.restoreGraphicsState()
    return context.makeImage()
  }

  static func analyze(_ image: CGImage) -> Traits {
    let n = 32
    var pixels = [UInt8](repeating: 0, count: n * n * 4)
    var traits = Traits()
    let drawn = pixels.withUnsafeMutableBytes { raw -> Bool in
      guard let context = CGContext(data: raw.baseAddress, width: n, height: n, bitsPerComponent: 8, bytesPerRow: n * 4,
                                    space: CGColorSpace(name: CGColorSpace.sRGB)!,
                                    bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue) else { return false }
      context.interpolationQuality = .medium
      context.draw(image, in: CGRect(x: 0, y: 0, width: n, height: n))
      return true
    }
    guard drawn else { return traits }
    func alpha(_ x: Int, _ y: Int) -> Int { Int(pixels[(y * n + x) * 4 + 3]) }
    let square = abs(image.width - image.height) * 25 <= max(image.width, image.height)
    traits.fullBleed = square && [(1, 1), (n - 2, 1), (1, n - 2), (n - 2, n - 2), (n / 2, 0), (0, n / 2)]
      .allSatisfy { alpha($0.0, $0.1) >= 245 }
    var r = 0.0, g = 0.0, b = 0.0, weight = 0.0
    for i in stride(from: 0, to: pixels.count, by: 4) {
      let a = Double(pixels[i + 3])
      guard a > 24 else { continue }
      // Premultiplied samples: their sum over the summed coverage is the
      // coverage-weighted average of the visible color.
      r += Double(pixels[i]); g += Double(pixels[i + 1]); b += Double(pixels[i + 2])
      weight += a
    }
    guard weight > 0 else { return traits }
    traits.accent = (min(1, r / weight), min(1, g / weight), min(1, b / weight))
    let (lr, lg, lb) = traits.accent
    let luminance = 0.2126 * lr + 0.7152 * lg + 0.0722 * lb
    traits.dark = !traits.fullBleed && luminance < 0.2
    return traits
  }
}

/// What is stored beside the picture of a saved site, per profile.
struct WebAppIconRecord: Codable, Equatable {
  var version: Int
  var pixels: Int
  var checked: Date

  /// Old 128-pixel favicons are replaced at the next start. A good icon is
  /// rechecked monthly, a poor one weekly. A failed search keeps the old one.
  func needsRefresh(now: Date = Date()) -> Bool {
    if version < WebAppIcon.searchVersion { return true }
    let age = now.timeIntervalSince(checked)
    return age < 0 || age > (pixels >= 192 ? 30 : 7) * 86_400
  }
}

/// Finds the best picture a site publishes: its Web App Manifest, Apple
/// touch icons, declared PNG or SVG icons, then `/favicon.ico`.
enum WebAppIconSearch {
  struct Candidate: Equatable {
    enum Origin: Int, Comparable {
      case favicon, implicitTouch, link, appleTouch, manifest
      static func < (a: Self, b: Self) -> Bool { a.rawValue < b.rawValue }
    }
    let url: URL
    /// Largest declared side. `nil` is unknown, `Int.max` scalable.
    let size: Int?
    let origin: Origin
    var maskable = false
    var vector = false
  }

  // Large pages declare their manifest after inline scripts (YouTube: 0.8 MB).
  static let htmlLimit = 1536 * 1024
  static let manifestLimit = 256 * 1024
  static let imageLimit = 3 * 1024 * 1024
  static let downloads = 6

  // MARK: Parsing

  static func links(html: String, base: URL) -> (icons: [Candidate], manifest: URL?) {
    var document = String(html.prefix(htmlLimit))
    if let end = document.range(of: "</head", options: .caseInsensitive) { document = String(document[..<end.lowerBound]) }
    var base = base, icons = [Candidate](), manifest: URL?
    for tag in tags(document, name: "base") {
      if let href = tag["href"], let url = URL(string: decode(href), relativeTo: base)?.absoluteURL { base = url; break }
    }
    for tag in tags(document, name: "link") {
      guard let rel = tag["rel"]?.lowercased(), let href = tag["href"].map(decode), !href.isEmpty,
            let url = URL(string: href, relativeTo: base)?.absoluteURL else { continue }
      let kinds = Set(rel.split(whereSeparator: \.isWhitespace).map(String.init))
      if kinds.contains("manifest") { manifest = manifest ?? url; continue }
      let type = tag["type"]?.lowercased() ?? ""
      let vector = type.contains("svg") || url.path.lowercased().hasSuffix(".svg")
      let origin: Candidate.Origin
      if kinds.contains("apple-touch-icon") || kinds.contains("apple-touch-icon-precomposed") { origin = .appleTouch }
      else if kinds.contains("icon") || kinds.contains("fluid-icon") { origin = .link }
      else { continue }   // mask-icon is a monochrome Safari pinned tab glyph
      icons.append(Candidate(url: url, size: vector ? Int.max : size(tag["sizes"]) ?? (origin == .appleTouch ? 180 : nil),
                             origin: origin, vector: vector))
    }
    return (icons, manifest)
  }

  static func manifest(_ data: Data, base: URL) -> [Candidate] {
    guard data.count <= manifestLimit, let object = try? JSONSerialization.jsonObject(with: data) as? [String: Any],
          let icons = object["icons"] as? [[String: Any]] else { return [] }
    return icons.prefix(64).compactMap { icon in
      guard let source = icon["src"] as? String, let url = URL(string: source, relativeTo: base)?.absoluteURL else { return nil }
      let purposes = Set(((icon["purpose"] as? String) ?? "any").lowercased().split(separator: " ").map(String.init))
      guard purposes.contains("any") || purposes.contains("maskable") else { return nil }   // monochrome
      let type = (icon["type"] as? String ?? "").lowercased()
      let vector = type.contains("svg") || url.path.lowercased().hasSuffix(".svg")
      return Candidate(url: url, size: vector ? Int.max : size(icon["sizes"] as? String),
                       origin: .manifest, maskable: !purposes.contains("any"), vector: vector)
    }
  }

  /// "16x16 32x32 512x512" or "any". Returns the largest side.
  static func size(_ value: String?) -> Int? {
    guard let value = value?.lowercased(), !value.isEmpty else { return nil }
    if value.split(separator: " ").contains("any") { return Int.max }
    return value.split(whereSeparator: \.isWhitespace).compactMap { item -> Int? in
      let parts = item.split(separator: "x")
      guard parts.count == 2, let w = Int(parts[0]), let h = Int(parts[1]), w > 0, h > 0 else { return nil }
      return min(w, h)
    }.max()
  }

  /// 512 and 256 first. Larger files are only worth it without those, and a
  /// declared size beats a guess. Ties go to the richer source.
  static func rank(_ candidates: [Candidate]) -> [Candidate] {
    func score(_ c: Candidate) -> Int {
      let side = c.size ?? (c.origin == .favicon ? 32 : 96)
      let fit: Int
      switch side {
      case Int.max: fit = 900
      case 512: fit = 1000
      case 256..<512: fit = 960 + side / 16
      case 513...1024: fit = 970
      case 1025...: fit = 880
      case 180..<256: fit = 800 + side / 4
      default: fit = side * 4
      }
      return fit * 10 + c.origin.rawValue * 2 + (c.maskable ? 0 : 1)
    }
    var seen = Set<URL>()
    return candidates.filter { seen.insert($0.url).inserted }.enumerated()
      .sorted { score($0.element) != score($1.element) ? score($0.element) > score($1.element) : $0.offset < $1.offset }
      .map(\.element)
  }

  private static func tags(_ html: String, name: String) -> [[String: String]] {
    guard let pattern = try? NSRegularExpression(pattern: "<" + name + "\\b([^>]{0,4096})>", options: .caseInsensitive),
          let attribute = try? NSRegularExpression(
            pattern: "([a-zA-Z_:-]+)\\s*=\\s*(\"([^\"]*)\"|'([^']*)'|([^\\s\"'>]+))") else { return [] }
    let text = html as NSString
    return pattern.matches(in: html, range: NSRange(location: 0, length: text.length)).prefix(256).map { match in
      let body = text.substring(with: match.range(at: 1))
      let inner = body as NSString
      var values = [String: String]()
      for a in attribute.matches(in: body, range: NSRange(location: 0, length: inner.length)) {
        let key = inner.substring(with: a.range(at: 1)).lowercased()
        let value = [3, 4, 5].lazy.map { a.range(at: $0) }.first { $0.location != NSNotFound }.map(inner.substring) ?? ""
        if values[key] == nil { values[key] = value }
      }
      return values
    }
  }

  private static func decode(_ value: String) -> String {
    value.replacingOccurrences(of: "&amp;", with: "&").replacingOccurrences(of: "&#38;", with: "&")
      .replacingOccurrences(of: "&quot;", with: "\"").replacingOccurrences(of: "&#39;", with: "'")
      .trimmingCharacters(in: .whitespacesAndNewlines)
  }

  // MARK: Address policy

  /// Loopback, private and link-local addresses. A public site cannot point
  /// Ready at a device on the user's network.
  static func local(_ host: String?) -> Bool {
    guard var host = host?.lowercased(), !host.isEmpty else { return true }
    if host.hasPrefix("[") { host = String(host.dropFirst().dropLast()) }
    if host == "localhost" || host.hasSuffix(".localhost") || host.hasSuffix(".local") || host.hasSuffix(".internal") {
      return true
    }
    var v4 = in_addr(), v6 = in6_addr()
    if inet_pton(AF_INET, host, &v4) == 1 {
      let a = UInt32(bigEndian: v4.s_addr)
      let ranges: [(UInt32, UInt32)] = [(0x0000_0000, 8), (0x0A00_0000, 8), (0x7F00_0000, 8), (0xA9FE_0000, 16),
                                         (0xAC10_0000, 12), (0xC0A8_0000, 16), (0x6440_0000, 10)]
      return ranges.contains { base, bits in a >> (32 - bits) == base >> (32 - bits) }
    }
    if inet_pton(AF_INET6, host, &v6) == 1 {
      let b = withUnsafeBytes(of: v6) { Array($0) }
      return b == [UInt8](repeating: 0, count: 15) + [1] || b.allSatisfy { $0 == 0 }
        || b[0] & 0xfe == 0xfc || (b[0] == 0xfe && b[1] & 0xc0 == 0x80)
    }
    return false
  }

  static func permitted(_ url: URL, site: URL) -> Bool {
    guard BrowserAddress.allowed(url) else { return false }
    if site.scheme?.lowercased() == "https" && url.scheme?.lowercased() != "https" { return false }
    return !local(url.host) || local(site.host)
  }

  // MARK: Network

  private final class Redirects: NSObject, URLSessionTaskDelegate {
    let site: URL
    var count = 0
    init(site: URL) { self.site = site }
    func urlSession(_ session: URLSession, task: URLSessionTask, willPerformHTTPRedirection response: HTTPURLResponse,
                    newRequest request: URLRequest, completionHandler: @escaping (URLRequest?) -> Void) {
      count += 1
      guard count <= 4, let url = request.url, permitted(url, site: site) else { completionHandler(nil); return }
      var next = request
      next.setValue(nil, forHTTPHeaderField: "Referer")
      next.setValue(nil, forHTTPHeaderField: "Cookie")
      completionHandler(next)
    }
  }

  static func session() -> URLSession {
    let options = URLSessionConfiguration.ephemeral
    options.urlCache = nil
    options.httpCookieStorage = nil
    options.httpShouldSetCookies = false
    options.urlCredentialStorage = nil
    options.timeoutIntervalForRequest = 6
    options.timeoutIntervalForResource = 10
    options.httpMaximumConnectionsPerHost = 2
    // Sites serve a reduced mobile document, with a single small favicon,
    // to unknown clients. Ask for the page the desktop browser receives.
    options.httpAdditionalHeaders = ["User-Agent": WebDesktopAgent.httpHeader]
    return URLSession(configuration: options)
  }

  /// `prefix` keeps the first `limit` bytes of a longer document, enough
  /// for the head of a large page. Pictures and manifests must fit whole.
  static func download(_ url: URL, site: URL, limit: Int, accept: String, prefix: Bool = false,
                               in session: URLSession) async -> (Data, URL)? {
    guard permitted(url, site: site) else { return nil }
    var request = URLRequest(url: url)
    request.setValue(accept, forHTTPHeaderField: "Accept")
    do {
      let (bytes, response) = try await session.bytes(for: request, delegate: Redirects(site: site))
      guard let response = response as? HTTPURLResponse, response.statusCode == 200,
            prefix || response.expectedContentLength <= limit,
            let final = response.url, permitted(final, site: site) else { return nil }
      var data = Data()
      data.reserveCapacity(Int(max(0, min(Int64(limit), response.expectedContentLength))))
      var chunk = [UInt8]()
      chunk.reserveCapacity(16 * 1024)
      for try await byte in bytes {
        chunk.append(byte)
        if chunk.count == 16 * 1024 {
          data.append(contentsOf: chunk); chunk.removeAll(keepingCapacity: true)
          guard !Task.isCancelled else { return nil }
          if data.count >= limit {
            guard prefix else { return nil }
            return (data.prefix(limit), final)
          }
        }
      }
      data.append(contentsOf: chunk)
      return data.count <= limit ? (data, final) : nil
    } catch { return nil }
  }

  /// Search the site's start page, then its origin. Stops at the first
  /// picture of at least 256 pixels, otherwise keeps the largest one found.
  static func fetch(_ site: URL) async -> WebAppIcon? {
    guard BrowserAddress.allowed(site), let origin = URL(string: "/", relativeTo: site)?.absoluteURL else { return nil }
    let session = session()
    defer { session.invalidateAndCancel() }
    var candidates = [Candidate]()
    var pages = [site]
    if origin != site { pages.append(origin) }
    for page in pages {
      guard !Task.isCancelled,
            let (data, final) = await download(page, site: site, limit: htmlLimit,
                                               accept: "text/html,application/xhtml+xml", prefix: true,
                                               in: session) else { continue }
      let html = String(decoding: data, as: UTF8.self)
      let found = links(html: html, base: final)
      candidates += found.icons
      if let manifestURL = found.manifest,
         let (body, location) = await download(manifestURL, site: site, limit: manifestLimit,
                                               accept: "application/manifest+json,application/json", in: session) {
        candidates += manifest(body, base: location)
      }
      if !candidates.isEmpty { break }
    }
    for (path, kind, size) in [("/apple-touch-icon.png", Candidate.Origin.implicitTouch, 180),
                               ("/favicon.ico", .favicon, nil as Int?)] {
      if let url = URL(string: path, relativeTo: origin)?.absoluteURL {
        candidates.append(Candidate(url: url, size: size, origin: kind))
      }
    }
    var best: WebAppIcon?
    for candidate in rank(candidates).prefix(downloads) {
      guard !Task.isCancelled else { return nil }
      guard let (data, _) = await download(candidate.url, site: site, limit: imageLimit,
                                           accept: "image/png,image/svg+xml,image/*;q=0.8", in: session),
            let icon = await Task.detached(priority: .utility, operation: { WebAppIcon.decode(data) }).value
      else { continue }
      if icon.pixels > best?.pixels ?? 0 { best = icon }
      if icon.pixels >= 256 { break }
    }
    return best
  }
}
