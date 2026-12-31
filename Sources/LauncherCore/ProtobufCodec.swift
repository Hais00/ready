// SPDX-License-Identifier: GPL-3.0-only
import Foundation

// MARK: - Protobuf Binary Serialization Primitives

public struct ProtobufWriter {
  public private(set) var data: Data

  public init(capacity: Int = 4096) {
    self.data = Data()
    self.data.reserveCapacity(capacity)
  }

  @inline(__always)
  public mutating func writeVarint(_ value: UInt64) {
    var v = value
    while v >= 0x80 {
      data.append(UInt8(v & 0x7F) | 0x80)
      v >>= 7
    }
    data.append(UInt8(v))
  }

  @inline(__always)
  public mutating func writeTag(fieldNumber: Int, wireType: Int) {
    writeVarint(UInt64((fieldNumber << 3) | wireType))
  }

  @inline(__always)
  public mutating func writeUInt64(fieldNumber: Int, value: UInt64) {
    if value != 0 {
      writeTag(fieldNumber: fieldNumber, wireType: 0)
      writeVarint(value)
    }
  }

  @inline(__always)
  public mutating func writeInt64(fieldNumber: Int, value: Int64) {
    if value != 0 {
      writeTag(fieldNumber: fieldNumber, wireType: 0)
      writeVarint(UInt64(bitPattern: value))
    }
  }

  @inline(__always)
  public mutating func writeInt32(fieldNumber: Int, value: Int32) {
    if value != 0 {
      writeTag(fieldNumber: fieldNumber, wireType: 0)
      writeVarint(UInt64(bitPattern: Int64(value)))
    }
  }

  @inline(__always)
  public mutating func writeBool(fieldNumber: Int, value: Bool) {
    if value {
      writeTag(fieldNumber: fieldNumber, wireType: 0)
      data.append(1)
    }
  }

  @inline(__always)
  public mutating func writeDouble(fieldNumber: Int, value: Double) {
    if value != 0.0 {
      writeTag(fieldNumber: fieldNumber, wireType: 1)
      var bits = value.bitPattern.littleEndian
      withUnsafeBytes(of: &bits) { data.append(contentsOf: $0) }
    }
  }

  @inline(__always)
  public mutating func writeString(fieldNumber: Int, value: String) {
    guard !value.isEmpty else { return }
    writeTag(fieldNumber: fieldNumber, wireType: 2)
    let utf8 = value.utf8
    writeVarint(UInt64(utf8.count))
    data.append(contentsOf: utf8)
  }

  @inline(__always)
  public mutating func writeBytes(fieldNumber: Int, bytes: Data) {
    guard !bytes.isEmpty else { return }
    writeTag(fieldNumber: fieldNumber, wireType: 2)
    writeVarint(UInt64(bytes.count))
    data.append(bytes)
  }

  @inline(__always)
  public mutating func writeSubMessage(fieldNumber: Int, _ builder: (inout ProtobufWriter) -> Void) {
    var sub = ProtobufWriter(capacity: 256)
    builder(&sub)
    if !sub.data.isEmpty {
      writeTag(fieldNumber: fieldNumber, wireType: 2)
      writeVarint(UInt64(sub.data.count))
      data.append(sub.data)
    }
  }
}

public struct ProtobufReader {
  private let bytes: [UInt8]
  public private(set) var offset: Int = 0

  public init(data: Data) {
    self.bytes = Array(data)
  }

  public init(bytes: [UInt8]) {
    self.bytes = bytes
  }

  public var hasBytes: Bool { offset < bytes.count }

  public mutating func readVarint() -> UInt64 {
    var result: UInt64 = 0
    var shift: UInt64 = 0
    while offset < bytes.count {
      let b = bytes[offset]
      offset += 1
      result |= UInt64(b & 0x7F) << shift
      if (b & 0x80) == 0 { break }
      shift += 7
    }
    return result
  }

  public mutating func readTag() -> (fieldNumber: Int, wireType: Int)? {
    guard hasBytes else { return nil }
    let tag = readVarint()
    return (Int(tag >> 3), Int(tag & 0x07))
  }

