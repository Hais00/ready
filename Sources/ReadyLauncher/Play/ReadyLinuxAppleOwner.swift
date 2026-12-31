// SPDX-License-Identifier: GPL-3.0-only
import Darwin
import Foundation
import LauncherCore
#if DEBUG
import AppKit
#endif

/// One private stop pipe per title. FEX, LKD and DXMT run inside the
/// provisioned launcher and leave AppKit's main thread free for the view.
@MainActor final class ReadyLinuxAppleOwner {
  private typealias Enter = @convention(c) (UnsafePointer<CChar>, UnsafeRawPointer, Int, UnsafeRawPointer?,
                                           Int, Int32, Int32, Int32) -> Int32
  private typealias ProgramStartCallback = @convention(c) @Sendable (UnsafeMutableRawPointer?) -> Void
  private typealias PhasedEnter = @convention(c) (UnsafePointer<CChar>, UnsafeRawPointer, Int, UnsafeRawPointer?,
                                                 Int, Int32, Int32, Int32, ProgramStartCallback,
                                                 UnsafeMutableRawPointer) -> Int32
  private enum Entry {
    case legacy(Enter)
    case phased(PhasedEnter)
  }
  private final class ProgramStartSignal: Sendable {
    let deliver: @Sendable () -> Void
    init(_ deliver: @escaping @Sendable () -> Void) { self.deliver = deliver }
  }
  nonisolated private static let notifyProgramStart: ProgramStartCallback = { context in
    guard let context else { return }
    Unmanaged<ProgramStartSignal>.fromOpaque(context).takeUnretainedValue().deliver()
  }
  private static let entry: Entry? = {
    guard getpagesize() == 4096,
      let path = Bundle.main.privateFrameworksURL?.appendingPathComponent("libReadyResidentDisplay.dylib"),
      let handle = dlopen(path.path, RTLD_LOCAL | RTLD_NOW | RTLD_FIRST) else { return nil }
    if let symbol = dlsym(handle, "ready_resident_linux_apple_v2") {
      return .phased(unsafeBitCast(symbol, to: PhasedEnter.self))
    }
    guard let symbol = dlsym(handle, "ready_resident_linux_apple_v1") else { return nil }
    return .legacy(unsafeBitCast(symbol, to: Enter.self))
  }()
  private var active: UUID?
  private var control: Pipe?

  /// Returns true when the native module reports the start of the Windows command.
  @discardableResult
  func start(_ generation: UUID, request: Data, steam: LinuxSteamPlayLease?,
             onProgramStart: @escaping @MainActor @Sendable () -> Void = {},
             completion: @escaping (Int32) -> Void) throws -> Bool {
    guard active == nil, let entry = Self.entry, !request.isEmpty else {
      throw LauncherError.unavailable(loc("Il renderer Apple residente per Wine Linux non è disponibile."))
    }
    let pipe = Pipe()
    control = pipe
    active = generation
    let signal = ProgramStartSignal { [weak self] in
      DispatchQueue.main.async { [weak self] in
        guard self?.active == generation else { return }
        onProgramStart()
      }
    }
    let notify = Self.notifyProgramStart
    DispatchQueue.global(qos: .userInitiated).async {
      let status: Int32 = autoreleasepool {
        var plan = request
        defer { plan.resetBytes(in: 0..<plan.count) }
        return generation.uuidString.withCString { id in
          plan.withUnsafeBytes { bytes in
            let fd = pipe.fileHandleForReading.fileDescriptor
            func run(_ payload: UnsafeRawPointer?, _ count: Int, _ health: Int32, _ lifetime: Int32) -> Int32 {
              switch entry {
              case .legacy(let enter):
                return enter(id, bytes.baseAddress!, bytes.count, payload, count, health, lifetime, fd)
              case .phased(let enter):
                return withExtendedLifetime(signal) {
                  enter(id, bytes.baseAddress!, bytes.count, payload, count, health, lifetime, fd,
                        notify, Unmanaged.passUnretained(signal).toOpaque())
                }
              }
            }
            guard let steam else { return run(nil, 0, -1, -1) }
            return steam.payload.withUnsafeBytes { payload in
              run(payload.baseAddress, payload.count, steam.health.fileDescriptor, steam.lifetime.fileDescriptor)
            }
          }
        }
      }
      DispatchQueue.main.async { [self] in
        guard active == generation else { return }
        control = nil
        active = nil
        completion(status)
      }
    }
    if case .phased = entry { return true }
    return false
  }

  func cancel(_ generation: UUID) {
    guard active == generation else { return }
    try? control?.fileHandleForWriting.close()
  }
}

#if DEBUG
extension AppDelegate {
  // Only for the offline, privately signed development fixture. No store
  // session, credential or account service participates in this test.
  @MainActor func exerciseLinuxApple(_ plans: ArraySlice<[String: Any]>) {
    func finish(_ status: Int32) {
      FileHandle.standardOutput.write(Data("READY_APPLE_FIXTURE result=\(status)\n".utf8))
      NSApp.terminate(nil)
    }
    guard let plan = plans.first else { finish(0); return }
    guard plan["store"] as? String == "epic", plan["appID"] as? String == "fixture",
          let folder = plan["sockets"] as? String, let value = plan["generation"] as? String,
          let generation = UUID(uuidString: value), let host = Bundle.main.executableURL else { finish(1); return }
    let sockets = URL(fileURLWithPath: folder, isDirectory: true)
    let placement = HostedWindowPlacement(window: window)
    let number = window.windowNumber
    let controller = HostedGamePresentationController(window: window, canvas: canvas, placement: placement,
      onFirstFrame: { [weak self] in
        DispatchQueue.main.async {
          guard let self, let current = self.hostedPresentation, let session = self.session else { return }
          let fixture = SessionManager.LinuxPresentation(sockets: sockets, overlay: current.presentationOverlay,
            releaseResidentFrames: {}, stop: {})
          session.exerciseLinuxPresentationControls(fixture) {
            current.exerciseLinuxGuestOverlay(windowNumber: number, session: session)
          }
        }
      })
    do {
      try controller.prepareLinuxGuest(socketDirectory: sockets, guestHost: host,
                                       requireGameFrame: true, presentWithMetal: true)
      hostedPresentation = controller
      let owner = ReadyLinuxAppleOwner()
      try owner.start(generation, request: JSONSerialization.data(withJSONObject: plan), steam: nil) {
        [self, controller] status in
        let presented = !controller.isLoading
        controller.stop()
        hostedPresentation = nil
        window.contentView = canvas
        canvas.resumeGraphics()
        FileHandle.standardOutput.write(Data("READY_APPLE_FIXTURE status=\(status) frame=\(presented ? 1 : 0) library=\(window.contentView === canvas ? 1 : 0)\n".utf8))
        if status != 0 || !presented || window.windowNumber != number { finish(2); return }
        DispatchQueue.main.async { self.exerciseLinuxApple(plans.dropFirst()) }
      }
    } catch { controller.stop(); hostedPresentation = nil; finish(3) }
  }
}
#endif
