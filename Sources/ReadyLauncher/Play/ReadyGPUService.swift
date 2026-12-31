// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import LauncherCore
import os

/// The one process that holds the external card and its monitor for as long as the library is there
/// (Engine/Backend/SharedLKL). The library and the games are its clients, at the same time.
/// Ready holds the writing end of its input: when Ready ends in any way, the service frees the card.
@MainActor final class ReadyGPUService {
  /// Darwin Wine prepares its environment off the main thread.
  private nonisolated static let active = OSAllocatedUnfairLock<(card: UInt64, socket: String)?>(initialState: nil)

  nonisolated static func socket(for card: UInt64) -> String? {
    active.withLock { $0?.card == card ? $0?.socket : nil }
  }

  private let folder: URL
  private let process = Process()
  private let life = Pipe()
  private let report = Pipe()
  private var line = Data()
  private var ended: (() -> Void)?
  private var stopping = false
  var socket: String { folder.appendingPathComponent("gpu.sock").path }
  /// The service went away by itself. The card is free, or quarantined by the driver.
  var onLoss: (() -> Void)?

  init(card: UInt64, environment: [String: String]) throws {
    // sockaddr_un holds 104 bytes: the user's temporary directory can be too long for it.
    var pattern = Array("/private/tmp/ready-gpu.XXXXXX".utf8CString)
    guard let made = pattern.withUnsafeMutableBufferPointer({ mkdtemp($0.baseAddress!).map { String(cString: $0) } }) else {
      throw LauncherError.failed(loc("Impossibile creare la cartella privata della GPU."))
    }
    folder = URL(fileURLWithPath: made, isDirectory: true)
    process.executableURL = Bundle.main.executableURL
    process.arguments = ["--gpu-service", socket]
    var values = ReadyWineProcess.inherited
    for (key, value) in environment where key.hasPrefix("READY_DISPLAY_") { values[key] = value }
    for key in ["READY_IN_PROCESS_WINDOWS_REEXEC_PID", "READY_SHARED_OWNER", "READY_SHARED_GPU", "READY_SEPARATE_WINE"] {
      values.removeValue(forKey: key)
    }
    values["READY_LINUX_GPU_VENDOR"] = environment["READY_LINUX_GPU_VENDOR"] == "amd" ? "amd" : "nvidia"
    values["READY_LINUX_GPU_PCI_ID"] = String(card)
    let sensors = (environment["READY_HUD_GPU_SENSORS"] ?? values["READY_HUD_GPU_SENSORS"]) != "0"
    let telemetry = sensors ? TelemetryFile(path: folder.appendingPathComponent("gpu.bin").path) : nil
    if sensors && telemetry == nil { log("telemetry unavailable") }
    telemetry?.setTuning(GPUTuningStore.load().libraryRequest)
    values[GameTelemetrySession.environmentKey] = telemetry?.path
    process.environment = values
    process.standardInput = life
    process.standardOutput = report
    process.terminationHandler = { [weak self] task in
      let status = task.terminationStatus
      DispatchQueue.main.async { MainActor.assumeIsolated { self?.didEnd(status) } }
    }
    report.fileHandleForReading.readabilityHandler = { [weak self] file in
      let data = file.availableData
      if data.isEmpty { file.readabilityHandler = nil; return }
      DispatchQueue.main.async { MainActor.assumeIsolated { self?.read(data) } }
    }
    do { try process.run() } catch {
      try? FileManager.default.removeItem(at: folder)
      throw error
    }
    _ = fcntl(life.fileHandleForWriting.fileDescriptor, F_SETFD, FD_CLOEXEC)
    if let telemetry { PerformanceMonitor.shared.attachService(telemetry, socket: socket) }
    Self.active.withLock { [socket] in $0 = (card, socket) }
    log("started pid=\(process.processIdentifier)")
  }

  /// Every client has ended or is asked to. `done` follows the release of the card.
  func stop(_ done: @escaping () -> Void) {
    ended = { _ = self; done() } // the library has let go of this object: it stays until the process ends
    guard process.isRunning else { didEnd(0); return }
    guard !stopping else { return }
    stopping = true
    retire()
    try? life.fileHandleForWriting.close()
  }

  private func retire() {
    Self.active.withLock { [socket] in if $0?.socket == socket { $0 = nil } }
    PerformanceMonitor.shared.detachService(socket: socket)
  }

  private func didEnd(_ status: Int32) {
    if !stopping { retire() }
    report.fileHandleForReading.readabilityHandler = nil
    try? FileManager.default.removeItem(at: folder)
    log("ended status=\(status)")
    let done = ended
    ended = nil
    if let done { done() } else if !stopping { onLoss?() }
    stopping = true
    onLoss = nil
  }

  /// The service's own lines. The log has everything the drivers print.
  private func read(_ data: Data) {
    line.append(data)
    while let end = line.firstIndex(of: 10) {
      if line[..<end].elementsEqual("RK_SERVICE ready".utf8) {
        PerformanceMonitor.shared.serviceReady(socket: socket)
      }
      FileHandle.standardError.write(Data(line[line.startIndex...end]))
      line.removeSubrange(line.startIndex...end)
    }
    if line.count > 1 << 16 { line.removeAll() }
  }

  private func log(_ text: String) { FileHandle.standardError.write(Data(("READY_GPU_SERVICE " + text + "\n").utf8)) }
}
