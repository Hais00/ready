// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore

/// Display routing, PyroWave encoding and the presentation policy per output.
@MainActor
final class DisplayRoutingSettingsView: NSView {
  private let routeCard = MetalCard()
  private let routeTitle = NSTextField(labelWithString: loc("Schermi e PyroWave"))
  var onHeightChange: (() -> Void)?

  private let videoOutputLabel = NSTextField(labelWithString: loc("Schermo del gioco"))
  private let libraryLabel = NSTextField(labelWithString: loc("Libreria Ready"))
  private let streamLabel = NSTextField(labelWithString: loc("Ritorno video sul Mac"))
  private let presetLabel = NSTextField(labelWithString: loc("Preset PyroWave"))
  private let preset = SettingsDropdown()
  private let chromaLabel = NSTextField(labelWithString: loc("Colore PyroWave"))
  private let rateLabel = NSTextField(labelWithString: loc("Bitrate PyroWave"))
  private let libraryOutput = SettingsDropdown()
  private typealias ColorControl = DisplayColorSettings.Control
  private let colorRows = ColorControl.allCases.map { control in
    (control, NSTextField(labelWithString: control.title), SettingsDropdown())
  }
  private let colorNote = NSTextField(wrappingLabelWithString: "")
  private let transport = SettingsDropdown()
  private let chroma = SettingsDropdown()
  private let rate = SettingsDropdown()
  private let videoOutput = SettingsDropdown()
  private let videoOutputNote = NSTextField(wrappingLabelWithString: "")
  private let presentationCard = PresentationSettingsCard()

  private var rowCount: CGFloat { preset.indexOfSelectedItem == 1 ? 10 : 8 }

  func showColorStatus(_ inventory: DisplayOutputInventory?) {
    let instructions = loc("Il colore della libreria cambia al riavvio di Ready. HDR10 richiede BT.2020 e almeno 10 bit.")
    colorNote.stringValue = [inventory?.colorSummary, instructions].compactMap { $0 }.joined(separator: "\n")
    needsLayout = true
    onHeightChange?()
  }

  private func colorHeight(_ width: CGFloat) -> CGFloat {
    max(34, colorNote.wrappedHeight(max(1, width - 32)) + 14)
  }

  private func notePosition(for width: CGFloat) -> CGFloat {
    46 + rowCount * (width < 400 ? 55 : 32) + colorHeight(width)
  }

  private func noteHeight(for width: CGFloat) -> CGFloat {
    max(28, videoOutputNote.wrappedHeight(width - 32) + 8)
  }

  private func routeHeight(for width: CGFloat) -> CGFloat {
    notePosition(for: width) + noteHeight(for: width) + 8
  }

  func preferredHeight(for width: CGFloat) -> CGFloat {
    routeHeight(for: width) + 12 + presentationCard.preferredHeight(for: width)
  }

  init() {
    super.init(frame: NSRect(x: 0, y: 0, width: 720, height: 0))
    routeTitle.font = .systemFont(ofSize: 15, weight: .bold)
    routeTitle.textColor = .white
    routeCard.addSubview(routeTitle)
    videoOutputLabel.font = .systemFont(ofSize: 13, weight: .medium)
    videoOutputLabel.textColor = .white
    videoOutputLabel.isSelectable = false
    videoOutputNote.font = .systemFont(ofSize: 11)
    videoOutputNote.textColor = ReadyControlStyle.note
    videoOutputNote.isSelectable = false
    let selectedOutput = EngineVideoOutput.current
    for option in EngineVideoOutput.allCases {
      videoOutput.addOption(option.title,value:option.rawValue)
      if option == selectedOutput { videoOutput.selectItem(at:videoOutput.items.count-1) }
    }
    videoOutput.target = self
    videoOutput.action = #selector(videoOutputChanged)
    videoOutput.setAccessibilityLabel(videoOutputLabel.stringValue)
    routeCard.addSubview(videoOutputLabel)
    routeCard.addSubview(videoOutput)
    for (label, menu) in [(libraryLabel, libraryOutput), (streamLabel, transport),
                          (presetLabel, preset), (chromaLabel, chroma), (rateLabel, rate)] {
      label.font = .systemFont(ofSize: 13, weight: .medium)
      label.textColor = .white
      menu.target = self
      menu.action = #selector(videoOutputChanged)
      menu.setAccessibilityLabel(label.stringValue)
      routeCard.addSubview(label)
      routeCard.addSubview(menu)
    }
    for option in EngineVideoOutput.allCases {
      libraryOutput.addOption(option.title,value:option.rawValue)
      if option == EngineVideoOutput.library { libraryOutput.selectItem(at:libraryOutput.items.count-1) }
    }
    let environment = ProcessInfo.processInfo.environment
    let color = DisplayColorSettings(environment: environment)
    for (control, label, menu) in colorRows {
      label.font = .systemFont(ofSize: 13, weight: .medium)
      label.textColor = .white
      for (value, title) in control.choices { menu.addOption(title, value: value) }
      menu.selectValue(color[control])
      menu.isEnabled = environment[control.rawValue] == nil
      menu.setAccessibilityLabel(control.title)
      menu.identifier = .init("display.color." + control.rawValue)
      menu.target = self
      menu.action = #selector(videoOutputChanged)
      routeCard.addSubview(label)
      routeCard.addSubview(menu)
    }
    colorNote.font = .systemFont(ofSize: 11)
    colorNote.textColor = ReadyControlStyle.note
    colorNote.isSelectable = false
    routeCard.addSubview(colorNote)
    showColorStatus(nil)
    let stream = StreamSettings.load()
    for option in StreamSettings.Return.allCases {
      transport.addOption(option.title,value:option.rawValue)
      if stream.transport == option { transport.selectItem(at:transport.items.count-1) }
    }
    preset.addItems(withTitles: [loc("Auto"), loc("Personalizzato")])
    preset.selectItem(at: stream.preset == .auto ? 0 : 1)
    chroma.addItems(withTitles: ["4:4:4", "4:2:0"])
    chroma.selectItem(at: stream.chroma == 420 ? 1 : 0)
    for value in Set(StreamSettings.steps + [stream.megabitsPerSecond]).sorted() {
      rate.addOption("\(value) Mbps",value:value)
      if stream.megabitsPerSecond == value { rate.selectItem(at:rate.items.count-1) }
    }
    updateStreamControls()
    routeCard.addSubview(videoOutputNote)
    addSubview(routeCard)
    addSubview(presentationCard)
    presentationCard.onHeightChange = { [weak self] in
      self?.needsLayout = true
      self?.onHeightChange?()
    }
    setFrameSize(NSSize(width: frame.width, height: preferredHeight(for: frame.width)))
  }