  public mutating func readDouble() -> Double {
    guard offset + 8 <= bytes.count else { return 0.0 }
    let val = bytes[offset..<offset+8].withUnsafeBytes { $0.loadUnaligned(as: UInt64.self) }
    offset += 8
    return Double(bitPattern: UInt64(littleEndian: val))
  }

  public mutating func readFloat() -> Float {
    guard offset + 4 <= bytes.count else { return 0.0 }
    let val = bytes[offset..<offset+4].withUnsafeBytes { $0.loadUnaligned(as: UInt32.self) }
    offset += 4
    return Float(bitPattern: UInt32(littleEndian: val))
  }

  public mutating func readLengthDelimited() -> [UInt8] {
    let len = Int(readVarint())
    guard offset + len <= bytes.count else {
      let remaining = Array(bytes[offset...])
      offset = bytes.count
      return remaining
    }
    let slice = Array(bytes[offset..<offset+len])
    offset += len
    return slice
  }

  public mutating func readString() -> String {
    let bytes = readLengthDelimited()
    return String(decoding: bytes, as: UTF8.self)
  }

  public mutating func skip(wireType: Int) {
    switch wireType {
    case 0: _ = readVarint()
    case 1: offset = min(bytes.count, offset + 8)
    case 2:
      let len = Int(readVarint())
      offset = min(bytes.count, offset + len)
    case 5: offset = min(bytes.count, offset + 4)
    default: break
    }
  }
}

// MARK: - Library Protobuf Binary Codec

public enum LibraryProtobufCodec {
  public static func encodeJSONValue(_ value: JSONValue, to writer: inout ProtobufWriter) {
    switch value {
    case .null:
      writer.writeBool(fieldNumber: 1, value: true)
    case .number(let n):
      writer.writeDouble(fieldNumber: 2, value: n)
    case .string(let s):
      writer.writeString(fieldNumber: 3, value: s)
    case .bool(let b):
      writer.writeBool(fieldNumber: 4, value: b)
    case .integer(let i):
      writer.writeInt64(fieldNumber: 5, value: i)
    case .unsigned(let u):
      writer.writeUInt64(fieldNumber: 6, value: u)
    case .object(let obj):
      writer.writeSubMessage(fieldNumber: 7) { w in
        for (k, v) in obj {
          w.writeSubMessage(fieldNumber: 1) { mapWriter in
            mapWriter.writeString(fieldNumber: 1, value: k)
            mapWriter.writeSubMessage(fieldNumber: 2) { valWriter in
              encodeJSONValue(v, to: &valWriter)
            }
          }
        }
      }
    case .array(let arr):
      writer.writeSubMessage(fieldNumber: 8) { w in
        for item in arr {
          w.writeSubMessage(fieldNumber: 1) { elemWriter in
            encodeJSONValue(item, to: &elemWriter)
          }
        }
      }
    }
  }

  public static func decodeJSONValue(from reader: inout ProtobufReader) -> JSONValue {
    var result: JSONValue = .null
    while let (f, w) = reader.readTag() {
      switch (f, w) {
      case (1, 0):
        _ = reader.readVarint()
        result = .null
      case (2, 1):
        result = .number(reader.readDouble())
      case (3, 2):
        result = .string(reader.readString())
      case (4, 0):
        result = .bool(reader.readVarint() != 0)
      case (5, 0):
        result = .integer(Int64(bitPattern: reader.readVarint()))
      case (6, 0):
        result = .unsigned(reader.readVarint())
      case (7, 2):
        var subReader = ProtobufReader(bytes: reader.readLengthDelimited())
        var dict = [String: JSONValue]()
        while let (sf, sw) = subReader.readTag() {
          if sf == 1 && sw == 2 {
            var entryReader = ProtobufReader(bytes: subReader.readLengthDelimited())
            var key = ""
            var val: JSONValue = .null
            while let (ef, ew) = entryReader.readTag() {
              if ef == 1 && ew == 2 { key = entryReader.readString() }
              else if ef == 2 && ew == 2 {
                var valReader = ProtobufReader(bytes: entryReader.readLengthDelimited())
                val = decodeJSONValue(from: &valReader)
              } else { entryReader.skip(wireType: ew) }
            }
            if !key.isEmpty { dict[key] = val }
          } else { subReader.skip(wireType: sw) }
        }
        result = .object(dict)
      case (8, 2):
        var subReader = ProtobufReader(bytes: reader.readLengthDelimited())
        var list = [JSONValue]()
        while let (sf, sw) = subReader.readTag() {
          if sf == 1 && sw == 2 {
            var elemReader = ProtobufReader(bytes: subReader.readLengthDelimited())
            list.append(decodeJSONValue(from: &elemReader))
          } else { subReader.skip(wireType: sw) }
        }
        result = .array(list)
      default:
        reader.skip(wireType: w)
      }
    }
    return result
  }

