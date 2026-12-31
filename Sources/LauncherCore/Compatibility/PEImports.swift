// SPDX-License-Identifier: GPL-3.0-only
import Foundation

/// Static imports show possible APIs; they do not prove the API selected at runtime.
public enum PEImports {
  public static func graphicsAPIs(at file: URL) throws -> [String] {
    graphicsAPIs(in: try Data(contentsOf: file, options: .mappedIfSafe))
  }
  public static func graphicsAPIs(in data: Data) -> [String] {
    guard let image = Image(data), image.directorySize >= 16 else { return [] }
    let magic = image.magic
    let u32 = image.u32
    func offset(_ rva: Int) -> Int? { image.offset(rva) }
    func name(at start: Int) -> String? {
      var bytes = [UInt8]()
      for j in 0..<256 where start + j < data.count {
        let byte = data[start + j]
        if byte == 0 { return String(decoding: bytes, as: UTF8.self) }
        bytes.append(byte)
      }
      return nil
    }
    func importsD3D12ThroughStreamline(_ descriptor: Int) -> Bool {
      guard let lookupRVA = u32(descriptor), let fallbackRVA = u32(descriptor + 16),
        lookupRVA > 0 || fallbackRVA > 0,
        let lookup = offset(lookupRVA == 0 ? fallbackRVA : lookupRVA)
      else { return false }
      let isPE64 = magic == 0x20b
      let width = isPE64 ? 8 : 4
      for i in 0..<512 {
        let thunk = lookup + i * width
        guard let rva = u32(thunk), let high = isPE64 ? u32(thunk + 4) : 0 else { break }
        if rva == 0 && high == 0 { break }
        // Ordinal imports have no name RVA. The two bytes before a name are its hint.
        if high != 0 || (!isPE64 && rva >= 0x80000000) { continue }
        if let symbol = offset(rva), name(at: symbol + 2) == "D3D12CreateDevice" { return true }
      }
      return false
    }
    var apis = Set<String>()
    func add(_ dll: Int, imports descriptor: Int?) {
      switch name(at: dll)?.lowercased() {
      case "d3d8.dll": apis.insert("d3d8")
      case "d3d9.dll": apis.insert("d3d9")
      case "d3d10.dll", "d3d10_1.dll": apis.insert("d3d10")
      case "d3d11.dll": apis.insert("d3d11")
      case "d3d12.dll": apis.insert("d3d12")
      case "vulkan-1.dll": apis.insert("vulkan")
      // Some builds import the graphics entry point from NVIDIA Streamline.
      case "sl.interposer.dll" where descriptor.map(importsD3D12ThroughStreamline) == true:
        apis.insert("d3d12")
      default: break
      }
    }
    if let table = u32(image.directories + 8), table > 0, let imports = offset(table) {
      for i in 0..<512 {
        let descriptor = imports + i * 20
        guard let nameRVA = u32(descriptor + 12), nameRVA > 0, let dll = offset(nameRVA) else { break }
        add(dll, imports: descriptor)
      }
    }
    // Loaded at the first call: engines with several renderers link them this way. Descriptors that hold
    // addresses instead of RVAs (attribute 0) are from compilers older than Direct3D 10.
    if image.directorySize >= 112, let table = u32(image.directories + 104), table > 0, let delayed = offset(table) {
      for i in 0..<512 {
        let descriptor = delayed + i * 32
        guard let kind = u32(descriptor), kind & 1 == 1, let nameRVA = u32(descriptor + 4), nameRVA > 0,
              let dll = offset(nameRVA) else { break }
        add(dll, imports: nil)
      }
    }
    return apis.sorted()
  }
  private struct Image {
    func u16(_ i: Int) -> Int? {
      guard i >= 0, i + 2 <= data.count else { return nil }
      return Int(data[i]) | Int(data[i + 1]) << 8
    }
    func u32(_ i: Int) -> Int? {
      guard i >= 0, i + 4 <= data.count else { return nil }
      var result = 0
      for j in 0..<4 { result |= Int(data[i + j]) << (j * 8) }
      return result
    }
    var count = 0, sections = 0, magic = 0, directories = 0, directorySize = 0
    let data: Data

