// SPDX-License-Identifier: GPL-3.0-only
import QuartzCore

/// A text that changes at once. A plain CATextLayer draws its new picture when
/// the outermost transaction ends. By then CATransaction.setDisableActions has
/// no effect, and Core Animation fades the old picture into the new one. While
/// a tile grows, the old letter shows small and pale beside the new one.
/// A wanted fade is added to the layer by name, and still plays.
final class SceneText: CATextLayer {
  override class func defaultAction(forKey event: String) -> CAAction? {
    event == "contents" ? NSNull() : super.defaultAction(forKey: event)
  }
}
