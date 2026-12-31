// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore

/// Shortcuts to the same factor used by Screen. Density and fitting stay in InterfaceScale.
enum ReadySizePreset: CaseIterable {
  case small, medium, large

  var factor: Double {
    switch self {
    case .small: return 0.9
    case .medium: return 1
    case .large: return 1.25
    }
  }

  var title: String {
    switch self {
    case .small: return loc("Piccola")
    case .medium: return loc("Media")
    case .large: return loc("Grande")
    }
  }
}

@MainActor private final class InterfaceChoice: ReadyActionView {
  private let color: NSColor?
  var chosen = false {
    didSet {
      guard chosen != oldValue else { return }
      setAccessibilitySelected(chosen)
      needsDisplay = true
    }
  }
  override var role: ReadyDialogRole { chosen ? .primary : .normal }
  override var swatch: NSColor? { color }
  init(_ label: String, color: NSColor? = nil, choose: @escaping () -> Void) {
    self.color = color
    super.init(title:label)
    onActivate = choose
    setAccessibilitySelected(false)
  }
  required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }

  override func drawContent(_ context: CGContext) {
    guard let color else { super.drawContent(context); return }
    let dot = CGRect(x:11,y:bounds.midY-7,width:14,height:14)
    context.setFillColor(color.cgColor)
    context.fillEllipse(in:dot)
    context.setStrokeColor(NSColor(white:1,alpha:0.5).cgColor)
    context.setLineWidth(1)
    context.strokeEllipse(in:dot.insetBy(dx:0.5,dy:0.5))
    let width = min(max(0,bounds.width-45),ReadySettingsDrawing.textWidth(title))
    ReadySettingsDrawing.drawLabel(title,in:CGRect(x:bounds.width-12-width,y:0,width:width,height:bounds.height),
                                   context:context,color:look.text.cgColor)
  }
}

@MainActor final class InterfaceSettingsView: NSView, ReadyDialogContentSizing {
  nonisolated var maximumViewportHeight: CGFloat { 620 }
  override var isFlipped: Bool { true }
  private let sizeTitle = NSTextField(labelWithString:loc("Dimensione interfaccia"))
  private let themeTitle = NSTextField(labelWithString:loc("Colore del tema"))
  private let note = NSTextField(wrappingLabelWithString:loc("Testi, immagini, pulsanti e pagine web cambiano insieme, sul Mac e sul monitor esterno."))
  private var sizes = [InterfaceChoice]()
  private var colors = [InterfaceChoice]()
  private var observer: NSObjectProtocol?
  private(set) var theme: ReadyTheme