    init?(_ data: Data) {
      self.data = data
      guard data.count >= 64, data[0] == 0x4d, data[1] == 0x5a, let pe = u32(0x3c), u32(pe) == 0x4550,
            let n = u16(pe + 6), n <= 96, let size = u16(pe + 20), let kind = u16(pe + 24)
      else { return nil }
      let start = kind == 0x20b ? 112 : kind == 0x10b ? 96 : 0
      guard start > 0, size >= start, pe + 24 + size + 40 * n <= data.count else { return nil }
      count = n
      magic = kind
      sections = pe + 24 + size
      directories = pe + 24 + start
      directorySize = size - start
    }

    func offset(_ rva: Int, bytes: Int = 1) -> Int? {
      for s in 0..<count {
        let h = sections + s * 40
        guard let va = u32(h + 12), let size = u32(h + 16), let raw = u32(h + 20) else { return nil }
        if rva >= va, rva - va + bytes <= size, raw + rva - va + bytes <= data.count {
          return raw + rva - va
        }
      }
      return nil
    }

    // Packaged Unreal bootstrappers store the relative target in RT_RCDATA 201.
    // Accept only an unambiguous, terminated UTF-16 string within the resource tree.
    func bootstrapTarget() -> String? {
      guard directorySize >= 24, let rva = u32(directories + 16), rva > 0,
            let length = u32(directories + 20), length >= 16,
            let base = offset(rva, bytes: length) else { return nil }
      let branch = 0x80000000
      var cursor = 0
      for id in [10, 201, -1] {
        guard cursor + 16 <= length, let named = u16(base + cursor + 12),
              let ids = u16(base + cursor + 14), cursor + 16 + (named + ids) * 8 <= length,
              id != -1 || (named == 0 && ids == 1) else { return nil }
        var result: Int?
        for i in named..<(named + ids) {
          let item = base + cursor + 16 + i * 8
          guard id == -1 || u32(item) == id else { continue }
          guard result == nil, let value = u32(item + 4), (value < branch) == (id == -1) else { return nil }
          result = value & (branch - 1)
        }
        guard let next = result else { return nil }
        cursor = next
      }
      guard cursor + 16 <= length, let address = u32(base + cursor), address >= rva,
            let size = u32(base + cursor + 4), (4...65536).contains(size), size.isMultiple(of: 2),
            address - rva + size <= length, let start = offset(address, bytes: size),
            u16(start + size - 2) == 0 else { return nil }
      return String(data: data[start..<(start + size - 2)], encoding: .utf16LittleEndian)
    }
  }

  /// The original Steam or local entry stays in the launch plan. Only the image
  /// allowed to present through the Wine bridge changes.
  public static func presentationImage(for variant: GameVariant, entry: URL) -> URL {
    guard variant.platform == .windows, let root = try? variant.installationDirectory(),
          root.path == entry.deletingLastPathComponent().path,
          let size = try? entry.resourceValues(forKeys: [.fileSizeKey]).fileSize, size <= 8 << 20,
          let bytes = try? Data(contentsOf: entry, options: .mappedIfSafe),
          let relative = Image(bytes)?.bootstrapTarget(),
          !relative.contains(":"), !relative.contains("/"), !relative.utf8.contains(0) else { return entry }
    let parts = relative.components(separatedBy: "\\")
    guard parts.count >= 4, parts.allSatisfy({ !$0.isEmpty && $0 != "." && $0 != ".." }),
          parts[parts.count - 3].lowercased() == "binaries",
          ["win32", "win64"].contains(parts[parts.count - 2].lowercased()),
          parts.last?.lowercased().hasSuffix(".exe") == true else { return entry }
    let target = root.appendingPathComponent(parts.joined(separator: "/"))
    guard target.resolvingSymlinksInPath().path == target.path,
          (try? target.resourceValues(forKeys: [.isRegularFileKey]).isRegularFile) == true
    else { return entry }
    return target
  }

  public static func annotate(_ game: inout Game, variant: GameVariant) {
    guard variant.platform == .windows, let executable = variant.executable,
      let apis = try? graphicsAPIs(at: URL(fileURLWithPath: executable)), !apis.isEmpty
    else { return }
    if game.metadata == nil { game.metadata = [:] }
    game.metadata?["possibleGraphicsAPIs"] = .array(apis.map { .string($0) })
    if apis.count == 1 { game.metadata?["graphicsAPI"] = .string(apis[0]) }
  }
}