  /// One executable's launch parameters in a game's preferences (field 5):
  /// 1 path, 2 each argument, 3 each variable (1 name, 2 value), 4 DLL overrides.
  static func encodeLaunchParameters(_ executable: String, _ p: LaunchParameters, to w: inout ProtobufWriter) {
    w.writeString(fieldNumber: 1, value: executable)
    for argument in p.arguments { w.writeString(fieldNumber: 2, value: argument) }
    for name in p.environment.keys.sorted() {
      w.writeSubMessage(fieldNumber: 3) { ew in
        ew.writeString(fieldNumber: 1, value: name)
        ew.writeString(fieldNumber: 2, value: p.environment[name]!)
      }
    }
    if !p.dllOverrides.isEmpty { w.writeString(fieldNumber: 4, value: p.dllOverrides) }
  }

  static func decodeLaunchParameters(from r: inout ProtobufReader) -> (String, LaunchParameters) {
    var executable = "", parameters = LaunchParameters()
    while let (f, w) = r.readTag() {
      switch (f, w) {
      case (1, 2): executable = r.readString()
      case (2, 2): parameters.arguments.append(r.readString())
      case (3, 2):
        var er = ProtobufReader(bytes: r.readLengthDelimited())
        var name = "", value = ""
        while let (ef, ew) = er.readTag() {
          if ef == 1 && ew == 2 { name = er.readString() }
          else if ef == 2 && ew == 2 { value = er.readString() }
          else { er.skip(wireType: ew) }
        }
        if !name.isEmpty { parameters.environment[name] = value }
      case (4, 2): parameters.dllOverrides = r.readString()
      default: r.skip(wireType: w)
      }
    }
    return (executable, parameters)
  }

  public static func encodeGameVariant(_ v: GameVariant, to w: inout ProtobufWriter) {
    w.writeString(fieldNumber: 1, value: v.id)
    w.writeString(fieldNumber: 2, value: v.platform.rawValue)
    w.writeString(fieldNumber: 3, value: v.architecture.rawValue)
    if let exec = v.executable { w.writeString(fieldNumber: 4, value: exec) }
    if let wd = v.workingDirectory { w.writeString(fieldNumber: 5, value: wd) }
    if let root = v.installationRoot { w.writeString(fieldNumber: 6, value: root) }
    for arg in v.arguments { w.writeString(fieldNumber: 7, value: arg) }
    w.writeBool(fieldNumber: 8, value: v.installed)
    w.writeString(fieldNumber: 9, value: v.verification)
    if let antiCheat = v.antiCheat {
      w.writeSubMessage(fieldNumber: 10) { scan in
        for provider in antiCheat.providers { scan.writeString(fieldNumber: 1, value: provider.rawValue) }
        scan.writeBool(fieldNumber: 2, value: antiCheat.scanComplete)
        scan.writeBool(fieldNumber: 3, value: antiCheat.protectedBootstrap)
        if let launcher = antiCheat.linuxX64Launcher { scan.writeString(fieldNumber: 4, value: launcher) }
        if let digest = antiCheat.linuxX64LauncherSHA256 { scan.writeString(fieldNumber: 5, value: digest) }
      }
    }
  }