  init(theme: ReadyTheme, chooseScale: @escaping (Double?) -> Void, chooseTheme: @escaping (ReadyTheme) -> Bool) {
    self.theme = theme
    super.init(frame:NSRect(x:0,y:0,width:680,height:320))
    for title in [sizeTitle,themeTitle] {
      title.font = .systemFont(ofSize:16,weight:.semibold)
      title.textColor = .white
      addSubview(title)
    }
    note.font = .systemFont(ofSize:12)
    note.textColor = ReadyControlStyle.note
    note.isSelectable = false
    addSubview(note)
    sizes = ReadySizePreset.allCases.map { preset in
      InterfaceChoice(preset.title + " · \(Int((preset.factor*100).rounded()))%") {
        chooseScale(preset == .medium ? nil : preset.factor)
      }
    }
    colors = ReadyTheme.allCases.map { color in
      InterfaceChoice(color.title,color:color.swatch) { [weak self] in
        guard let self, self.theme != color, chooseTheme(color) else { return }
        self.theme = color
        self.refresh()
      }
    }
    (sizes + colors).forEach(addSubview)
    observer = NotificationCenter.default.addObserver(forName:InterfaceScaleSettings.changed,object:nil,queue:.main) {
      [weak self] _ in MainActor.assumeIsolated { self?.refresh() }
    }
    refresh()
  }
  required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }
  deinit { if let observer { NotificationCenter.default.removeObserver(observer) } }

  func restoreTheme(_ color: ReadyTheme) {
    theme = color
    refresh()
  }

  private func refresh() {
    let settings = InterfaceScaleSettings.load()
    let factor = settings.factor ?? 1
    for (button,preset) in zip(sizes,ReadySizePreset.allCases) {
      button.chosen = settings.kept == nil && preset.factor == factor
    }
    var title = loc("Dimensione interfaccia")
    if !sizes.contains(where:{ $0.chosen }) {
      title += " · " + (settings.kept != nil ? loc("Attuale") : "\(Int((factor*100).rounded()))%")
    }
    sizeTitle.stringValue = title
    for (button,color) in zip(colors,ReadyTheme.allCases) { button.chosen = theme == color }
    needsLayout = true
  }

  override func layout() {
    super.layout()
    let width = max(1,min(660,bounds.width-24))
    let x = round((bounds.width-width)/2)
    func grid(_ buttons: [InterfaceChoice], y: CGFloat, columns: Int) -> CGFloat {
      let gap: CGFloat = 12
      let length = (width-gap*CGFloat(columns-1))/CGFloat(columns)
      for (i,button) in buttons.enumerated() {
        button.frame = CGRect(x:x+CGFloat(i%columns)*(length+gap),y:y+CGFloat(i/columns)*50,width:length,height:38)
      }
      return y+CGFloat((buttons.count+columns-1)/columns)*50-gap
    }
    sizeTitle.frame = CGRect(x:x,y:14,width:width,height:24)
    let end = grid(sizes,y:54,columns:width >= 420 ? 3 : 1)
    note.frame = CGRect(x:x,y:end+12,width:width,height:note.wrappedHeight(width)+4)
    themeTitle.frame = CGRect(x:x,y:note.frame.maxY+30,width:width,height:24)
    let height = grid(colors,y:themeTitle.frame.maxY+16,columns:width >= 520 ? 4 : (width >= 252 ? 2 : 1))+20
    if abs(frame.height-height) > 1 {
      super.setFrameSize(CGSize(width:bounds.width,height:height))
      NotificationCenter.default.post(name:.readyDialogContentLayoutChanged,object:self)
    }
  }
}

extension AppDelegate {
  @MainActor func showInterfaceSettings() {
    guard !maintenanceInProgress, canNavigateInterfaceWhilePlaying else { return }
    beginSettingsSection(.interface)
    let view = InterfaceSettingsView(theme:canvas.theme,chooseScale:{ [weak self] in
      self?.chooseInterfaceScale($0)
    },chooseTheme:{ [weak self] color in
      guard let self else { return false }
      self.canvas.theme = color
      self.themeWriter.save(color) { [weak self] saved,error in
        self?.canvas.theme = saved
        self?.interfaceSettingsView?.restoreTheme(saved)
        self?.showError(error)
      }
      return true
    })
    interfaceSettingsView = view
    presentDialog(title:loc("Interfaccia"),message:"",content:view,actions:[]) { _ in }
  }
}

/// Atomic writes can block on fsync. Keep them in selection order off the
/// render thread and report a failure only if it still affects the last pick.
@MainActor final class ReadyThemeWriter {
  private let root: URL
  private let queue = DispatchQueue(label:"app.ready.theme",qos:.utility)
  private var latest = UUID()

  init(root:URL) { self.root = root }

  func save(_ color: ReadyTheme, onFailure: @escaping @MainActor @Sendable (ReadyTheme,Error) -> Void) {
    let ticket = UUID()
    latest = ticket
    queue.async { [root,weak self] in
      do { try ReadySetupRecord.complete(in:root,color:color) }
      catch {
        let saved = ReadySetupRecord.read(in:root)?.color ?? .violet
        DispatchQueue.main.async { [weak self] in
          guard self?.latest == ticket else { return }
          onFailure(saved,error)
        }
      }
    }
  }

  func flush() { queue.sync {} }
}
