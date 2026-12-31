// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import QuartzCore

/// The letters of Browse. The header's line marks the current one and slides
/// with the change of row. With the focus here the letters are brighter and
/// the current one larger: there is no box around them.
@MainActor final class LibraryAlphabetBar {
  /// What a letter was last drawn with. Every refresh of the page passes here.
  private struct Face: Equatable { let name: String, frame: CGRect, size: CGFloat, bold: Bool, scale: CGFloat }

  let layer = CALayer()
  private let line = TabUnderline()
  private var names = [String]()
  private var texts = [CATextLayer]()
  private var faces = [Face?]()
  private var wasVisible = false

  init() {
    layer.name = "Ready.alphabet"
    layer.opacity = 0
    layer.shadowColor = NSColor.black.cgColor
    layer.shadowRadius = 9
    layer.shadowOffset = CGSize(width: 0, height: 2)
    layer.shadowOpacity = 0.45
    line.layer.name = "Ready.activeLetter"
  }

  func reset() {
    layer.removeAllAnimations()
    layer.opacity = 0
    line.reset()
    wasVisible = false
  }

  func update(_ canvas: MetalCanvas, page: LibraryGeometry, scale: CGFloat, animate: Bool) {
    let visible = canvas.showsAlphabet
    fade(layer, to: visible ? 1 : 0, animate: animate, duration: 0.16)
    // The letters stay as they were while they dissolve.
    defer { wasVisible = visible }
    guard visible else { return }
    let animate = animate && wasVisible
    let alphabet = canvas.libraryAlphabet, letters = alphabet.letters
    let layout = LibraryAlphabetLayout(page, letters: letters.count)
    layer.frame = layout.frame
    if letters != names {
      names = letters
      while texts.count > letters.count { texts.removeLast().removeFromSuperlayer(); faces.removeLast() }
      while texts.count < letters.count {
        let text = SceneText()
        text.alignmentMode = .center
        layer.addSublayer(text)
        texts.append(text)
        faces.append(nil)
      }
    }
    let present = Set(alphabet.rows.map(\.letter))
    let current = alphabet.index(at: canvas.librarySelection).map { alphabet.rows[$0].letter }
    let focused = canvas.interactionSnapshot.focus == MetalCanvas.alphabetFocus
    let hover = canvas.interactionSnapshot.hover
    for (index, letter) in letters.enumerated() {
      let chosen = letter == current, text = texts[index]
      let face = Face(name: letter, frame: layout.target(index), size: chosen && focused ? layout.fontSize * 1.3 : layout.fontSize,
                      bold: chosen, scale: scale)
      if faces[index] != face {
        faces[index] = face
        LibraryScene.label(text, text: letter, frame: face.frame, size: face.size, weight: chosen ? .semibold : .medium, scale: scale)
      }
      let level: Float = chosen || hover == MetalCanvas.alphabetHit(letter) ? 1
        : !present.contains(letter) ? 0.2 : focused ? 0.78 : 0.56
      fade(text, to: level, animate: animate, duration: 0.12)
    }
    line.present(letters.firstIndex { $0 == current }.map { layout.underline($0) }, in: layer, animate: animate)
  }

  private func fade(_ layer: CALayer, to level: Float, animate: Bool, duration: CFTimeInterval) {
    guard layer.opacity != level else { return }
    let start = (layer.presentation() ?? layer).opacity
    layer.opacity = level
    layer.removeAnimation(forKey: "level")
    guard animate else { return }
    let change = CABasicAnimation(keyPath: "opacity")
    change.fromValue = start
    change.toValue = level
    change.duration = duration
    layer.add(change, forKey: "level")
  }
}