  public static func decodeGameVariant(from r: inout ProtobufReader) -> GameVariant {
    var id = "", platform = GamePlatform.windows, arch = BinaryArchitecture.unknown
    var exec: String?, wd: String?, root: String?, args = [String](), installed = false, ver = ""
    var antiCheat: InstallationAntiCheat?
    while let (f, w) = r.readTag() {
      switch (f, w) {
      case (1, 2): id = r.readString()
      case (2, 2): platform = GamePlatform(rawValue: r.readString()) ?? .windows
      case (3, 2): arch = BinaryArchitecture(rawValue: r.readString()) ?? .unknown
      case (4, 2): exec = r.readString()
      case (5, 2): wd = r.readString()
      case (6, 2): root = r.readString()
      case (7, 2): args.append(r.readString())
      case (8, 0): installed = r.readVarint() != 0
      case (9, 2): ver = r.readString()
      case (10, 2):
        var scan = ProtobufReader(bytes: r.readLengthDelimited())
        var providers = [InstallationAntiCheat.Provider]()
        var complete = false, bootstrap = false
        var launcher: String?, digest: String?
        while let (sf, sw) = scan.readTag() {
          switch (sf, sw) {
          case (1, 2):
            if let provider = InstallationAntiCheat.Provider(rawValue: scan.readString()) { providers.append(provider) }
          case (2, 0): complete = scan.readVarint() != 0
          case (3, 0): bootstrap = scan.readVarint() != 0
          case (4, 2): launcher = scan.readString()
          case (5, 2): digest = scan.readString()
          default: scan.skip(wireType: sw)
          }
        }
        antiCheat = InstallationAntiCheat(providers: providers, scanComplete: complete,
          protectedBootstrap: bootstrap, linuxX64Launcher: launcher, linuxX64LauncherSHA256: digest)
      default: r.skip(wireType: w)
      }
    }
    return GameVariant(id: id, platform: platform, architecture: arch, executable: exec, workingDirectory: wd, installationRoot: root, arguments: args, installed: installed, verification: ver, antiCheat: antiCheat)
  }

  public static func encodeGame(_ g: Game, to w: inout ProtobufWriter) {
    w.writeString(fieldNumber: 1, value: g.id)
    w.writeString(fieldNumber: 2, value: g.store.rawValue)
    w.writeString(fieldNumber: 3, value: g.storeID)
    w.writeString(fieldNumber: 4, value: g.title)
    if let art = g.artworkURL { w.writeString(fieldNumber: 5, value: art) }
    for v in g.variants {
      w.writeSubMessage(fieldNumber: 6) { vw in encodeGameVariant(v, to: &vw) }
    }
    if let sel = g.selectedVariant { w.writeString(fieldNumber: 7, value: sel) }
    w.writeString(fieldNumber: 8, value: g.engine.rawValue)
    if let mode = g.controllerInputMode { w.writeString(fieldNumber: 9, value: mode.rawValue) }
    if let lp = g.lastPlayed { w.writeDouble(fieldNumber: 10, value: lp.timeIntervalSince1970) }
    for rule in g.saveRules {
      w.writeSubMessage(fieldNumber: 11) { rw in rw.writeString(fieldNumber: 1, value: rule.relativePath) }
    }
    if let meta = g.metadata {
      w.writeSubMessage(fieldNumber: 12) { mw in
        for (k, v) in meta {
          mw.writeSubMessage(fieldNumber: 1) { ew in
            ew.writeString(fieldNumber: 1, value: k)
            ew.writeSubMessage(fieldNumber: 2) { valWriter in encodeJSONValue(v, to: &valWriter) }
          }
        }
      }
    }
    if let pids = g.profileIDs {
      for pid in pids { w.writeString(fieldNumber: 13, value: pid.uuidString) }
    }
  }

