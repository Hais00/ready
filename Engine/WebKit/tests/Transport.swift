// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import WebKit

// The worker is compiled without the GPU service. It can only launch
// the CPU test peer supplied by the temporary harness.
final class ReadyGPUService { let socket = "" }

@objc(ReadyTestRoute) @MainActor public final class ReadyTestRoute: NSObject {
  private let worker = WebVideoWorker(launch: .init(
    executable: Bundle.main.executableURL!.deletingLastPathComponent().appendingPathComponent("peer"),
    arguments: [], mappedDecode: true))

  @objc(submit:packet:reply:) public func submit(_ stream: UInt64, packet: Data, reply: @escaping (Data) -> Void) {
    guard !packet.isEmpty else { worker.retire(stream); reply(Data()); return }
    worker.submit(stream: stream, packet: packet, reply: reply)
  }
}
