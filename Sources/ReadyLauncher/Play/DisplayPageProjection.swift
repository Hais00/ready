// SPDX-License-Identifier: GPL-3.0-only
import AppKit

@MainActor
protocol DisplaySelectableRows: AnyObject {
  var displayList: (frame: CGRect, version: String, rows: [DisplayListRow], selected: Int, background: NSColor?)? { get }
  var displayListContainer: NSView? { get }
  func selectDisplayRow(_ row: Int, version: String, activate: Bool)
}

struct DisplayListRow {
  enum Kind: String, Encodable { case file, header, contact, message, cloudSave, achievement }
  let title: String
  var kind: Kind = .file
  var detail = ""
  var badge = ""
  var tint: NSColor?
  var image: NSImage?
  var icon: NSImage?
  var outgoing: Bool?
  var timestamp: String?
}

@MainActor
protocol DisplayButtonAppearance: AnyObject {
  var displayButtonColors: (fill: NSColor, text: NSColor, radius: Double) { get }
  var displayButtonBorder: NSColor? { get }
  /// While it is pointed at or focused.
  var displayButtonPicked: NSColor? { get }
}
extension DisplayButtonAppearance {
  var displayButtonPicked: NSColor? { nil }
  var displayButtonBorder: NSColor? { nil }
}

final class ReadyCheckbox: NSButton {}

struct DisplayPageProjection: Encodable {
  struct Option: Encodable, Equatable {
    let title: String
    let enabled: Bool
  }

  struct ListEntry: Encodable {
    let title: String
    let kind: DisplayListRow.Kind
    let detail: String
    let badge: String
    let tint: String
    let image: String?
    let icon: String?
    let outgoing: Bool?
    let timestamp: String?
  }

  struct Element: Encodable {
    let id: Int
    var role: String
    let x: Double
    let y: Double
    let width: Double
    let height: Double
    var title = ""
    var source: String?
    var placeholder = ""
    var text = ""
    var color = "#ffffff"
    var fill = "#00000000"
    /// The surface while the element is pointed at or focused.
    var pickedFill: String?
    var stroke = "#00000000"
    var radius: Double = 0
    var borderWidth: Double = 0
    var fontSize: Double = 14
    var bold = false
    var alignment = "left"
    var compact = false
    var wraps = false
    var enabled = true
    var value: Double = 0
    var minimum: Double = 0
    var maximum: Double = 1
    var context = ""
    var focusKey: String?
    var accessory: String?
    var emphasized: Bool?
    var verticalRow: Bool?
    var step: Double?
    var numeric: Bool?
    var maxUTF8Bytes: Int?
    var preview: DisplayPerformanceContent.OSD?
    var options = [Option]()
    var rows = [ListEntry]()
    var controller: DisplayControllerContent?
  }

  /// Part of the page to bring into view when VERSION changes.
  struct Reveal: Encodable { let y: Double, height: Double; let version: Int; var select: Int? }

  let version: String
  let title: String
  let message: String
  let width: Double
  let height: Double
  let background: String
  let elements: [Element]
  var reveal: Reveal?
}

struct DisplayPageInput: Decodable {
  let version: String
  let id: Int
  let value: Double
  let text: String?
  let activate: Bool?
  let context: String?
  let scroll: Bool?
}

/// Projects the controls of an existing AppKit page. Qt renders the local
/// geometry, while all actions run against the still-active native controls.
@MainActor
final class DisplayPageControls {
  private weak var content: NSView?
  private var title = ""
  private var message = ""
  private var background = "#00000000"
  private var version = UUID().uuidString
  private var controls = [Int: NSView]()
  private var choices = [Int: [DisplayPageProjection.Option]]()
  private var listVersions = [Int: String]()
  private var lastRecipient: UUID?
  var imageSource: ((NSImage) -> String?)?
  private(set) var performanceWidth: CGFloat?
  private(set) var compactPerformance = false
  func select(_ view: NSView?, title: String, message: String, background: NSColor? = nil) {
    if content !== view {
      version = UUID().uuidString
      controls.removeAll()
      choices.removeAll()
      listVersions.removeAll()
    }
    content = view
    self.title = title
    self.message = message
    self.background = Self.color(background, fallback: "#00000000")
  }

