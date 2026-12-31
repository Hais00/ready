// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import ReadySystemSensors

@MainActor final class ReadyAudioControls {
  var changed: (() -> Void)?
  private(set) var reading = false
  private(set) var state: ReadyAudioState?
  private(set) var error: String?
  private var queued: [ReadySystemCommand] = []
  private var timer: Timer?

  func start() {
    send(.audio)
    timer = Timer.scheduledTimer(withTimeInterval: 3, repeats: true) { [weak self] timer in
      MainActor.assumeIsolated {
        guard let self else {
          timer.invalidate()
          return
        }
        if !self.reading { self.send(.audio) }
      }
    }
  }

  func stop() {
    timer?.invalidate()
    queued.removeAll()
  }

  func send(_ command: ReadySystemCommand) {
    if reading {
      if case .volume(let uid, let input, _) = command,
        case .volume(let lastUID, let lastInput, _) = queued.last, uid == lastUID,
        input == lastInput
      {
        queued.removeLast()
      }
      queued.append(command)
      return
    }
    reading = true
    ReadyControlClient.send(.command(command)) { [weak self] result in
      guard let self else { return }
      self.reading = false
      if !self.queued.isEmpty {
        self.send(self.queued.removeFirst())
        return
      }
      switch result {
      case .success(let state):
        if case .audio = command, let state, self.state == state, self.error == nil { return }
        self.state = state
        self.error = nil
      case .failure(let error):
        self.error = error.explanation
      }
      self.changed?()
    }
  }
}
