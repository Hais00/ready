// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore

/// Impostazioni › Registrazione. Ordinary controls: DisplayPageControls shows them on the external
/// monitor as they are.
@MainActor final class RecordingSettingsView: NSView, ReadyDialogContentSizing {
  nonisolated var maximumViewportHeight: CGFloat { 620 }
  var onChooseFolder: (() -> Void)?
  var onPermissions: (() -> Void)?

  private let defaults: UserDefaults
  private let permissions: ReadyPermissionBackend
  private var settings: RecordingSettings

  private let picture = MetalCard()
  private let quality = SettingsDropdown()
  private let codec = SettingsDropdown()
  private let rate = SettingsDropdown()
  private var menus = [(label: NSTextField, menu: SettingsDropdown)]()
  private let estimate = NSTextField(wrappingLabelWithString: "")

  private let soundCard = MetalCard()
  private let sound: MetalSettingRow
  private let consent = NSTextField(wrappingLabelWithString: "")
  private let consentButton = ReadyActionView(title: loc("Privacy e permessi"))

  private let folderCard = MetalCard()
  private let folderTitle = NSTextField(labelWithString: loc("Cartella"))
  private let folderPath = NSTextField(labelWithString: "")
  private let choose = ReadyActionView(title: loc("Cambia cartella…"))
  private let reset = ReadyActionView(title: loc("Usa Filmati"))
  private let reveal = ReadyActionView(title: loc("Mostra nel Finder"))

  init(permissions: ReadyPermissionBackend, defaults: UserDefaults = .standard) {
    self.permissions = permissions
    self.defaults = defaults
    settings = .load(from: defaults)
    sound = MetalSettingRow(title: loc("Registra il suono"),
      description: loc("Ready, i giochi e le app web. Il microfono e le altre app restano fuori."), isOn: settings.sound)
    super.init(frame: NSRect(x: 0, y: 0, width: 900, height: 420))
    func add<T: Equatable>(_ menu: SettingsDropdown, _ name: String, _ choices: [T], selected: T, title: (T) -> String,
                           change: @escaping (inout RecordingSettings, T) -> Void) {
      let label = NSTextField(labelWithString: name)
      label.font = .systemFont(ofSize: 14, weight: .semibold)
      label.textColor = .white
      label.lineBreakMode = .byTruncatingTail
      for choice in choices { menu.addOption(title(choice), value: choice) }
      menu.selectValue(selected)
      menu.setAccessibilityLabel(name)
      menu.onSelect = { [weak self, weak menu] _ in
        guard let self, let value = menu?.selectedValue as? T else { return }
        self.save { change(&$0, value) }
      }
      menus.append((label, menu))
      picture.addSubview(label)
      picture.addSubview(menu)
    }
    add(quality, loc("Qualità"), RecordingSettings.Quality.allCases, selected: settings.quality, title: \.title) { $0.quality = $1 }
    add(codec, loc("Formato video"), RecordingSettings.Codec.allCases, selected: settings.codec, title: \.title) { $0.codec = $1 }
    add(rate, loc("Fotogrammi al secondo · massimo"), RecordingSettings.frameRates, selected: settings.frameRate,
        title: { "\($0)" }) { $0.frameRate = $1 }
    for text in [estimate, consent] {
      text.font = .systemFont(ofSize: 12)
      text.textColor = ReadyControlStyle.note
      text.isSelectable = false
    }
    picture.addSubview(estimate)
    addSubview(picture)

    sound.onToggle = { [weak self] value in self?.save { $0.sound = value } }
    consentButton.onActivate = { [weak self] in self?.onPermissions?() }
    soundCard.addSubview(sound)
    soundCard.addSubview(consent)
    soundCard.addSubview(consentButton)
    addSubview(soundCard)

    folderTitle.font = .systemFont(ofSize: 14, weight: .semibold)
    folderTitle.textColor = .white
    folderPath.font = .monospacedSystemFont(ofSize: 11, weight: .regular)
    folderPath.textColor = ReadyControlStyle.note
    folderPath.lineBreakMode = .byTruncatingMiddle
    choose.onActivate = { [weak self] in self?.onChooseFolder?() }
    reset.onActivate = { [weak self] in self?.save { $0.folder = nil } }
    reveal.onActivate = { [weak self] in
      guard let folder = self?.settings.directory else { return }
      try? FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
      NSWorkspace.shared.open(folder)
    }
    for view in [folderTitle, folderPath, choose, reset, reveal] { folderCard.addSubview(view) }
    addSubview(folderCard)
    update()
  }

