// SPDX-License-Identifier: GPL-3.0-only
import Foundation

/// One instance per store verification. A launch may join an existing
/// request, but cannot carry over to another account, session or profile.
@MainActor
final class EpicConnectionCheck {
  enum Outcome: Equatable {
    case verified(generation: UUID)
    case unavailable
    case cancelled
  }

  private let previousAccount: String
  private var result: Outcome?
  private var observers: [(Outcome) -> Void] = []

  init(previousAccount: String) {
    self.previousAccount = previousAccount
  }

  func whenFinished(_ observer: @escaping (Outcome) -> Void) {
    if let result { observer(result) }
    else { observers.append(observer) }
  }

  func finish(account: String, generation: UUID) {
    if account.isEmpty { resolve(.unavailable) }
    else if !previousAccount.isEmpty && previousAccount != account { resolve(.cancelled) }
    else { resolve(.verified(generation: generation)) }
  }

  func cancel() { resolve(.cancelled) }

  private func resolve(_ outcome: Outcome) {
    guard result == nil else { return }
    result = outcome
    let callbacks = observers
    observers.removeAll()
    for callback in callbacks { callback(outcome) }
  }
}
