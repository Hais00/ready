// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import LauncherCore

/// Impostazioni › Registrazione. Read when a recording starts.
struct RecordingSettings: Codable, Equatable {
  enum Quality: String, Codable, CaseIterable {
    case automatic, high, veryHigh
    var title: String {
      switch self {
      case .automatic: loc("Automatica")
      case .high: loc("Alta")
      case .veryHigh: loc("Molto alta")
      }
    }
    fileprivate var factor: Double {
      switch self {
      case .automatic: 1
      case .high: 1.75
      case .veryHigh: 3
      }
    }
  }
  enum Codec: String, Codable, CaseIterable {
    case hevc, h264
    var title: String { self == .hevc ? "HEVC (H.265)" : loc("H.264 · più compatibile") }
  }

  /// Pictures per second at most. The display's refresh rate is the other limit.
  static let frameRates = [30, 60, 120]

  var quality = Quality.automatic
  var codec = Codec.hevc
  var frameRate = 120
  var sound = true
  /// Nil for Ready's folder in the user's Movies.
  var folder: String?

  init() {}
  init(from decoder: Decoder) throws {
    let values = try decoder.container(keyedBy: CodingKeys.self)
    quality = (try? values.decode(Quality.self, forKey: .quality)) ?? .automatic
    codec = (try? values.decode(Codec.self, forKey: .codec)) ?? .hevc
    frameRate = (try? values.decode(Int.self, forKey: .frameRate)).flatMap { Self.frameRates.contains($0) ? $0 : nil } ?? 120
    sound = (try? values.decode(Bool.self, forKey: .sound)) ?? true
    folder = (try? values.decodeIfPresent(String.self, forKey: .folder)).flatMap { $0.hasPrefix("/") ? $0 : nil }
  }

  static var defaultFolder: URL {
    (FileManager.default.urls(for: .moviesDirectory, in: .userDomainMask).first
      ?? FileManager.default.homeDirectoryForCurrentUser.appendingPathComponent("Movies", isDirectory: true))
      .appendingPathComponent("Ready", isDirectory: true)
  }
  var directory: URL { folder.map { URL(fileURLWithPath: $0, isDirectory: true) } ?? Self.defaultFolder }

  /// The average rate asked of the encoder. HEVC at 3840×2160 and 60 pictures per second gets
  /// about 40 Mbps; twice the pictures need less than twice the bits, because they differ less.
  func bitsPerSecond(width: Int, height: Int, frameRate: Double) -> Int {
    let pixels = Double(max(1, width) * max(1, height))
    let rate = pixels * 60 * 0.08 * pow(max(1, frameRate) / 60, 0.6) * quality.factor * (codec == .h264 ? 1.5 : 1)
    return Int(min(400e6, max(4e6, rate)))
  }

  /// The picture of a display of this size, even because colors have half the resolution, and
  /// smaller where the media engine ends: 4096 pixels for H.264, 8192 for HEVC.
  func fileSize(width: Int, height: Int) -> (width: Int, height: Int) {
    let limit = codec == .h264 ? 4096.0 : 8192.0
    let scale = min(1, limit / Double(max(width, height, 1)))
    return (max(2, Int((Double(width) * scale / 2).rounded()) * 2), max(2, Int((Double(height) * scale / 2).rounded()) * 2))
  }

  private static let key = "screenRecording.v1"
  static let changed = Notification.Name("app.ready.recording.settings")

  static func load(from defaults: UserDefaults = .standard) -> RecordingSettings {
    guard let data = defaults.data(forKey: key),
          let settings = try? JSONDecoder().decode(RecordingSettings.self, from: data) else { return .init() }
    return settings
  }
  func save(to defaults: UserDefaults = .standard) {
    guard let data = try? JSONEncoder().encode(self) else { return }
    defaults.set(data, forKey: Self.key)
    NotificationCenter.default.post(name: Self.changed, object: nil)
  }
}

/// Where a recording goes. A name is never reused.
enum RecordingFile {
  static let suffix = "mov"

  static func name(at date: Date, timeZone: TimeZone = .current) -> String {
    let formatter = DateFormatter()
    formatter.locale = Locale(identifier: "en_US_POSIX")
    formatter.timeZone = timeZone
    formatter.dateFormat = "yyyy-MM-dd"
    let day = formatter.string(from: date)
    formatter.dateFormat = "HH.mm"
    return loc("Ready %1$@ alle %2$@", day, formatter.string(from: date))
  }

  static func url(in folder: URL, at date: Date = Date(), timeZone: TimeZone = .current) -> URL {
    let base = name(at: date, timeZone: timeZone)
    var number = 1
    while true {
      let title = number == 1 ? base : "\(base) (\(number))"
      let url = folder.appendingPathComponent(title).appendingPathExtension(suffix)
      var status = stat()
      // lstat: a dangling link counts as taken as well.
      if lstat(url.path, &status) != 0 { return url }
      number += 1
    }
  }

  static func available(in folder: URL) -> Int64? {
    var status = statfs()
    guard statfs(folder.path, &status) == 0 else { return nil }
    return Int64(clamping: UInt64(status.f_bavail) * UInt64(status.f_bsize))
  }
  /// Recording stops while the Mac still has room for everything else.
  static let reserve: Int64 = 1 << 30
}
