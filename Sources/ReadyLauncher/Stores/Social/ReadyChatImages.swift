// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import ImageIO

/// Steam chat embeds and direct CDN links. Do not fetch arbitrary external
/// URLs when an incoming conversation is displayed.
struct ReadyChatImage {
  let url: URL
  let caption: String
  private static let tag = try! NSRegularExpression(
    pattern: #"(?is)\[img(?:\s+[^\]]*|=[^\]]+)?\](?:\[url(?:=[^\]]+)?\]https://[^\s\[]+\[/url\]|https://[^\s\[]+)?(?:\[/img\])?|https://[^\s\[\]<>\x22]+"#)
  private static let link = try! NSRegularExpression(pattern: #"(?i)https://[^\s\[\]<>\x22']+"#)

  static func allowed(_ url: URL) -> Bool {
    guard url.scheme?.lowercased() == "https", url.user == nil, url.password == nil, url.port == nil,
          url.absoluteString.utf8.count <= 4096, let host = url.host?.lowercased() else { return false }
    let cdn = ["steamusercontent.com","steamstatic.com","steamcontent.com","giphy.com",
               "tenor.com","discordapp.com","discordapp.net","imgur.com"]
    let suffix = url.pathExtension.lowercased()
    if host.hasSuffix(".steamusercontent.com") || host == "steamuserimages-a.akamaihd.net" {
      if url.path.hasPrefix("/ugc/") { return true }
    }
    return cdn.contains(where: { host.hasSuffix("." + $0) }) &&
      ["jpg","jpeg","png","gif","webp","avif"].contains(suffix)
  }

  static func parse(_ text: String) -> Self? {
    guard text.utf8.count <= 16384, text.localizedCaseInsensitiveContains("https://") else { return nil }
    for found in tag.matches(in:text,range:NSRange(text.startIndex...,in:text)) {
      guard let range = Range(found.range,in:text) else { continue }
      let raw = String(text[range])
      for candidate in link.matches(in:raw,range:NSRange(raw.startIndex...,in:raw)) {
        guard let part = Range(candidate.range,in:raw),
          let url = URL(string:String(raw[part]).replacingOccurrences(of:"&amp;",with:"&")),
          allowed(url) else { continue }
        return Self(url:url,caption:text.replacingCharacters(in:range,with:"").trimmingCharacters(in:.whitespacesAndNewlines))
      }
    }
    return nil
  }

  static let limit = 12 * 1024 * 1024
  static func thumbnail(_ data:Data) -> CGImage? {
    guard data.count <= limit, let source = CGImageSourceCreateWithData(data as CFData,nil),
      let info = CGImageSourceCopyPropertiesAtIndex(source,0,nil) as? [CFString:Any],
      let w = info[kCGImagePropertyPixelWidth] as? Int, let h = info[kCGImagePropertyPixelHeight] as? Int,
      (1...16384).contains(w), (1...16384).contains(h), w*h <= 50_000_000 else { return nil }
    return CGImageSourceCreateThumbnailAtIndex(source,0,[
      kCGImageSourceCreateThumbnailFromImageAlways:true, kCGImageSourceCreateThumbnailWithTransform:true,
      kCGImageSourceThumbnailMaxPixelSize:720, kCGImageSourceShouldCacheImmediately:true
    ] as CFDictionary)
  }
}

private final class ChatRedirects:NSObject, URLSessionTaskDelegate, @unchecked Sendable {
  func urlSession(_ session:URLSession, task:URLSessionTask,
                  willPerformHTTPRedirection response:HTTPURLResponse, newRequest request:URLRequest,
                  completionHandler:@escaping(URLRequest?)->Void) {
    guard let url = request.url, ReadyChatImage.allowed(url) else { completionHandler(nil); return }
    completionHandler(URLRequest(url:url))
  }
}

@MainActor final class ChatImageLoader {
  private let session:URLSession
  private var work = [URL:Task<Void,Never>]()
  private var waiting = [URL]()
  private var generation = UUID()
  private var failed = Set<URL>()
  private let cache = NSCache<NSURL,NSImage>()
  var onChange:(() -> Void)?

  init() {
    let c = URLSessionConfiguration.ephemeral
    c.urlCache = nil
    c.httpCookieStorage = nil
    c.urlCredentialStorage = nil
    c.timeoutIntervalForResource = 20
    session = URLSession(configuration:c, delegate:ChatRedirects(), delegateQueue:nil)
    cache.totalCostLimit = 32 * 1024 * 1024
  }

  deinit { session.invalidateAndCancel() }

  func reset() {
    generation = UUID()
    work.values.forEach { $0.cancel() }
    work.removeAll()
    waiting.removeAll()
    failed.removeAll()
    cache.removeAllObjects()
  }

  func cached(_ url:URL) -> NSImage? { cache.object(forKey:url as NSURL) }

  func request(_ url:URL) {
    guard ReadyChatImage.allowed(url), cached(url) == nil, !failed.contains(url), work[url] == nil,
          !waiting.contains(url) else { return }
    waiting.append(url)
    drain()
  }

  private func drain() {
    while work.count < 3, let url = waiting.popLast() {
      let epoch = generation
      work[url] = Task { [weak self,session] in
        let image = await Self.fetch(url,session)
        guard let self, self.generation == epoch, !Task.isCancelled else { return }
        self.work[url] = nil
        if let image {
          let result = NSImage(cgImage:image,size:NSSize(width:image.width,height:image.height))
          self.cache.setObject(result,forKey:url as NSURL,cost:image.bytesPerRow*image.height)
          self.onChange?()
        } else { self.failed.insert(url) }
        self.drain()
      }
    }
  }

  nonisolated private static func fetch(_ url:URL,_ session:URLSession) async -> CGImage? {
    do {
      let (bytes,response) = try await session.bytes(from:url)
      defer { bytes.task.cancel() }
      guard let http = response as? HTTPURLResponse, http.statusCode == 200,
            http.expectedContentLength <= ReadyChatImage.limit, http.mimeType?.hasPrefix("image/") == true else { return nil }
      var data = Data()
      for try await byte in bytes {
        guard data.count < ReadyChatImage.limit, !Task.isCancelled else { return nil }
        data.append(byte)
      }
      return ReadyChatImage.thumbnail(data)
    } catch { return nil }
  }
}