  required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }
  override var isFlipped: Bool { true }

  private func updateStreamControls() {
    let mac = videoOutput.selectedValue as? String != EngineVideoOutput.monitor.rawValue
    let compressed = mac && transport.selectedValue as? String == StreamSettings.Return.pyrowave.rawValue
    transport.isEnabled = mac
    preset.isEnabled = compressed
    let custom = preset.indexOfSelectedItem == 1
    chroma.isEnabled = compressed && custom
    rate.isEnabled = compressed && custom
    chroma.isHidden = !custom
    rate.isHidden = !custom
    rateLabel.isHidden = !custom
    chromaLabel.isHidden = !custom
    videoOutputNote.stringValue = custom || !compressed
      ? loc("Schermi e trasporto cambiano subito, o alla fine del gioco aperto. Il preset personale vale per tutte le risoluzioni.")
      : loc("4K 2.000 · 2K 900 Mbps (4:4:4)\nFull HD 500 · HD 225 Mbps (4:2:0). I formati diversi seguono il numero di pixel.\nSchermi e trasporto cambiano subito, o alla fine del gioco aperto.")
    needsLayout = true
  }

  @objc private func videoOutputChanged(_ sender: SettingsDropdown) {
    if let control = colorRows.first(where: { $0.2 === sender })?.0, let value = sender.selectedValue as? Int {
      control.save(value)
      return
    }
    if sender === videoOutput || sender === libraryOutput {
      let key = sender === videoOutput ? EngineVideoOutput.preferenceKey : EngineVideoOutput.libraryKey
      UserDefaults.standard.set(sender.selectedValue as? String ?? "auto", forKey: key)
      NotificationCenter.default.post(name: EngineVideoOutput.changed, object: nil)
    } else {
      StreamSettings.update { setting in
        if sender === preset { setting.preset = preset.indexOfSelectedItem == 0 ? .auto : .custom }
        if sender === transport, let value = transport.selectedValue as? String,
           let mode = StreamSettings.Return(rawValue: value) { setting.transport = mode }
        if sender === chroma { setting.chroma = chroma.indexOfSelectedItem == 1 ? 420 : 444 }
        if sender === rate, let value = rate.selectedValue as? Int { setting.megabitsPerSecond = value }
      }
    }
    if sender === videoOutput || sender === libraryOutput || sender === transport {
      presentationCard.edit(.current)
    }
    updateStreamControls()
    onHeightChange?()
  }

  override func layout() {
    super.layout()
    let w = bounds.width
    let gap: CGFloat = 12
    routeCard.frame = NSRect(x: 0, y: 0, width: w, height: routeHeight(for: w))
    let contentWidth = max(0, w - 32)
    let stacked = w < 400
    routeTitle.frame = NSRect(x: 16, y: 12, width: contentWidth, height: 22)
    let rows = [(libraryLabel, libraryOutput)] + colorRows.map { ($0.1, $0.2) }
      + [(videoOutputLabel, videoOutput), (streamLabel, transport), (presetLabel, preset), (chromaLabel, chroma), (rateLabel, rate)]
    let step: CGFloat = stacked ? 55 : 32
    let split = 1 + colorRows.count
    let note = colorHeight(w)
    colorNote.frame = NSRect(x: 16, y: 46 + CGFloat(split) * step, width: contentWidth, height: note - 8)
    for (index, row) in rows.enumerated() {
      let y = CGFloat(index) * step + 46 + (index >= split ? note : 0)
      row.0.lineBreakMode = .byTruncatingTail
      if stacked {
        row.0.frame = NSRect(x: 16, y: y, width: contentWidth, height: 18)
        row.1.frame = NSRect(x: 16, y: y + 20, width: contentWidth, height: 26)
      } else {
        let menuWidth = min(192, floor(contentWidth * 0.48))
        row.0.frame = NSRect(x: 16, y: y, width: max(0, contentWidth - menuWidth - 10), height: 22)
        row.1.frame = NSRect(x: 16 + contentWidth - menuWidth, y: y - 3, width: menuWidth, height: 26)
      }
    }
    videoOutputNote.frame = NSRect(x: 16, y: notePosition(for: w),
      width: contentWidth, height: noteHeight(for: w))
    presentationCard.frame = NSRect(x: 0, y: routeCard.frame.maxY + gap, width: w,
      height: presentationCard.preferredHeight(for: w))
  }
}