  required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }
  override var isFlipped: Bool { true }

  private func save(_ change: (inout RecordingSettings) -> Void) {
    settings = .load(from: defaults)
    change(&settings)
    settings.save(to: defaults)
    update()
  }

  func update() {
    let screen = WindowPictureSource.pixels(of: window?.screen ?? NSScreen.main)
    let size = settings.fileSize(width: screen.width, height: screen.height)
    let rate = min(screen.refresh, Double(settings.frameRate))
    let bytes = Int64(settings.bitsPerSecond(width: size.width, height: size.height, frameRate: rate)) / 8 * 3600
    estimate.stringValue = loc("Codifica con l’accelerazione della scheda che mostra l’immagine. A %1$@×%2$@ e %3$@ fotogrammi al secondo un’ora occupa al massimo circa %4$@.",
      "\(size.width)", "\(size.height)", "\(Int(rate))", ByteCountFormatter.string(fromByteCount: bytes, countStyle: .file))
    let missing = settings.sound && permissions.state(.systemAudio) != .authorized
    consent.isHidden = !missing
    consentButton.isHidden = !missing
    consent.stringValue = missing
      ? loc("Senza il permesso «Audio di giochi e app web» il file contiene solo il suono di Ready e dei giochi Linux. macOS lo chiede alla prima registrazione.") : ""
    folderPath.stringValue = settings.directory.path
    folderPath.toolTip = settings.directory.path
    reset.isHidden = settings.folder == nil
    needsLayout = true
    NotificationCenter.default.post(name: .readyDialogContentLayoutChanged, object: self)
  }

  override func layout() {
    super.layout()
    let width = bounds.width, inner = max(0, width - 32), stacked = width < 460
    func height(_ text: NSTextField, _ width: CGFloat) -> CGFloat {
      text.wrappedHeight(width) + 4
    }
    var y: CGFloat = 14
    for (label, menu) in menus {
      if stacked {
        label.frame = NSRect(x: 16, y: y, width: inner, height: 20)
        menu.frame = NSRect(x: 16, y: y + 24, width: inner, height: 30)
        y += 64
      } else {
        let menuWidth = min(240, inner * 0.46)
        label.frame = NSRect(x: 16, y: y + 5, width: max(0, inner - menuWidth - 12), height: 20)
        menu.frame = NSRect(x: 16 + inner - menuWidth, y: y, width: menuWidth, height: 30)
        y += 42
      }
    }
    let note = height(estimate, inner)
    estimate.frame = NSRect(x: 16, y: y, width: inner, height: note)
    picture.frame = NSRect(x: 0, y: 0, width: width, height: y + note + 12)

    sound.frame = NSRect(x: 4, y: 0, width: max(0, width - 8), height: 72)
    var soundHeight: CGFloat = 72
    if !consent.isHidden {
      let button = min(consentButton.intrinsicContentSize.width + 12, inner)
      let text = stacked ? inner : max(1, inner - button - 16)
      let lines = height(consent, text)
      consent.frame = NSRect(x: 16, y: 74, width: text, height: lines)
      consentButton.frame = stacked ? NSRect(x: 16, y: 80 + lines, width: button, height: 34)
        : NSRect(x: 16 + inner - button, y: 72, width: button, height: 34)
      soundHeight = max(74 + lines, consentButton.frame.maxY) + 14
    }
    soundCard.frame = NSRect(x: 0, y: picture.frame.maxY + 12, width: width, height: soundHeight)

    folderTitle.frame = NSRect(x: 16, y: 12, width: inner, height: 20)
    folderPath.frame = NSRect(x: 16, y: 34, width: inner, height: 16)
    var x: CGFloat = 16, row: CGFloat = 60
    for button in [choose, reveal, reset] where !button.isHidden {
      let size = min(button.intrinsicContentSize.width + 12, inner)
      if x > 16, x + size > 16 + inner { x = 16; row += 42 }
      button.frame = NSRect(x: x, y: row, width: size, height: 34)
      x += size + 8
    }
    folderCard.frame = NSRect(x: 0, y: soundCard.frame.maxY + 12, width: width, height: row + 48)

    if abs(frame.height - folderCard.frame.maxY) > 1 {
      super.setFrameSize(NSSize(width: width, height: folderCard.frame.maxY))
      NotificationCenter.default.post(name: .readyDialogContentLayoutChanged, object: self)
    }
  }
}
