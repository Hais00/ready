// SPDX-License-Identifier: GPL-3.0-only
import Darwin
import Foundation
import ReadyHostedView

/// A session-scoped, in-process publisher. The layer path is an identity,
/// not an output file. The serial monitor queue does the layout work.
/// Closing waits only for an active native call, never for a game frame.
final class ResidentHUDAtlas: @unchecked Sendable {
  static func enabled(resident: Bool, choice: String?) -> Bool {
    resident && (choice == nil || choice == "atlas")
  }

  typealias Create = @convention(c) (UnsafePointer<CChar>) -> UnsafeMutableRawPointer?
  typealias Update = @convention(c) (UnsafeMutableRawPointer, UnsafePointer<ReadyHUDModel>, Int32, Int32, Double) -> Int32
  typealias Destroy = @convention(c) (UnsafeMutableRawPointer) -> Void
  private let module: UnsafeMutableRawPointer
  private let update: Update
  private let destroy: Destroy
  private let lock = NSLock()
  private var writer: UnsafeMutableRawPointer?
  private var failed = false
  private var panel: ResidentHUDPanel?
  private var hasScene = false

  init?(file: URL) {
    guard let path = Bundle.main.privateFrameworksURL?.appendingPathComponent("libReadyResidentDisplay.dylib"),
          let module = dlopen(path.path, RTLD_NOLOAD | RTLD_LAZY | RTLD_FIRST) else { return nil }
    guard let create = dlsym(module, "ready_resident_atlas_create_v1"),
          let submit = dlsym(module, "ready_resident_atlas_update_v2"),
          let end = dlsym(module, "ready_resident_atlas_end_v1"),
          let writer = file.path.withCString({ unsafeBitCast(create, to: Create.self)($0) }) else {
      dlclose(module)
      return nil
    }
    self.module = module
    self.writer = writer
    self.update = unsafeBitCast(submit, to: Update.self)
    self.destroy = unsafeBitCast(end, to: Destroy.self)
  }

  func close() {
    lock.lock()
    defer { lock.unlock() }
    if let writer { destroy(writer) }
    writer = nil
  }

  deinit {
    close()
    dlclose(module)
  }

  func publish(_ snapshot: PerformanceSnapshot, settings: PerformanceOverlaySettings, scale: Double) -> Bool {
    guard snapshot.streamInfo.transport == .display else { return true }
    // The observation's settings are immutable. Reconfiguration replaces
    // the whole writer. Keep the lock out of layout and graph preparation.
    lock.lock()
    let active = writer != nil, healthy = !failed
    lock.unlock()
    guard active else { return healthy }
    let ok = autoreleasepool {
      let layout = panel ?? ResidentHUDPanel(settings)
      panel = layout
      if !layout.hasContent(snapshot) {
        // The user can select only counters of an unplugged card.
        // Clear an old scene once, keeping the writer ready for recovery.
        guard hasScene else { return true }
        hasScene = false
        var empty = ReadyHUDModel()
        empty.size = UInt32(MemoryLayout<ReadyHUDModel>.size)
        lock.lock()
        defer { lock.unlock() }
        guard let writer else { return !failed }
        return update(writer, &empty, 0, 0, scale) == 0
      }
      hasScene = true
      return layout.withModel(snapshot, scale: scale) { model in
        lock.lock()
        defer { lock.unlock() }
        guard let writer else { return !failed }
        return update(writer, model, Int32(clamping: snapshot.streamInfo.outputWidth),
                      Int32(clamping: snapshot.streamInfo.outputHeight), scale) == 0
      }
    }
    guard ok else {
      lock.lock()
      defer { lock.unlock() }
      guard let writer else { return !failed }
      failed = true
      FileHandle.standardError.write(Data("READY_HUD_PRODUCER fallback=appkit\n".utf8))
      destroy(writer)
      self.writer = nil
      return false
    }
    return true
  }
}
