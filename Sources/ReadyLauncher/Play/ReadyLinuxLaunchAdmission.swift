// SPDX-License-Identifier: GPL-3.0-only
import Foundation

/// Direct Display and the supervisor report on separate queues. A launch is
/// admitted only after a live supervisor and a game frame for this generation.
/// A GPU-complete frame without a display timestamp has a distinct event.
struct ReadyLinuxLaunchAdmission {
  enum Event {
    case supervisorStarted
    case framePresented(UUID)
    case frameRenderedUnconfirmed(UUID)
    case supervisorExited(Int32)
  }

  enum Decision: Equatable {
    case pending
    case playing
    case exited(Int32)
  }

  let generation: UUID
  private var supervisorStarted = false
  private var frameReady = false
  private var exitStatus: Int32?
  private var completed = false

  mutating func receive(_ event: Event) -> Decision {
    guard !completed else { return .pending }
    switch event {
    case .supervisorStarted: supervisorStarted = true
    case .framePresented(let id):
      guard id == generation else { return .pending }
      frameReady = true
    case .frameRenderedUnconfirmed(let id):
      guard id == generation else { return .pending }
      frameReady = true
    case .supervisorExited(let status): exitStatus = status
    }
    // Let the launch worker record its supervisor and hand off its lease
    // before resolving an exit that arrived during Process.run().
    guard supervisorStarted else { return .pending }
    if let exitStatus {
      completed = true
      return .exited(exitStatus)
    }
    guard frameReady else { return .pending }
    completed = true
    return .playing
  }
}