  public static func decodeGame(from r: inout ProtobufReader) -> Game {
    var id = "", store = Store.steam, storeID = "", title = ""
    var artworkURL: String?, variants = [GameVariant](), selectedVariant: String?
    var engine = GraphicsEngine.automatic, controllerInputMode: ControllerInputMode?
    var lastPlayed: Date?, saveRules = [SaveRule](), metadata: [String: JSONValue]?, profileIDs: [UUID]?

    while let (f, w) = r.readTag() {
      switch (f, w) {
      case (1, 2): id = r.readString()
      case (2, 2): store = Store(rawValue: r.readString()) ?? .steam
      case (3, 2): storeID = r.readString()
      case (4, 2): title = r.readString()
      case (5, 2): artworkURL = r.readString()
      case (6, 2):
        var sub = ProtobufReader(bytes: r.readLengthDelimited())
        variants.append(decodeGameVariant(from: &sub))
      case (7, 2): selectedVariant = r.readString()
      case (8, 2): engine = GraphicsEngine(rawValue: r.readString()) ?? .automatic
      case (9, 2): controllerInputMode = ControllerInputMode(rawValue: r.readString())
      case (10, 1): lastPlayed = Date(timeIntervalSince1970: r.readDouble())
      case (11, 2):
        var sub = ProtobufReader(bytes: r.readLengthDelimited())
        while let (sf, sw) = sub.readTag() {
          if sf == 1 && sw == 2 { saveRules.append(SaveRule(sub.readString())) }
          else { sub.skip(wireType: sw) }
        }
      case (12, 2):
        var sub = ProtobufReader(bytes: r.readLengthDelimited())
        var meta = [String: JSONValue]()
        while let (sf, sw) = sub.readTag() {
          if sf == 1 && sw == 2 {
            var entry = ProtobufReader(bytes: sub.readLengthDelimited())
            var k = "", v: JSONValue = .null
            while let (ef, ew) = entry.readTag() {
              if ef == 1 && ew == 2 { k = entry.readString() }
              else if ef == 2 && ew == 2 {
                var vr = ProtobufReader(bytes: entry.readLengthDelimited())
                v = decodeJSONValue(from: &vr)
              } else { entry.skip(wireType: ew) }
            }
            if !k.isEmpty { meta[k] = v }
          } else { sub.skip(wireType: sw) }
        }
        metadata = meta
      case (13, 2):
        if let uid = UUID(uuidString: r.readString()) {
          profileIDs = (profileIDs ?? []) + [uid]
        }
      default: r.skip(wireType: w)
      }
    }

    var game = Game(id: id, store: store, storeID: storeID, title: title, artworkURL: artworkURL, variants: variants, selectedVariant: selectedVariant, engine: engine, lastPlayed: lastPlayed, saveRules: saveRules)
    game.controllerInputMode = controllerInputMode
    game.metadata = metadata
    game.profileIDs = profileIDs
    return game
  }

  public static func encodeState(_ s: LibraryState) -> Data {
    var w = ProtobufWriter(capacity: 2 * 1024 * 1024)
    w.writeInt32(fieldNumber: 1, value: Int32(s.schema))
    for p in s.profiles {
      w.writeSubMessage(fieldNumber: 2) { pw in
        pw.writeString(fieldNumber: 1, value: p.id.uuidString)
        pw.writeString(fieldNumber: 2, value: p.name)
        pw.writeDouble(fieldNumber: 3, value: p.createdAt.timeIntervalSince1970)
      }
    }
    w.writeString(fieldNumber: 3, value: s.activeProfile.uuidString)
    for g in s.games {
      w.writeSubMessage(fieldNumber: 4) { gw in encodeGame(g, to: &gw) }
    }
    if let prefs = s.gamePreferences {
      w.writeSubMessage(fieldNumber: 5) { pw in
        for (k, pref) in prefs {
          pw.writeSubMessage(fieldNumber: 1) { ew in
            ew.writeString(fieldNumber: 1, value: k)
            ew.writeSubMessage(fieldNumber: 2) { gw in
              gw.writeString(fieldNumber: 1, value: pref.engine.rawValue)
              if let sel = pref.selectedVariant { gw.writeString(fieldNumber: 2, value: sel) }
              if let vars = pref.variants {
                for v in vars { gw.writeSubMessage(fieldNumber: 3) { vw in encodeGameVariant(v, to: &vw) } }
              }
              if let mode = pref.controllerInputMode { gw.writeString(fieldNumber: 4, value: mode.rawValue) }
              for (executable, parameters) in (pref.launchParameters ?? [:]).sorted(by: { $0.key < $1.key }) {
                gw.writeSubMessage(fieldNumber: 5) { lw in encodeLaunchParameters(executable, parameters, to: &lw) }
              }
            }
          }
        }
      }
    }
    if let pause = s.pauseDownloadsDuringGame { w.writeBool(fieldNumber: 6, value: pause) }
    if let hud = s.metricsHUDEnabled { w.writeBool(fieldNumber: 7, value: hud) }
    if let rec = s.metricsRecordingEnabled { w.writeBool(fieldNumber: 8, value: rec) }
    return w.data
  }

