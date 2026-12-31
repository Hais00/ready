// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore

@MainActor
final class ReadyAddFriendView: NSView, ReadyDialogContentSizing, ReadyPageTransparentContent, @preconcurrency ReadyPageViewportFillingContent {
  nonisolated var maximumViewportHeight: CGFloat { 1600 }
  var minimumPageHeight: CGFloat { bounds.width >= 660 ? 322 : 665 }

  let steamModel: ReadySocialCoordinator?
  let epicModel: ReadySocialCoordinator?
  var onDisplayProjectionChanged: (() -> Void)?

  private let steamSection = NSView()
  private let steamLogo = NSImageView()
  private let steamBadge = NSTextField(labelWithString: "")
  private let steamTitle = NSTextField(labelWithString: "Steam")
  private let steamDesc = NSTextField(wrappingLabelWithString: loc("Puoi aggiungere amici tramite il loro Codice Amico a 8-10 cifre o lo SteamID64."))
  private let steamCodeLabel = NSTextField(wrappingLabelWithString: "")
  private let steamCopyButton = PopupButton(title: loc("Copia il tuo codice"), style: .normal)
  private let steamInputField = SocialInputField()
  private let steamSendButton = PopupButton(title: loc("Invia richiesta Steam"), style: .primary)
  private let steamStatusLabel = NSTextField(wrappingLabelWithString: "")

  private let epicSection = NSView()
  private let epicLogo = NSImageView()
  private let epicBadge = NSTextField(labelWithString: "")
  private let epicTitle = NSTextField(labelWithString: "Epic Games")
  private let epicDesc = NSTextField(wrappingLabelWithString: loc("Puoi aggiungere amici tramite il loro Nome Utente Epic Games o il loro ID account."))
  private let epicAccountLabel = NSTextField(wrappingLabelWithString: "")
  private let epicInputField = SocialInputField()
  private let epicSendButton = PopupButton(title: loc("Invia richiesta Epic"), style: .primary)
  private let epicStatusLabel = NSTextField(wrappingLabelWithString: "")
  private let divider = NSView()