  func capture() -> DisplayPageProjection? {
    performanceWidth = nil
    compactPerformance = false
    guard let content else { return nil }
    content.layoutSubtreeIfNeeded()
    var elements = [DisplayPageProjection.Element]()
    var recipient: UUID?
    var targets = [Int: NSView]()
    var omitted = Set<ObjectIdentifier>()
    var capturedListVersions = [Int: String]()
    var imagePaths = [ObjectIdentifier: String]()
    func stage(_ image: NSImage) -> String? {
      let id = ObjectIdentifier(image)
      if let saved = imagePaths[id] { return saved }
      guard let path = imageSource?(image) else { return nil }
      imagePaths[id] = path
      return path
    }
    func walk(_ item: NSView) {
      guard !(item is StoreLoginContent), !item.isHiddenOrHasHiddenAncestor, item.alphaValue > 0, elements.count < 768,
        !omitted.contains(ObjectIdentifier(item)) else { return }
      if let friends = item as? ReadySocialView { recipient = friends.recipientRevision }
      if let rows = item as? DisplaySelectableRows, let list = rows.displayList {
        let frame = content.convert(list.frame, from: item)
        let y = content.isFlipped ? frame.minY : content.bounds.height - frame.maxY
        let id = elements.count
        var element = DisplayPageProjection.Element(id: id, role: "list",
          x: frame.minX, y: y, width: frame.width, height: frame.height)
        element.fill = Self.color(list.background, fallback: "#00000000")
        element.rows = list.rows.map { row in
          .init(title: row.title, kind: row.kind, detail: row.detail, badge: row.badge,
            tint: Self.color(row.tint, fallback: "#828282"), image: row.image.flatMap(stage),
            icon: row.icon.flatMap(stage), outgoing:row.outgoing, timestamp:row.timestamp)
        }
        element.value = Double(list.selected)
        element.context = list.version
        elements.append(element)
        targets[id] = item
        capturedListVersions[id] = list.version
        if let container = rows.displayListContainer { omitted.insert(ObjectIdentifier(container)) }
        item.subviews.forEach(walk)
        return
      }
      let rect = content.convert(item.bounds, from: item)
      guard rect.width >= 1, rect.height >= 1 else { return }
      let id = elements.count
      let y = content.isFlipped ? rect.minY : content.bounds.height - rect.maxY
      var painted = DisplayPageProjection.Element(id: id, role: "panel",
        x: rect.minX, y: y, width: rect.width, height: rect.height)
      painted.fill = Self.color(item.layer?.backgroundColor.flatMap(NSColor.init(cgColor:)), fallback: "#00000000")
      painted.borderWidth = Double(item.layer?.borderWidth ?? 0)
      if painted.borderWidth > 0 {
        painted.stroke = Self.color(item.layer?.borderColor.flatMap(NSColor.init(cgColor:)), fallback: "#00000000")
      }
      painted.radius = Double(item.layer?.cornerRadius ?? 0)

      let role: String
      var actionable = false
      if let avatar = item as? ReadySocialAvatarView {
        painted.role = "socialAvatar"
        painted.title = avatar.initial
        painted.source = avatar.image.flatMap(stage)
        painted.color = Self.color(avatar.statusColor, fallback:"#00000000")
        elements.append(painted)
        return
      } else if let picker = item as? PerformanceCustomizeView {
        picker.projectedSubviews.forEach(walk)
        return
      } else if let preview = item as? PerformancePickerPreviewView {
        painted.role = "performancePreview"
        painted.preview = preview.projectedOverlay
        elements.append(painted)
        return
      } else if item is PerformanceWidgetView || item is SessionMetricsView {
        performanceWidth = rect.width
        compactPerformance = item is SessionMetricsView
        painted.role = "performance"
        elements.append(painted)
        item.subviews.forEach(walk)
        return
      } else if let preview = item as? ControllerPreviewView, preview.drawnByDisplay {
        painted.role = "controller"
        painted.controller = DisplayControllerContent(preview)
        elements.append(painted)
        return
      } else if let maps = item as? ControllerMapPair, maps.drawnByDisplay {
        painted.role = "controllerMaps"
        painted.controller = DisplayControllerContent(maps)
        elements.append(painted)
        return
      } else if item is StoreAccountCardView {
        painted.role = "card"
        elements.append(painted)
        targets[id] = item
        item.subviews.forEach(walk)
        return
      } else if let toggle = item as? MetalToggleSwitch {
        role = "toggle"
        painted.value = toggle.isOn ? 1 : 0
        painted.enabled = toggle.isEnabled
        let track = toggle.displayTrack
        painted.fill = Self.color(track.fill, fallback: "#00000000")
        painted.stroke = Self.color(track.border, fallback: "#00000000")
        painted.borderWidth = 1
        actionable = true
      } else if let toggle = item as? NSSwitch {
        role = "toggle"
        painted.value = toggle.state == .on ? 1 : 0
        painted.enabled = toggle.isEnabled
        actionable = true
      } else if let slider = item as? SettingsSlider {
        role = "slider"
        painted.context = "performanceSlider"
        painted.value = slider.doubleValue
        painted.minimum = slider.minValue
        painted.maximum = slider.maxValue
        painted.step = slider.step
        painted.enabled = slider.isEnabled
        actionable = true
      } else if let slider = item as? NSSlider {
        role = "slider"
        painted.value = slider.doubleValue
        painted.minimum = slider.minValue
        painted.maximum = slider.maxValue
        painted.enabled = slider.isEnabled
        actionable = true
      } else if let segments = item as? NSSegmentedControl {
        role = "segments"
        painted.value = Double(segments.selectedSegment)
        painted.options = (0..<segments.segmentCount).map {
          .init(title: segments.label(forSegment: $0) ?? "", enabled: segments.isEnabled(forSegment: $0))
        }
        painted.enabled = segments.isEnabled
        actionable = true
      } else if let popup = item as? MetalDropdownButton {
        role = "menu"
        painted.title = popup.titleOfSelectedItem ?? ""
        painted.options = popup.items.map { .init(title: $0, enabled: true) }
        painted.value = Double(popup.selectedIndex)
        painted.enabled = popup.isEnabled
        let appearance = popup.displayAppearance
        painted.alignment = "left"
        painted.fill = Self.color(appearance.fill, fallback: "#00000000")
        painted.stroke = Self.color(appearance.border, fallback: "#00000000")
        painted.borderWidth = 1
        painted.radius = Double(ReadyControlStyle.radius)
        painted.bold = true
        painted.fontSize = 13
        actionable = true
      } else if let field = item as? GPUProfileNameField {
        role = "input"
        painted.context = "gpuProfileName"
        painted.focusKey = field.identifier?.rawValue
        painted.title = field.title
        painted.placeholder = field.title
        painted.text = field.value
        painted.enabled = field.isEnabled
        let look = ReadyControlStyle.look(field.role)
        painted.fill = Self.color(look.fill, fallback: "#00000000")
        painted.color = Self.color(look.text, fallback: "#ffffff")
        painted.stroke = Self.color(look.border, fallback: "#00000000")
        painted.radius = Double(field.cornerRadius)
        painted.borderWidth = 1
        actionable = true
      } else if let button = item as? ReadyActionView {
        role = "button"
        painted.title = button.title
        painted.enabled = button.isEnabled
        let look = ReadyControlStyle.look(button.role)
        painted.pickedFill = Self.color(ReadyControlStyle.look(button.role, picked: true).fill, fallback: "#00000000")
        painted.alignment = "center"
        painted.fill = Self.color(look.fill, fallback: "#00000000")
        painted.color = Self.color(look.text, fallback: "#ffffff")
        painted.stroke = Self.color(look.border, fallback: "#00000000")
        painted.borderWidth = 1
        painted.radius = Double(button.cornerRadius)
        painted.bold = true
        actionable = true
      } else if let popup = item as? NSPopUpButton {
        role = "menu"
        painted.title = popup.titleOfSelectedItem ?? ""
        painted.options = popup.itemArray.map { .init(title: $0.title, enabled: $0.isEnabled) }
        painted.value = Double(popup.indexOfSelectedItem)
        painted.enabled = popup.isEnabled
        painted.compact = popup.controlSize == .small || popup.controlSize == .mini
        Self.applyFont(popup.font, to: &painted)
        actionable = true
      } else if let button = item as? PerformancePickerButton {
        role = "performancePicker"
        painted.title = button.title
        painted.color = Self.graphicsColor(button.tint)
        painted.fill = Self.graphicsColor(button.fillColor)
        painted.stroke = Self.graphicsColor(button.strokeColor)
        painted.radius = button.radius
        painted.borderWidth = 1
        painted.fontSize = button.fontSize
        painted.enabled = button.isEnabled
        painted.bold = true
        painted.alignment = button.centered ? "center" : "left"
        painted.accessory = button.accessory
        painted.emphasized = button.emphasized
        painted.focusKey = button.identifier?.rawValue
        if button.menuExpanded { painted.context = "performanceMenuOpen" }
        actionable = true
      } else if let slider = item as? PerformancePickerSlider {
        role = "slider"
        painted.context = "performanceSlider"
        painted.value = slider.doubleValue
        painted.minimum = slider.minValue
        painted.maximum = slider.maxValue
        painted.step = slider.step
        painted.enabled = slider.isEnabled
        actionable = true
      } else if let field = item as? PerformancePickerNumberField {
        role = "input"
        painted.numeric = true
        painted.text = field.displayedValue
        painted.enabled = field.isEnabled
        painted.fontSize = 12
        painted.alignment = "right"
        painted.fill = Self.graphicsColor(PerformancePickerStyle.fill)
        painted.color = Self.graphicsColor(PerformancePickerStyle.label)
        painted.stroke = Self.graphicsColor(PerformancePickerStyle.stroke)
        painted.radius = Double(ReadyControlStyle.radius)
        painted.borderWidth = 1
        actionable = true
      } else if let label = item as? PerformancePickerLabel {
        role = "label"
        painted.context = "performanceLabel"
        painted.title = label.stringValue
        painted.color = Self.graphicsColor(label.textColor)
        painted.fontSize = label.style.size
        painted.bold = label.style.weight != .normal
        painted.wraps = label.wraps
      } else if let button = item as? NSButton {
        role = button is ReadyCheckbox ? "checkbox" : "button"
        painted.title = button.title
        painted.enabled = button.isEnabled
        painted.value = button.state == .on ? 1 : 0
        painted.alignment = button is ReadyCheckbox || button.alignment == .left ? "left" : "center"
        actionable = true
        Self.applyFont(button.font, to: &painted)
        if let styled = button as? DisplayButtonAppearance {
          let colors = styled.displayButtonColors
          painted.fill = Self.color(colors.fill, fallback: "#00000000")
          painted.pickedFill = styled.displayButtonPicked.map { Self.color($0, fallback: "#00000000") }
          painted.color = Self.color(colors.text, fallback: "#ffffff")
          painted.radius = colors.radius
          painted.bold = true
          if let border = styled.displayButtonBorder {
            painted.stroke = Self.color(border, fallback: "#00000000")
            painted.borderWidth = 1
          }
        } else if button.attributedTitle.length > 0,
          let styledTitle = button.attributedTitle.attribute(.foregroundColor, at: 0, effectiveRange: nil) as? NSColor {
          painted.color = Self.color(styledTitle, fallback: "#ffffff")
        }
      } else if let curve = item as? CurveEditorView {
        guard let picture = curve.displayPicture.flatMap(stage) else { return }
        role = "image"
        painted.source = picture
      } else if let icon = item as? NSImageView, let image = icon.image,
        let imageSource = stage(image) {
        role = "image"
        painted.source = imageSource
      } else if let field = item as? NSTextField, field.isEditable {
        let secure = field is NSSecureTextField
        role = secure ? "password" : "input"
        painted.placeholder = field.placeholderString ?? ""
        painted.text = secure ? "" : field.stringValue
        if field.identifier == ReadySocialView.chatDraftIdentifier {
          painted.maxUTF8Bytes = ReadySocialCoordinator.steamMessageByteLimit
        }
        painted.alignment = Self.alignment(field.alignment)
        painted.compact = field.controlSize == .small || field.controlSize == .mini
        if field is MetalTextField || field is MetalSecureField {
          painted.fill = Self.color(ReadyControlStyle.fill, fallback: "#00000000")
          painted.borderWidth = 1
          painted.stroke = Self.color(ReadyControlStyle.border, fallback: "#00000000")
          painted.radius = Double(field.layer?.cornerRadius ?? ReadyControlStyle.radius)
        } else if field.drawsBackground {
          painted.fill = Self.color(field.backgroundColor, fallback: "#161616")
        }
        painted.enabled = field.isEnabled
        painted.color = Self.color(field.textColor, fallback: "#ffffff")
        actionable = true
        Self.applyFont(field.font, to: &painted)
      } else if let label = item as? NSTextField {
        role = "label"
        painted.title = label.stringValue
        painted.alignment = Self.alignment(label.alignment)
        if label.identifier == ControllerCalibrationPanel.progressIdentifier { painted.context = "controllerProgress" }
        painted.wraps = label.lineBreakMode == .byWordWrapping || label.lineBreakMode == .byCharWrapping
        painted.color = Self.color(label.textColor, fallback: "#ffffff")
        Self.applyFont(label.font, to: &painted)
      } else if let progress = item as? NSProgressIndicator, progress.maxValue > progress.minValue {
        role = "progress"
        painted.value = (progress.doubleValue - progress.minValue) / (progress.maxValue - progress.minValue)
      } else {
        if painted.fill != "#00000000" || painted.stroke != "#00000000" { elements.append(painted) }
        item.subviews.forEach(walk)
        return
      }
      if let key = item.identifier?.rawValue, key.hasPrefix("social."), actionable {
        painted.context = key
        if let tab = item as? SocialTabButton { painted.bold = tab.chosen }
      } else if let key = item.identifier?.rawValue, key.hasPrefix("game.session."), actionable {
        painted.context = key
      } else if let focusKey = item.identifier?.rawValue, focusKey == "gpu.profile.rename" {
        painted.focusKey = focusKey
      } else if item.identifier?.rawValue == "gpu.profile.rename.cancel" {
        painted.context = "gpuProfileRenameCancel"
      }
      if actionable, item.superview is ReadyListDocument, (item as? any ReadyListItem)?.isVerticalRow == true {
        painted.verticalRow = true
      }
      painted.role = role
      let swatch = (item as? ReadyActionView)?.swatch
      if swatch != nil { painted.alignment = "right" }
      elements.append(painted)
      if actionable { targets[id] = item }
      if let swatch {
        var dot = DisplayPageProjection.Element(id: elements.count, role: "panel",
          x: rect.minX + 11, y: y + rect.height / 2 - 7, width: 14, height: 14)
        dot.fill = Self.color(swatch, fallback: "#00000000")
        dot.stroke = "#80ffffff"
        dot.borderWidth = 1
        dot.radius = 7
        elements.append(dot)
      }
    }
    content.effectiveAppearance.performAsCurrentDrawingAppearance { walk(content) }
    let updatedChoices = Dictionary(uniqueKeysWithValues:
      elements.filter { $0.role == "menu" || $0.role == "segments" }.map { ($0.id, $0.options) })
    // A delayed edit or action from the former conversation must never
    // target the same reused controls for a different friend.
    if lastRecipient != recipient || controls.mapValues(ObjectIdentifier.init) != targets.mapValues(ObjectIdentifier.init)
      || choices != updatedChoices {
      version = UUID().uuidString
    }
    lastRecipient = recipient
    controls = targets
    choices = updatedChoices
    listVersions = capturedListVersions
    return DisplayPageProjection(version: version, title: title, message: message,
      width: content.bounds.width, height: content.bounds.height, background: background, elements: elements)
  }

