// SPDX-License-Identifier: GPL-3.0-only
import QuartzCore

/// The covers of one row at a time. In Browse the row of the next letter
/// snaps into its place from below while the previous one leaves upwards, and
/// the other way round going back. ReadyShelf.qml does the same.
@MainActor final class LibraryRows<Tile: CALayer> {
  private final class Row {
    let layer = CALayer()
    var letter = ""
    var tiles = [String: Tile]()
    /// Tells the end of its last departure from the end of an older one.
    var departure = 0
  }

  static var duration: CFTimeInterval { 0.2 }
  static var fade: CFTimeInterval { 0.12 }

  let layer = CALayer()
  private var row = Row()
  private var leaving = [Row]()
  private var departures = 0

  var tiles: [String: Tile] { row.tiles }
  var leavingLetters: [String] { leaving.map(\.letter) }

  init() { layer.addSublayer(row.layer) }

  func tile(_ id: String, create: () -> Tile) -> (tile: Tile, isNew: Bool) {
    if let tile = row.tiles[id] { return (tile, false) }
    let tile = create()
    row.tiles[id] = tile
    row.layer.addSublayer(tile)
    return (tile, true)
  }

  func keep(_ wanted: Set<String>) {
    for id in Array(row.tiles.keys) where !wanted.contains(id) { row.tiles.removeValue(forKey: id)?.removeFromSuperlayer() }
  }

  func reset() {
    settle()
    keep([])
    row.letter = ""
  }

  private func settle() {
    for old in leaving { old.layer.removeFromSuperlayer() }
    leaving.removeAll()
    row.layer.removeAllAnimations()
  }

  /// Without an animation the same row receives other tiles. Called inside
  /// a transaction that disables implicit actions.
  func show(_ letter: String, forward: Bool, travel: CGFloat, animate: Bool) {
    guard animate else {
      settle()
      row.letter = letter
      return
    }
    guard letter != row.letter else { return }
    let old = row
    // A quick step back finds the row still on its way out.
    let returning = leaving.firstIndex { $0.letter == letter }.map { leaving.remove(at: $0) }
    row = returning ?? Row()
    row.letter = letter
    row.departure = 0
    row.layer.zPosition = 1
    if returning == nil { layer.addSublayer(row.layer) }
    old.layer.zPosition = 0
    departures += 1
    let token = departures
    old.departure = token
    leaving.append(old)
    // A held button passes many letters within one movement.
    while leaving.count > 2 { leaving.removeFirst().layer.removeFromSuperlayer() }
    CATransaction.begin()
    CATransaction.setDisableActions(true)
    CATransaction.setCompletionBlock { [weak self] in
      MainActor.assumeIsolated {
        guard let self, let index = self.leaving.firstIndex(where: { $0.departure == token }) else { return }
        self.leaving.remove(at: index).layer.removeFromSuperlayer()
      }
    }
    move(old.layer, from: nil, to: (forward ? -travel : travel, 0))
    CATransaction.commit()
    move(row.layer, from: returning == nil ? (forward ? travel : -travel, 0) : nil, to: (0, 1))
  }

  /// From what is on the screen, also in the middle of another movement.
  private func move(_ layer: CALayer, from start: (shift: CGFloat, opacity: Float)?, to end: (shift: CGFloat, opacity: Float)) {
    let shown = layer.presentation() ?? layer
    let start = start ?? (shown.affineTransform().ty, shown.opacity)
    layer.setAffineTransform(CGAffineTransform(translationX: 0, y: end.shift))
    layer.opacity = end.opacity
    let slide = CABasicAnimation(keyPath: "transform.translation.y")
    slide.fromValue = start.shift
    slide.toValue = end.shift
    slide.duration = Self.duration
    slide.timingFunction = CAMediaTimingFunction(controlPoints: 0.16, 0.84, 0.3, 1)
    layer.add(slide, forKey: "slide")
    let fade = CABasicAnimation(keyPath: "opacity")
    fade.fromValue = start.opacity
    fade.toValue = end.opacity
    fade.duration = Self.fade
    fade.timingFunction = CAMediaTimingFunction(name: .easeOut)
    layer.add(fade, forKey: "fade")
  }
}