  public static func decodeState(from data: Data) -> LibraryState {
    var r = ProtobufReader(data: data)
    var schema = 1, profiles = [Profile](), activeProfile = UUID()
    var games = [Game](), gamePreferences: [String: GamePreferences]?
    var pauseDownloads: Bool?, hudEnabled: Bool?, recordingEnabled: Bool?

    while let (f, w) = r.readTag() {
      switch (f, w) {
      case (1, 0): schema = Int(r.readVarint())
      case (2, 2):
        var sub = ProtobufReader(bytes: r.readLengthDelimited())
        var pid = UUID(), name = "", date = Date()
        while let (pf, pw) = sub.readTag() {
          if pf == 1 && pw == 2 { pid = UUID(uuidString: sub.readString()) ?? pid }
          else if pf == 2 && pw == 2 { name = sub.readString() }
          else if pf == 3 && pw == 1 { date = Date(timeIntervalSince1970: sub.readDouble()) }
          else { sub.skip(wireType: pw) }
        }
        profiles.append(Profile(id: pid, name: name, createdAt: date))
      case (3, 2):
        activeProfile = UUID(uuidString: r.readString()) ?? activeProfile
      case (4, 2):
        var sub = ProtobufReader(bytes: r.readLengthDelimited())
        games.append(decodeGame(from: &sub))
      case (5, 2):
        var sub = ProtobufReader(bytes: r.readLengthDelimited())
        var prefs = [String: GamePreferences]()
        while let (sf, sw) = sub.readTag() {
          if sf == 1 && sw == 2 {
            var entry = ProtobufReader(bytes: sub.readLengthDelimited())
            var k = ""
            var engine = GraphicsEngine.automatic, sel: String?, vars: [GameVariant]?, mode: ControllerInputMode?
            var launch: [String: LaunchParameters]?
            while let (ef, ew) = entry.readTag() {
              if ef == 1 && ew == 2 { k = entry.readString() }
              else if ef == 2 && ew == 2 {
                var gw = ProtobufReader(bytes: entry.readLengthDelimited())
                while let (gf, gwWire) = gw.readTag() {
                  if gf == 1 && gwWire == 2 { engine = GraphicsEngine(rawValue: gw.readString()) ?? .automatic }
                  else if gf == 2 && gwWire == 2 { sel = gw.readString() }
                  else if gf == 3 && gwWire == 2 {
                    var varReader = ProtobufReader(bytes: gw.readLengthDelimited())
                    vars = (vars ?? []) + [decodeGameVariant(from: &varReader)]
                  } else if gf == 4 && gwWire == 2 { mode = ControllerInputMode(rawValue: gw.readString()) }
                  else if gf == 5 && gwWire == 2 {
                    var lr = ProtobufReader(bytes: gw.readLengthDelimited())
                    let (executable, parameters) = decodeLaunchParameters(from: &lr)
                    if !executable.isEmpty { launch = (launch ?? [:]).merging([executable: parameters]) { _, new in new } }
                  }
                  else { gw.skip(wireType: gwWire) }
                }
              } else { entry.skip(wireType: ew) }
            }
            if !k.isEmpty { prefs[k] = GamePreferences(engine: engine, selectedVariant: sel, variants: vars, controllerInputMode: mode, launchParameters: launch) }
          } else { sub.skip(wireType: sw) }
        }
        gamePreferences = prefs
      case (6, 0): pauseDownloads = r.readVarint() != 0
      case (7, 0): hudEnabled = r.readVarint() != 0
      case (8, 0): recordingEnabled = r.readVarint() != 0
      default: r.skip(wireType: w)
      }
    }

    var state = LibraryState(profiles: profiles, activeProfile: activeProfile, games: games)
    state.schema = schema
    state.gamePreferences = gamePreferences
    state.pauseDownloadsDuringGame = pauseDownloads
    state.metricsHUDEnabled = hudEnabled
    state.metricsRecordingEnabled = recordingEnabled
    return state
  }
}
