// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import WebKit

final class ReadyGPUService { let socket = "" }

@objc(ReadyTestRoute) @MainActor public final class ReadyTestRoute: NSObject {
  private let worker = ReadyResidentTransport(launch: .init(
    executable: Bundle.main.executableURL!.deletingLastPathComponent().appendingPathComponent("peer"),
    arguments: []))

  @objc(submit:packet:reply:) public func submit(_ stream: UInt64, packet: Data, reply: @escaping (Data) -> Void) {
    guard !packet.isEmpty else { worker.retire(stream); reply(Data()); return }
    worker.submit(stream: stream, packet: packet, reply: reply)
  }

  @objc(renderWidth:height:commands:reply:) public func render(width: Int, height: Int, commands: Data, reply: @escaping (Data?) -> Void) {
    worker.render(width: width, height: height, commands: commands, reply: reply)
  }

  @objc(stop) public func stop() { worker.stop() }
}