  init(steamModel: ReadySocialCoordinator?, epicModel: ReadySocialCoordinator? = nil) {
    self.steamModel = steamModel
    self.epicModel = epicModel
    super.init(frame: NSRect(x: 0, y: 0, width: 920, height: 322))
    wantsLayer = true

    steamLogo.image = PlatformLogos.steamIcon
    epicLogo.image = PlatformLogos.epicIcon
    for logo in [steamLogo, epicLogo] {
      logo.imageScaling = .scaleProportionallyUpOrDown
      logo.contentTintColor = .white
    }

    for title in [steamTitle, epicTitle] {
      title.font = .systemFont(ofSize: 23, weight: .semibold)
      title.textColor = .white
      title.lineBreakMode = .byTruncatingTail
    }

    for label in [steamBadge, epicBadge, steamDesc, epicDesc, steamCodeLabel, epicAccountLabel, steamStatusLabel, epicStatusLabel] {
      label.font = .systemFont(ofSize: 13)
      label.textColor = .white.withAlphaComponent(0.76)
      label.maximumNumberOfLines = 3
    }
    for badge in [steamBadge, epicBadge] {
      badge.maximumNumberOfLines = 1
      badge.lineBreakMode = .byTruncatingTail
    }

    steamInputField.placeholderString = loc("Codice amico (es. 12345678) o SteamID64")
    epicInputField.placeholderString = loc("Nome visualizzato Epic o ID account")

    for (field, button, action) in [
      (steamInputField, steamSendButton, #selector(sendSteamRequest)),
      (epicInputField, epicSendButton, #selector(sendEpicRequest)),
    ] {
      field.target = self
      field.action = action
      field.setAccessibilityLabel(field.placeholderString)
      button.target = self
      button.action = action
    }

    steamCopyButton.target = self
    steamCopyButton.action = #selector(copySteamCode)

    for view in [steamLogo, steamTitle, steamBadge, steamDesc, steamCodeLabel, steamCopyButton,
      steamInputField, steamSendButton, steamStatusLabel] as [NSView] {
      steamSection.addSubview(view)
    }
    for view in [epicLogo, epicTitle, epicBadge, epicDesc, epicAccountLabel, epicInputField,
      epicSendButton, epicStatusLabel] as [NSView] {
      epicSection.addSubview(view)
    }
    addSubview(steamSection)
    addSubview(epicSection)

    divider.wantsLayer = true
    divider.layer?.backgroundColor = NSColor.white.withAlphaComponent(0.17).cgColor
    addSubview(divider)

    update()
  }

  required init?(coder: NSCoder) { fatalError("init(coder:) not implemented") }
  override var isFlipped: Bool { true }

  private func showStatus(_ text: String, in label: NSTextField, emphasized: Bool = false) {
    label.stringValue = text
    label.toolTip = text
    label.textColor = .white.withAlphaComponent(emphasized ? 1 : 0.76)
    onDisplayProjectionChanged?()
  }

  @objc private func copySteamCode() {
    guard let steamIDStr = steamModel?.network.state.steamID, let steamID = UInt64(steamIDStr) else { return }
    let friendCode = UInt32(steamID & 0xFFFFFFFF)
    NSPasteboard.general.clearContents()
    NSPasteboard.general.setString(String(friendCode), forType: .string)
    showStatus(loc("✓ Codice amico copiato negli appunti: %1$@", "\(friendCode)"), in: steamStatusLabel, emphasized: true)
  }

  @objc private func sendSteamRequest() {
    let raw = steamInputField.stringValue.trimmingCharacters(in: .whitespacesAndNewlines)
    guard !raw.isEmpty else {
      showStatus(loc("Inserisci un codice amico o uno SteamID valido."), in: steamStatusLabel, emphasized: true)
      return
    }
    guard steamModel?.network.state.online == true else {
      showStatus(loc("Non sei connesso a Steam. Verifica l'accesso in Impostazioni → Account."), in: steamStatusLabel, emphasized: true)
      return
    }
    let id: String
    if let friendCode = UInt32(raw) {
      id = String(UInt64(friendCode) + 76561197960265728)
    } else {
      id = raw
    }
    showStatus(loc("Invio della richiesta a Steam…"), in: steamStatusLabel)
    steamModel?.friendAction("add_friend", friend: id) { [weak self] event in
      guard let self else { return }
      if event["type"] as? String == "result" {
        let confirmed = event["serverAcknowledged"] as? Bool == true
        if (confirmed || event["requestSent"] as? Bool == true),
          self.steamInputField.stringValue.trimmingCharacters(in: .whitespacesAndNewlines) == raw {
          self.steamInputField.stringValue = ""
        }
        self.showStatus(self.steamModel?.notice ?? loc("Operazione non confermata da Steam."),
          in: self.steamStatusLabel, emphasized: confirmed)
      } else {
        self.showStatus(ReadySocialData.error(event, operation: "add_friend"), in: self.steamStatusLabel, emphasized: true)
      }
    }
  }

  @objc private func sendEpicRequest() {
    let raw = epicInputField.stringValue.trimmingCharacters(in: .whitespacesAndNewlines)
    guard !raw.isEmpty else {
      showStatus(loc("Inserisci un nome visualizzato Epic o un ID account valido."), in: epicStatusLabel, emphasized: true)
      return
    }
    guard epicModel?.network.state.online == true else {
      showStatus(loc("Non sei connesso a Epic Games. Verifica l'accesso in Impostazioni → Account."), in: epicStatusLabel, emphasized: true)
      return
    }
    showStatus(loc("Invio della richiesta a Epic Games…"), in: epicStatusLabel)
    epicModel?.friendAction("add_friend", friend: raw) { [weak self] event in
      guard let self else { return }
      if event["type"] as? String == "result", event["serverAcknowledged"] as? Bool == true {
        if self.epicInputField.stringValue.trimmingCharacters(in: .whitespacesAndNewlines) == raw {
          self.epicInputField.stringValue = ""
        }
        self.showStatus(loc("Epic Games ha confermato la richiesta di amicizia."), in: self.epicStatusLabel, emphasized: true)
      } else {
        self.showStatus(ReadySocialData.error(event, operation: "add_friend", store: .epic), in: self.epicStatusLabel, emphasized: true)
      }
    }
  }

  func update() {
    let steamState = steamModel?.network.state
    let steamOnline = steamState?.online == true
    steamBadge.stringValue = steamOnline ? loc("● Connesso") : loc("○ Non connesso")
    if let steamState, steamOnline {
      if let steamID = UInt64(steamState.steamID) {
        let code = UInt32(steamID & 0xFFFFFFFF)
        steamCodeLabel.stringValue = loc("Il tuo Codice Amico Steam è: %1$@", "\(code)")
        steamCopyButton.isHidden = false
      } else {
        let name = steamState.displayName.isEmpty ? "Steam" : steamState.displayName
        steamCodeLabel.stringValue = loc("Connesso a Steam come %1$@", name)
        steamCopyButton.isHidden = true
      }
    } else {
      steamCodeLabel.stringValue = loc("Accedi a Steam per abilitare l'invio delle richieste.")
      steamCopyButton.isHidden = true
    }

    let epicState = epicModel?.network.state
    let epicOnline = epicState?.online == true
    epicBadge.stringValue = epicOnline ? loc("● Connesso") : loc("○ Non connesso")
    if let epicState, epicOnline {
      let name = epicState.displayName.isEmpty ? "Epic Games" : epicState.displayName
      epicAccountLabel.stringValue = loc("Il tuo account Epic Games è: %1$@", name)
    } else {
      epicAccountLabel.stringValue = loc("Accedi a Epic Games per abilitare l'invio delle richieste.")
    }

    steamSendButton.isEnabled = steamOnline
    epicSendButton.isEnabled = epicOnline

    for label in [steamBadge, epicBadge, steamCodeLabel, epicAccountLabel] {
      label.toolTip = label.stringValue
    }
    needsLayout = true
    onDisplayProjectionChanged?()
  }

  override func layout() {
    super.layout()
    let width = bounds.width
    let sectionHeight: CGFloat = 322
    if width >= 660 {
      let gap: CGFloat = 52
      let sectionWidth = (width - gap) / 2
      steamSection.frame = NSRect(x: 0, y: 0, width: sectionWidth, height: sectionHeight)
      epicSection.frame = NSRect(x: sectionWidth + gap, y: 0, width: sectionWidth, height: sectionHeight)
      divider.frame = NSRect(x: floor(width / 2), y: 0, width: 1, height: 272)
    } else {
      steamSection.frame = NSRect(x: 0, y: 0, width: width, height: sectionHeight)
      epicSection.frame = NSRect(x: 0, y: sectionHeight + 20, width: width, height: sectionHeight)
      divider.frame = NSRect(x: 0, y: sectionHeight + 4, width: width, height: 1)
    }
    layoutSection(steamSection, logo: steamLogo, title: steamTitle, badge: steamBadge, description: steamDesc,
      account: steamCodeLabel, copy: steamCopyButton, input: steamInputField, send: steamSendButton, status: steamStatusLabel)
    layoutSection(epicSection, logo: epicLogo, title: epicTitle, badge: epicBadge, description: epicDesc,
      account: epicAccountLabel, copy: nil, input: epicInputField, send: epicSendButton, status: epicStatusLabel)
  }

  private func layoutSection(_ section: NSView, logo: NSImageView, title: NSTextField, badge: NSTextField,
    description: NSTextField, account: NSTextField, copy: PopupButton?, input: MetalTextField,
    send: PopupButton, status: NSTextField
  ) {
    let width = section.bounds.width
    let height = section.bounds.height
    func rect(_ x: CGFloat, _ y: CGFloat, _ width: CGFloat, _ itemHeight: CGFloat) -> NSRect {
      NSRect(x: x, y: height - y - itemHeight, width: max(0, width), height: itemHeight)
    }

    logo.frame = rect(0, 3, 25, 25)
    title.frame = rect(37, 0, width - 37, 31)
    badge.frame = rect(0, 38, width, 18)
    description.frame = rect(0, 68, width, 48)

    if let copy, !copy.isHidden {
      let copyWidth = min(floor(width * 0.48), max(130, ceil(copy.intrinsicContentSize.width) + 22))
      account.frame = rect(0, 123, width - copyWidth - 10, 48)
      copy.frame = rect(width - copyWidth, 126, copyWidth, 32)
    } else {
      account.frame = rect(0, 123, width, 48)
    }

    input.frame = rect(0, 178, width, 38)
    send.frame = rect(0, 228, min(width, max(166, ceil(send.intrinsicContentSize.width) + 24)), 36)
    status.frame = rect(0, 275, width, 47)
  }
}