  func invoke(_ input: DisplayPageInput) {
    guard input.version == version, let content, content.window != nil, let control = controls[input.id],
      control === content || control.isDescendant(of: content), !control.isHiddenOrHasHiddenAncestor else { return }
    if let lastRecipient, !(control is DisplaySelectableRows) {
      let friends = (content as? ReadySocialView) ?? content.subviews.compactMap { $0 as? ReadySocialView }.first
      guard friends?.recipientRevision == lastRecipient else { return }
    }
    if let card = control as? StoreAccountCardView {
      card.onSelect?()
    } else if let button = control as? PerformancePickerButton {
      button.activate()
    } else if let slider = control as? PerformancePickerSlider {
      slider.setValue(input.value)
    } else if let field = control as? GPUProfileNameField, let text = input.text {
      field.updateFromProjection(text, commit: input.activate == true)
    } else if let field = control as? PerformancePickerNumberField, let text = input.text {
      field.updateFromProjection(text, commit: input.activate == true)
    } else if let list = control as? DisplaySelectableRows, let context = input.context,
      context == listVersions[input.id], input.value.isFinite {
      if input.scroll == true, (0...1).contains(input.value),
        let scroll = list.displayListContainer as? NSScrollView, let document = scroll.documentView {
        let clip = scroll.contentView
        let offset = max(0, document.bounds.height - clip.bounds.height) * input.value
        let position = clip.constrainBoundsRect(CGRect(origin: NSPoint(x: clip.bounds.minX, y: offset), size: clip.bounds.size)).origin
        clip.scroll(to: position)
        scroll.reflectScrolledClipView(clip)
      } else if input.scroll != true, (0..<10_000_000).contains(input.value), input.value.rounded() == input.value {
        list.selectDisplayRow(Int(input.value), version: context, activate: input.activate == true)
      }
    } else if let field = control as? NSTextField, field.isEditable, field.isEnabled,
      let text = input.text, text.utf8.count <= (field.identifier == ReadySocialView.chatDraftIdentifier
        ? ReadySocialCoordinator.steamMessageByteLimit : 1024) {
      if field.stringValue != text {
        field.stringValue = text
        let notification = Notification(name: NSControl.textDidChangeNotification, object: field)
        field.delegate?.controlTextDidChange?(notification)
      }
      if input.activate == true, let action = field.action { _ = field.sendAction(action, to: field.target) }
    } else if let toggle = control as? MetalToggleSwitch, toggle.isEnabled {
      toggle.isOn.toggle()
    } else if let toggle = control as? NSSwitch, toggle.isEnabled {
      toggle.state = toggle.state == .on ? .off : .on
      if let action = toggle.action { _ = toggle.sendAction(action, to: toggle.target) }
    } else if let slider = control as? SettingsSlider {
      slider.setValue(input.value)
    } else if let slider = control as? NSSlider, slider.isEnabled, input.value.isFinite {
      slider.doubleValue = min(slider.maxValue, max(slider.minValue, input.value))
      if let action = slider.action { _ = slider.sendAction(action, to: slider.target) }
    } else if let segments = control as? NSSegmentedControl, segments.isEnabled,
      input.value.isFinite, input.value >= 0, input.value < Double(segments.segmentCount),
      input.value.rounded() == input.value {
      let index = Int(input.value)
      guard segments.isEnabled(forSegment: index) else { return }
      segments.selectedSegment = index
      if let action = segments.action { _ = segments.sendAction(action, to: segments.target) }
    } else if let popup = control as? MetalDropdownButton, popup.isEnabled,
      input.value.isFinite, input.value >= 0, input.value < Double(popup.items.count),
      input.value.rounded() == input.value {
      popup.activateItem(at: Int(input.value))
    } else if let popup = control as? NSPopUpButton, popup.isEnabled,
      input.value.isFinite, input.value >= 0, input.value < Double(popup.numberOfItems),
      input.value.rounded() == input.value {
      let index = Int(input.value)
      guard popup.item(at: index)?.isEnabled == true else { return }
      popup.selectItem(at: index)
      if let action = popup.action { _ = popup.sendAction(action, to: popup.target) }
    } else if let button = control as? ReadyActionView {
      button.activate()
    } else if let button = control as? NSButton, !(button is NSPopUpButton), button.isEnabled {
      button.performClick(nil)
    }
  }

  private static func applyFont(_ font: NSFont?, to element: inout DisplayPageProjection.Element) {
    guard let font else { return }
    element.fontSize = font.pointSize
    element.bold = NSFontManager.shared.traits(of: font).contains(.boldFontMask)
      || font.fontName.localizedCaseInsensitiveContains("semibold")
  }

  private static func alignment(_ alignment: NSTextAlignment) -> String {
    switch alignment {
    case .center: return "center"
    case .right: return "right"
    default: return "left"
    }
  }

  private static func color(_ color: NSColor?, fallback: String) -> String {
    guard let color = color?.usingColorSpace(.sRGB) else { return fallback }
    let components = [color.alphaComponent, color.redComponent, color.greenComponent, color.blueComponent]
    return "#" + components.map { String(format: "%02x", Int((min(1, max(0, $0)) * 255).rounded())) }.joined()
  }

  private static func graphicsColor(_ color: CGColor) -> String {
    Self.color(NSColor(cgColor: color), fallback: "#00000000")
  }
}
