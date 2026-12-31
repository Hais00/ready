// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore

/// The interface size, applied as soon as it is chosen.
@MainActor final class InterfaceScaleCard: MetalCard {
  /// The monitor that shows Ready, or nil on the Mac, and the window's size.
  var screen: () -> (monitor: InterfaceMonitor?, window: CGSize)? = { nil }
  var onChoose: ((Double?) -> Void)?

  private static let current = "current"
  private let title = NSTextField(labelWithString: loc("Dimensione interfaccia"))
  private let picker = SettingsDropdown()
  private let note = NSTextField(wrappingLabelWithString: "")
  private var shown: InterfaceScaleSettings?
  private var observer: NSObjectProtocol?

  init() {
    super.init(frame: NSRect(x: 0, y: 0, width: 720, height: 90))
    title.font = .systemFont(ofSize: 15, weight: .bold)
    title.textColor = .white
    title.lineBreakMode = .byTruncatingTail
    note.font = .systemFont(ofSize: 11)
    note.textColor = ReadyControlStyle.note
    note.isSelectable = false
    picker.setAccessibilityLabel(title.stringValue)
    picker.target = self
    picker.action = #selector(choose)
    for view in [title, picker, note] as [NSView] { addSubview(view) }
    observer = NotificationCenter.default.addObserver(forName: InterfaceScaleSettings.changed, object: nil, queue: .main) {
      [weak self] _ in MainActor.assumeIsolated { self?.refresh() }
    }
    refresh()
  }
  required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }
  deinit { if let observer { NotificationCenter.default.removeObserver(observer) } }
  override var isFlipped: Bool { true }

  private static func percent(_ value: Double) -> String { "\(Int((value * 100).rounded()))%" }

  func refresh() {
    let settings = InterfaceScaleSettings.load(), screen = screen()
    if shown != settings {
      shown = settings
      picker.removeAllItems()
      if let kept = settings.kept {
        let share = kept.monitor.map { kept.density / $0.density }
        picker.addOption(share.map { loc("Attuale · %1$@", Self.percent($0)) } ?? loc("Attuale"), value: Self.current)
      }
      picker.addOption(loc("Automatica (%1$@)", Self.percent(1)), value: "")
      for step in InterfaceScale.steps where step != 1 { picker.addOption(Self.percent(step), value: String(step)) }
      picker.selectValue(settings.kept != nil ? Self.current : settings.factor.map { $0 == 1 ? "" : String($0) } ?? "")
    }
    let text = Self.explanation(settings, monitor: screen?.monitor, window: screen?.window)
    if note.stringValue != text {
      note.stringValue = text
      needsLayout = true
    }
  }

  static func explanation(_ settings: InterfaceScaleSettings, monitor: InterfaceMonitor?, window: CGSize?) -> String {
    var lines = [loc("Testi, immagini, pulsanti e pagine web cambiano insieme, sul Mac e sul monitor esterno.")]
    let wanted = settings.kept == nil ? settings.factor ?? 1 : 1
    if let monitor {
      let fitted = settings.scale(on: monitor).factor
      if fitted < wanted { lines.append(loc("Questo monitor ha spazio fino a %1$@.", percent(fitted))) }
      if settings.keptFactor(on: monitor) == nil {
        let density = percent(monitor.density)
        if let size = monitor.millimeters {
          let inches = String(format: "%.0f", hypot(size.width, size.height) / 25.4)
          lines.append(loc("Monitor %1$@: %2$@ pollici, densità automatica %3$@.", monitor.connector, inches, density))
        } else {
          lines.append(loc("Monitor %1$@: dimensioni non dichiarate, densità automatica %2$@.", monitor.connector, density))
        }
      }
    } else if let window {
      let fitted = InterfaceScale.fitting(wanted, in: window)
      if fitted < wanted {
        lines.append(loc("Questa finestra ha spazio fino a %1$@. Ingrandiscila per avere tutta la dimensione scelta.", percent(fitted)))
      }
    }
    if settings.kept != nil {
      lines.append(loc("Il monitor esterno conserva la dimensione scelta in passato. Una nuova scelta vale per ogni schermo."))
    }
    return lines.joined(separator: " ")
  }

  @objc private func choose() {
    guard let id = picker.selectedValue as? String, id != Self.current else { return }
    onChoose?(Double(id))
  }

  private func noteHeight(_ width: CGFloat) -> CGFloat {
    note.wrappedHeight(width - 32) + 4
  }
  private func noteTop(_ width: CGFloat) -> CGFloat { width < 400 ? 74 : 50 }
  func preferredHeight(for width: CGFloat) -> CGFloat { noteTop(width) + noteHeight(width) + 12 }

  override func layout() {
    super.layout()
    refresh()
    let width = bounds.width, stacked = width < 400
    let menuWidth = stacked ? max(0, width - 24) : min(240, width * 0.42)
    title.frame = CGRect(x: 16, y: 14, width: max(0, stacked ? width - 32 : width - menuWidth - 40), height: 22)
    picker.frame = CGRect(x: stacked ? 12 : width - menuWidth - 12, y: stacked ? 40 : 12, width: menuWidth, height: 27)
    note.frame = CGRect(x: 16, y: noteTop(width), width: max(0, width - 32), height: noteHeight(width))
  }
}

extension AppDelegate {
  @MainActor func chooseInterfaceScale(_ factor: Double?) {
    var settings = InterfaceScaleSettings.load()
    settings.choose(factor)
    settings.save()
    applyInterfaceScale()
    NotificationCenter.default.post(name: InterfaceScaleSettings.changed, object: nil)
  }

  @MainActor func applyInterfaceScale() {
    canvas?.interfaceFactor = InterfaceScaleSettings.load().factor ?? 1
    pages.layoutCurrentNow()
    canvas?.refresh()
    displayLibraryProbe?.updateInterfaceScale()
    controlPopover.present()
  }

  /// In the menu bar, which macOS draws at its own size.
  @objc func automaticInterfaceScale() { MainActor.assumeIsolated { chooseInterfaceScale(nil) } }
}
