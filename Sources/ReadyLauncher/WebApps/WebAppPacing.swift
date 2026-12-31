// SPDX-License-Identifier: GPL-3.0-only
import Foundation

/// The monitor inventory reports decimal Hz (e.g. 143.982). Keep its
/// fractional period and pace against absolute monotonic deadlines.
struct WebAppPacing {
  let hertz: Double
  var period: TimeInterval { 1 / hertz }
  private var lastStart: TimeInterval?
  private var deadline: TimeInterval = 0
  private var lastInterval: TimeInterval = 0
  private var activeUntil: TimeInterval = 0
  private var lastChange: TimeInterval = 0
  private var recentChanges: UInt8 = 0
  private var adjustedAt: TimeInterval?

  init(mode: String? = nil) {
    if let parts = mode?.split(separator: "@", omittingEmptySubsequences: false), parts.count == 2,
       !parts[0].isEmpty, let rate = Double(parts[1]), (1...1000).contains(rate) {
      hertz = rate
    } else {
      hertz = 60
    }
  }

  mutating func wake(at now: TimeInterval) {
    // Wake a sleeping document once. An input stream faster than the
    // monitor must not reset the frame clock on every mouse move.
    if now >= activeUntil, lastInterval > period { lastStart = nil }
    activeUntil = now + 0.45
  }

  mutating func changed(at now: TimeInterval) {
    lastChange = now
    recentChanges = (recentChanges << 1) | 1
  }

  // WebKit animates and records on separate clocks. A capture landing
  // on the animation boundary can alternate repeats and missed frames.
  // Shift away from that boundary on a normally fast-changing page.
  // A low-rate video or an idle document must not drive the clock faster.
  mutating func repeated(at now: TimeInterval) {
    defer { recentChanges <<= 1 }
    guard lastInterval == period, recentChanges.nonzeroBitCount >= 6,
          now - lastChange < 3 * period,
          adjustedAt.map({ now - $0 >= 0.4 }) ?? true,
          deadline - now > period * 0.55 else { return }
    deadline -= period * 0.4
    adjustedAt = now
  }

  private func interval(at now: TimeInterval, limited: Bool) -> TimeInterval {
    // A movie can repeat one picture for many refreshes on a fast screen.
    // Back off based on elapsed time, independent of the monitor's rate.
    let quiet = now - lastChange
    if !limited && (now < activeUntil || quiet < max(0.12, period * 3)) { return period }
    if now < activeUntil { return max(period, 1 / 24) }
    return max(period, quiet >= 0.4 ? 0.8 : 0.1)
  }

  func next(at now: TimeInterval, limited: Bool) -> TimeInterval {
    guard let lastStart else { return now }
    let spacing = interval(at: now, limited: limited)
    return lastInterval == spacing ? deadline : lastStart + spacing
  }

  mutating func started(at now: TimeInterval, limited: Bool) {
    let spacing = interval(at: now, limited: limited)
    let target = next(at: now, limited: limited) + spacing
    // A stall consumes missed frames. Never enqueue a burst to catch up.
    deadline = target > now ? target : now + spacing
    lastStart = now
    lastInterval = spacing
  }

  mutating func reset() {
    lastStart = nil
    lastInterval = 0
    activeUntil = 0
    lastChange = 0
    recentChanges = 0
    adjustedAt = nil
  }
}

/// One bounded window covers recording, submission and delivery together.
/// A later callback may complete first at either asynchronous boundary.
struct WebAppDrawQueue<Image> {
  private enum Stage {
    case recording(until: TimeInterval)
    case recorded(Data)
    case rendering(until: TimeInterval)
    case finished(Image?)
  }
  private struct Draw {
    let id: UInt64
    var stage: Stage
  }
  struct Delivery {
    let image: Image?
  }

  private var draws: [Draw] = []
  private var nextID: UInt64 = 0
  var full: Bool { draws.count >= 3 }
  var isEmpty: Bool { draws.isEmpty }

  var timeout: TimeInterval? {
    draws.compactMap { draw -> TimeInterval? in
      switch draw.stage {
      case .recording(let deadline), .rendering(let deadline): return deadline
      default: return nil
      }
    }.min()
  }

  mutating func start(at now: TimeInterval) -> UInt64? {
    guard !full else { return nil }
    nextID &+= 1
    draws.append(Draw(id: nextID, stage: .recording(until: now + 0.4)))
    return nextID
  }

  mutating func recorded(_ id: UInt64, commands: Data) -> Bool {
    guard let index = draws.firstIndex(where: { $0.id == id }),
          case .recording = draws[index].stage else { return false }
    draws[index].stage = .recorded(commands)
    return true
  }

  mutating func takeSubmission(at now: TimeInterval) -> (UInt64, Data)? {
    for index in draws.indices {
      switch draws[index].stage {
      case .recording: return nil
      case .recorded(let commands):
        draws[index].stage = .rendering(until: now + 3)
        return (draws[index].id, commands)
      default: continue
      }
    }
    return nil
  }

  mutating func rendered(_ id: UInt64, image: Image?) -> Bool {
    guard let index = draws.firstIndex(where: { $0.id == id }),
          case .rendering = draws[index].stage else { return false }
    draws[index].stage = .finished(image)
    return true
  }

  mutating func takeDelivery() -> Delivery? {
    guard case .finished(let image)? = draws.first?.stage else { return nil }
    draws.removeFirst()
    return Delivery(image: image)
  }

  // Keep the ticket counter across transient fallback on the same surface.
  mutating func discard() { draws.removeAll(keepingCapacity: true) }
}
