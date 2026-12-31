// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore

struct DisplayPreferenceRow: Encodable {
  let id: String
  let title: String
  let description: String
  let enabled: Bool
}

struct DisplayPreferencesContent: Encodable {
  let rows: [DisplayPreferenceRow]
}

// MARK: - Metal-Themed Preferences View (No Aqua Checkboxes/Controls)
@MainActor
class ReadyPreferencesView: NSView, ReadyDialogContentSizing {
  nonisolated var maximumViewportHeight: CGFloat { 460 }

  var onDownloadsChange: ((Bool) -> Void)?

  private let showsLanguage: Bool

  private let cardDownloads = MetalCard()
  private let rowDownloads = MetalSettingRow(
    title: loc("Metti in pausa i download durante il gioco"),
    description: loc("I trasferimenti attivi riprendono alla chiusura del gioco; le pause manuali e le code vengono sempre rispettate.")
  )

  // The interface language: macOS's, or one of Ready's. The interface is built in one language,
  // so a change applies at the next start (Localization.current).
  private let cardLanguage = MetalCard()
  private let languageTitle = NSTextField(labelWithString: loc("Lingua"))
  private let languageDesc = NSTextField(wrappingLabelWithString: loc("La lingua dell’interfaccia di ready. Il cambio si applica al prossimo avvio."))
  private let languagePopup = MetalDropdownButton()

  init(downloadsEnabled: Bool, showsLanguage: Bool = true) {
    self.showsLanguage = showsLanguage
    super.init(frame: NSRect(x: 0, y: 0, width: 680, height: showsLanguage ? 164 : 72))
    wantsLayer = true

    if showsLanguage {
      languageTitle.font = .systemFont(ofSize: 14, weight: .bold)
      languageTitle.textColor = .white
      languageTitle.isSelectable = false
      languageDesc.font = .systemFont(ofSize: 11, weight: .regular)
      languageDesc.textColor = ReadyControlStyle.note
      languageDesc.isSelectable = false
      let system = Localization.systemLanguage().nativeName
      languagePopup.addItems(withTitles: [loc("Lingua del sistema (%1$@)", system)] + ReadyLanguage.allCases.map(\.nativeName))
      languagePopup.selectItem(at: Localization.chosen.flatMap { ReadyLanguage.allCases.firstIndex(of: $0) }.map { $0 + 1 } ?? 0)
      languagePopup.onSelect = { [weak self] index in
        Localization.chosen = index == 0 ? nil : ReadyLanguage.allCases[index - 1]
        let next = Localization.chosen ?? Localization.systemLanguage()
        self?.languageDesc.stringValue = next == Localization.current
          ? loc("La lingua dell’interfaccia di ready. Il cambio si applica al prossimo avvio.")
          : loc("Riavvia ready per passare a %1$@.", next.nativeName)
      }
      cardLanguage.addSubview(languageTitle)
      cardLanguage.addSubview(languageDesc)
      cardLanguage.addSubview(languagePopup)
      addSubview(cardLanguage)
    }

    // Downloads Card
    rowDownloads.toggle.isOn = downloadsEnabled
    rowDownloads.onToggle = { [weak self] enabled in
      self?.onDownloadsChange?(enabled)
    }
    cardDownloads.addSubview(rowDownloads)
    addSubview(cardDownloads)
  }

  required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }
  override var isFlipped: Bool { true }

  private var displayRows: [(String, MetalSettingRow)] {
    [("downloads", rowDownloads)]
  }

  var displayContent: DisplayPreferencesContent {
    DisplayPreferencesContent(rows: displayRows.map { id, row in
        DisplayPreferenceRow(id: id, title: row.titleLabel.stringValue,
          description: row.descLabel.stringValue, enabled: row.toggle.isOn)
      })
  }

  func toggleFromDisplay(_ id: String) {
    guard let row = displayRows.first(where: { $0.0 == id })?.1 else { return }
    row.toggle.isOn.toggle()
  }

  func setDownloadsEnabled(_ enabled: Bool) {
    rowDownloads.onToggle=nil
    rowDownloads.toggle.setOn(enabled)
    rowDownloads.onToggle={ [weak self] value in self?.onDownloadsChange?(value) }
  }

  override func layout() {
    super.layout()
    let w = bounds.width
    let gap: CGFloat = 10
    var currentY: CGFloat = 0

    if showsLanguage {
      let stacked = w < 580
      let languageH: CGFloat = stacked ? 114 : 72
      let menuWidth = stacked ? max(0,w-28) : min(306, max(260, w * 0.37))
      let textWidth = max(0,w - (stacked ? 28 : menuWidth + 46))
      cardLanguage.frame = NSRect(x:0, y:currentY, width:w, height:languageH)
      languageTitle.frame = NSRect(x:14, y:12, width:textWidth, height:20)
      languageDesc.frame = NSRect(x:14, y:34, width:textWidth, height:32)
      languagePopup.frame = NSRect(x:w - 14 - menuWidth, y:stacked ? 70 : 21, width:menuWidth, height:30)
      currentY += languageH + gap
    }

    let rowH: CGFloat = 72
    cardDownloads.frame = NSRect(x: 0, y: currentY, width: w, height: rowH)
    rowDownloads.frame = cardDownloads.bounds
    currentY += rowH + gap

    if abs(currentY - frame.height) > 1 {
      super.setFrameSize(NSSize(width: w, height: currentY))
      NotificationCenter.default.post(name: .readyDialogContentLayoutChanged, object: self)
    }
  }
}

// MARK: - Download Settings View Subclass
@MainActor
final class ReadyDownloadSettingsView: ReadyPreferencesView {
  var onChange: ((Bool) -> Void)? {
    get { onDownloadsChange }
    set { onDownloadsChange = newValue }
  }
  init(enabled: Bool) {
    super.init(downloadsEnabled: enabled, showsLanguage: false)
  }
  required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }
  func setEnabled(_ enabled: Bool) { setDownloadsEnabled(enabled) }
}
