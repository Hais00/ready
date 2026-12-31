// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore

/// Settings menus also appear on the external display via DisplayPageControls.
@MainActor
final class PresentationSettingsCard: MetalCard {
  private typealias Policy = PresentationSettings

  private let heading = NSTextField(labelWithString: loc("Latenza di presentazione · Wine ARM e x64"))
  private let hint = NSTextField(wrappingLabelWithString: "")
  private let output = SettingsDropdown()
  private let preset = SettingsDropdown()
  private let mode = SettingsDropdown()
  private let images = SettingsDropdown()
  private let renderQueue = SettingsDropdown()
  private let flight = SettingsDropdown()
  private let scheduling = SettingsDropdown()
  private var rows: [(NSTextField, SettingsDropdown)] = []
  private let defaults: UserDefaults
  private var policy: Policy
  var onHeightChange: (() -> Void)?

  init(editing target: PresentationSettings.Output = .current, defaults: UserDefaults = .standard) {
    self.defaults = defaults
    policy = Policy.load(for: target, defaults: defaults)
    super.init()
    heading.font = .systemFont(ofSize: 15, weight: .bold)
    heading.textColor = .white
    addSubview(heading)
    func add<T>(_ menu: SettingsDropdown, _ name: String, _ choices: [T], title: (T) -> String) {
      let label = NSTextField(labelWithString: name)
      label.font = .systemFont(ofSize: 13, weight: .medium)
      label.textColor = .white
      for choice in choices {
        menu.addOption(title(choice),value:choice)
      }
      menu.setAccessibilityLabel(name)
      menu.target = self
      menu.action = #selector(didSelect)
      rows.append((label, menu))
      addSubview(label)
      addSubview(menu)
    }
    add(output, loc("Uscita da configurare"), Policy.Output.allCases, title: \.title)
    add(preset, loc("Preset"), Policy.Preset.allCases, title: \.title)
    add(mode, loc("Modalità di presentazione"), Policy.Mode.allCases, title: \.title)
    add(images, loc("Buffer della swapchain"), Policy.Values.imageChoices) { count in
      switch count {
      case 0: loc("Automatici")
      case 2: loc("2 · Doppio")
      case 3: loc("3 · Triplo")
      default: String(count)
      }
    }
    func limit(_ count: Int) -> String { count == 0 ? loc("Automatico") : loc("%1$@ frame", "\(count)") }
    add(renderQueue, loc("Coda di rendering · massimo"), Policy.Values.renderChoices, title: limit)
    add(flight, loc("Frame in volo · massimo"), Policy.Values.flightChoices, title: limit)
    add(scheduling, loc("Elaborazione"), Policy.Scheduling.allCases, title: \.title)
    hint.font = .systemFont(ofSize: 12)
    hint.textColor = ReadyControlStyle.note
    addSubview(hint)
    refresh()
  }

  required init?(coder: NSCoder) { fatalError("init(coder:) not implemented") }

  func edit(_ target: PresentationSettings.Output) {
    policy = Policy.load(for: target, defaults: defaults)
    refresh()
  }

  @objc private func didSelect(_ sender: SettingsDropdown) {
    guard let value = sender.selectedValue else { return }
    if sender === output, let target = value as? Policy.Output {
      edit(target)
      return
    } else if sender === preset, let choice = value as? Policy.Preset {
      policy.preset = choice
    } else if sender === mode, let choice = value as? Policy.Mode {
      policy.customize { $0.mode = choice }
    } else if sender === scheduling, let choice = value as? Policy.Scheduling {
      policy.customize { $0.scheduling = choice }
    } else if let count = value as? Int {
      if sender === images { policy.customize { $0.images = count } }
      if sender === renderQueue { policy.customize { $0.renderQueue = count } }
      if sender === flight { policy.customize { $0.inFlight = count } }
    }
    policy.save(defaults: defaults)
    refresh()
  }

  private func refresh() {
    let v = policy.values
    output.selectValue(policy.output)
    preset.selectValue(policy.preset)
    mode.selectValue(v.mode)
    images.selectValue(v.images)
    renderQueue.selectValue(v.renderQueue)
    flight.selectValue(v.inFlight)
    scheduling.selectValue(v.scheduling)

    let detail: String
    if v.mode == .mailbox && (v.inFlight == 1 || v.scheduling == .off) {
      detail = policy.output == .monitor
        ? loc("Con un solo frame in volo o in modalità sincrona, il monitor usa FIFO al posto di Mailbox.")
        : loc("Per sostituire i frame in attesa, usa Mailbox in asincrono con almeno due frame in volo.")
    } else if v.mode == .mailbox && policy.output == .monitor {
      detail = loc("Con due buffer il monitor usa FIFO. Mailbox richiede almeno tre buffer. Con quattro può sostituire un frame anche durante il cambio immagine.")
    } else if v.mode == .immediate {
      detail = loc("Immediate può causare strappi nell’immagine. Richiede il supporto dell’uscita.")
    } else if v.mode == .mailbox {
      detail = loc("Mailbox privilegia il frame più recente tra quelli in attesa.")
    } else if v.mode == .auto {
      detail = loc("Automatico segue il VSync del gioco: acceso usa FIFO, spento usa Mailbox, o Immediate con la modalità bassa latenza.")
    } else {
      detail = loc("La coda regola l’anticipo del gioco. I frame in volo limitano il lavoro di presentazione di Ready.")
    }
    needsLayout = true
    hint.stringValue = loc("Riapri Ready per applicare il profilo. Il gioco può richiedere più buffer.") + "\n" + detail
    onHeightChange?()
  }

  private func notePosition(for width: CGFloat) -> CGFloat {
    46 + CGFloat(rows.count) * (width < 400 ? 55 : 32)
  }

  func preferredHeight(for width: CGFloat) -> CGFloat {
    let textWidth = max(1, width - 32)
    let noteHeight = ceil(hint.attributedStringValue.boundingRect(
      with: NSSize(width: textWidth, height: 400), options: [.usesLineFragmentOrigin, .usesFontLeading]
    ).height)
    return notePosition(for: width) + max(40, noteHeight + 10) + 14
  }

  override func layout() {
    super.layout()
    let width = max(0, bounds.width - 32)
    let stacked = bounds.width < 400
    heading.lineBreakMode = .byTruncatingTail
    heading.frame = NSRect(x: 16, y: 12, width: width, height: 22)
    for (index, row) in rows.enumerated() {
      let y = CGFloat(index) * (stacked ? 55 : 32) + 46
      row.0.lineBreakMode = .byTruncatingTail
      if stacked {
        row.0.frame = NSRect(x: 16, y: y, width: width, height: 18)
        row.1.frame = NSRect(x: 16, y: y + 20, width: width, height: 26)
      } else {
        let menuWidth = min(192, width * 0.46)
        row.0.frame = NSRect(x: 16, y: y, width: max(0, width - menuWidth - 10), height: 22)
        row.1.frame = NSRect(x: 16 + width - menuWidth, y: y - 3, width: menuWidth, height: 26)
      }
    }
    let y = notePosition(for: bounds.width)
    hint.frame = NSRect(x: 16, y: y, width: width, height: max(0, bounds.height - y - 14))
  }
}
