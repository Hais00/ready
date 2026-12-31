// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore

/// A labelled slider: title, slider, value. Commits when the mouse is released
/// (or on a key press), so the card is not re-tuned on every pixel.
final class TuningSliderRow: NSView {
  let title = NSTextField(labelWithString: "")
  let slider = SettingsSlider()
  let valueLabel = NSTextField(labelWithString: "")
  var format: (Int) -> String = { "\($0)" }
  var onCommit: ((Int) -> Void)?
  var step = 1 { didSet { slider.step = Double(step) } }
  private var range = 0...100
  override var isFlipped: Bool { true }

  init(_ text: String) {
    super.init(frame: .zero)
    title.stringValue = text
    title.font = .systemFont(ofSize: 12)
    title.textColor = ReadyControlStyle.note
    valueLabel.font = .monospacedDigitSystemFont(ofSize: 12, weight: .semibold)
    valueLabel.textColor = .white
    valueLabel.alignment = .right
    slider.setAccessibilityLabel(text)
    slider.step = Double(step)
    slider.onChange = { [weak self] value in
      guard let self else { return }
      self.valueLabel.stringValue = self.format(self.quantized(value))
    }
    slider.onCommit = { [weak self] value in
      guard let self else { return }
      let accepted = self.quantized(value)
      self.slider.doubleValue = Double(accepted)
      self.onCommit?(accepted)
    }
    [title, slider, valueLabel].forEach { addSubview($0) }
  }

  required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }

  func set(range: ClosedRange<Int>, value: Int) {
    self.range = range
    slider.minValue = Double(range.lowerBound)
    slider.maxValue = Double(range.upperBound)
    slider.doubleValue = Double(min(range.upperBound, max(range.lowerBound, value)))
    valueLabel.stringValue = format(Int(slider.doubleValue))
  }

  private func quantized(_ value: Double) -> Int {
    let snapped = Int((value / Double(step)).rounded()) * step
    return min(range.upperBound, max(range.lowerBound, snapped))
  }

  override func layout() {
    super.layout()
    title.frame = NSRect(x: 0, y: 0, width: max(0, bounds.width - 110), height: 16)
    valueLabel.frame = NSRect(x: bounds.width - 110, y: 0, width: 110, height: 16)
    slider.frame = NSRect(x: 0, y: 18, width: bounds.width, height: 20)
  }

  static let height: CGFloat = 42
}

/// A switch with its name at the left, like the other pages.
@MainActor
private final class TuningToggle: NSView {
  private let label = NSTextField(labelWithString: "")
  let toggle = MetalToggleSwitch()
  var onActivate: (() -> Void)?
  var isOn = false {
    didSet {
      guard toggle.isOn != isOn else { return }
      toggle.onToggle = nil
      toggle.isOn = isOn
      listen()
    }
  }
  var isEnabled: Bool {
    get { toggle.isEnabled }
    set { if toggle.isEnabled != newValue { toggle.isEnabled = newValue } }
  }
  override var isFlipped: Bool { true }

  init(_ title: String) {
    super.init(frame: .zero)
    label.stringValue = title
    label.font = .systemFont(ofSize: 12)
    label.textColor = ReadyControlStyle.note
    label.lineBreakMode = .byTruncatingTail
    toggle.setAccessibilityLabel(title)
    addSubview(label)
    addSubview(toggle)
    listen()
  }

  required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }

  override func mouseUp(with event: NSEvent) {
    guard isEnabled, bounds.contains(convert(event.locationInWindow, from: nil)) else { return }
    window?.makeFirstResponder(toggle)
    toggle.isOn.toggle()
  }
  override func resetCursorRects() { if isEnabled { addCursorRect(bounds, cursor: .pointingHand) } }

  // The stored profile decides: what it accepts comes back through isOn.
  private func listen() {
    toggle.onToggle = { [weak self] _ in self?.onActivate?() }
  }

  override func layout() {
    super.layout()
    let y = ((bounds.height - 26) / 2).rounded()
    toggle.frame = NSRect(x: max(0, bounds.width - 46), y: y, width: 46, height: 26)
    label.frame = NSRect(x: 0, y: ((bounds.height - 16) / 2).rounded(), width: max(0, bounds.width - 58), height: 16)
  }
}

@MainActor
private final class TuningLEDColorButton: ReadyActionView {
  var rgb: UInt32 = 0xff0000 {
    didSet {
      title = String(format: "#%06X", rgb)
      setAccessibilityValue(title)
    }
  }
  override var cornerRadius: CGFloat { ReadyControlStyle.radius }
  override var swatch: NSColor? {
    NSColor(srgbRed: CGFloat(rgb >> 16 & 255) / 255, green: CGFloat(rgb >> 8 & 255) / 255, blue: CGFloat(rgb & 255) / 255, alpha: 1)
  }

  override func drawContent(_ context: CGContext) {
    let dot = CGRect(x: 11, y: bounds.midY - 7, width: 14, height: 14)
    context.setFillColor((swatch ?? .clear).cgColor)
    context.fillEllipse(in: dot)
    context.setStrokeColor(NSColor(white: 1, alpha: 0.5).cgColor)
    context.setLineWidth(1)
    context.strokeEllipse(in: dot.insetBy(dx: 0.5, dy: 0.5))
    ReadySettingsDrawing.drawLabel(title,
      in:CGRect(x:33,y:0,width:max(0,bounds.width-41),height:bounds.height),
      context:context,color:look.text.cgColor)
  }
}

/// Prestazioni › Performance: card settings in profiles. Profiles are shared
/// by every game; each game uses its own or the default one. In the game
/// overlay it acts on the running game; in Ready's settings it edits profiles
/// and their assignment.
final class GPUTuningView:NSView, ReadyPageMenuCancellation {
  enum Place{case overlay,settings}
  var onHeightChange:(()->Void)?
  var onKey:((NSEvent)->Bool)?{didSet{pills.forEach{$0.onKey=onKey};renameDraft?.field.onKey=onKey}}
  private let place:Place
  private var store: GPUTuningStore
  private var selected:UUID
  private var snapshot=PerformanceSnapshot()
  private var observation:PerformanceObservation?
  private var storeObserver:NSObjectProtocol?
  private var game:(id:String,title:String)?

  // Profiles
  private let profileLabel=NSTextField(labelWithString:loc("Profilo"))
  private let profilePopup=SettingsDropdown()
  private let newButton=PerformancePillButton(loc("Nuovo")),duplicateButton=PerformancePillButton(loc("Duplica"))
  private let renameButton=PerformancePillButton(loc("Rinomina")),deleteButton=PerformancePillButton(loc("Elimina"))
  @MainActor private struct RenameDraft {
    let profileID: UUID
    let originalName: String
    let field: GPUProfileNameField
    let confirm = ReadyActionView(title: loc("Conferma"))
    let cancel = ReadyActionView(title: loc("Annulla"))
    var controls: [ReadyActionView] { [field, confirm, cancel] }
  }
  private var renameDraft: RenameDraft?
  private let defaultBox=TuningToggle(loc("Predefinito per i giochi senza un profilo proprio"))
  private let gameLabel=NSTextField(labelWithString:"")
  private let gamePopup=SettingsDropdown()
  private let cardLabel=NSTextField(wrappingLabelWithString:"")
  private let resetButton=PerformancePillButton(loc("Valori di fabbrica"))

  // Sections
  private var headings=[NSTextField]()
  private let fanMode=SettingsDropdown()
  private let fanFixed=TuningSliderRow(loc("Velocità delle ventole"))
  private let fanCurve=CurveEditorView()
  private let fanNote=NSTextField(wrappingLabelWithString:"")
  private let coreOffset=TuningSliderRow(loc("Offset frequenza core"))
  private let memoryOffset=TuningSliderRow(loc("Offset frequenza memoria"))
  private let coreMaximum=TuningSliderRow(loc("Frequenza core massima"))
  private let amdCurveBox=TuningToggle(loc("Modifica la curva frequenza/tensione"))
  private let amdCore=CurveEditorView(),amdMemory=CurveEditorView()
  private let clockNote=NSTextField(wrappingLabelWithString:"")
  private let power=TuningSliderRow(loc("Limite di potenza"))
  private let temperatureBox=TuningToggle(loc("Limite di temperatura personalizzato"))
  private let temperature=TuningSliderRow(loc("Temperatura obiettivo"))
  private let limitNote=NSTextField(wrappingLabelWithString:"")
  private let ledMode=SettingsDropdown()
  private let ledColor=TuningLEDColorButton(title:"#FF0000")
  private let ledChannels=[loc("Rosso"),loc("Verde"),loc("Blu")].map { TuningSliderRow($0) }
  private var editsLEDColor=false
  private let ledBrightness=TuningSliderRow(loc("Luminosità"))
  private let ledSpeed=SettingsDropdown()
  private let ledNote=NSTextField(wrappingLabelWithString:"")
  private let latencyMode=SettingsDropdown()
  private let latencyNote=NSTextField(wrappingLabelWithString:"")
  private var pills:[PerformancePillButton]{[newButton,duplicateButton,renameButton,deleteButton,resetButton]}
  override var isFlipped:Bool{true}

  private let fixedStore: Bool
  /// STORE: a fixed set of profiles (previews), not read from or saved to the defaults.
  init(place:Place,store fixed:GPUTuningStore?=nil) {
    self.place=place
    fixedStore = fixed != nil
    store = fixed ?? GPUTuningStore.load()
    selected=store.defaultProfileValue.id
    super.init(frame:NSRect(x:0,y:0,width:900,height:600))
    appearance=NSAppearance(named:.darkAqua)
    if !fixedStore,place == .overlay,let current=PerformanceMonitor.shared.currentGame {
      game=current;selected=store.profile(forGame:current.id).id
    }
    for label in [profileLabel,gameLabel] {
      label.font = .systemFont(ofSize:12,weight:.semibold);label.textColor=ReadyControlStyle.note;addSubview(label)
    }
    profilePopup.setAccessibilityLabel(loc("Profilo GPU"))
    profilePopup.onSelect={ [weak self] _ in self?.profileChosen() }
    addSubview(profilePopup)
    gamePopup.setAccessibilityLabel(loc("Profilo GPU del gioco"))
    gamePopup.onSelect={ [weak self] _ in self?.gameChosen() }
    if game != nil{addSubview(gamePopup)} else{gameLabel.isHidden=true}
    newButton.invoke={[weak self] in self?.newProfile(copying:false)}
    duplicateButton.invoke={[weak self] in self?.newProfile(copying:true)}
    renameButton.identifier=NSUserInterfaceItemIdentifier("gpu.profile.rename")
    renameButton.invoke={[weak self] in self?.renameProfile()}
    deleteButton.invoke={[weak self] in self?.deleteProfile()}
    resetButton.invoke={[weak self] in self?.edit{p in let keep=(p.id,p.name);p=GPUTuningProfile(name:keep.1);p.id=keep.0}}
    pills.forEach{addSubview($0)}
    defaultBox.onActivate={ [weak self] in self?.defaultToggled() };addSubview(defaultBox)
    cardLabel.font = .systemFont(ofSize:12);cardLabel.textColor=ReadyControlStyle.note;addSubview(cardLabel)

    for title in [loc("VENTOLE"),loc("FREQUENZE E TENSIONE"),loc("LIMITI"),loc("LED"),loc("LATENZA")] {
      let heading=NSTextField(labelWithString:title)
      heading.font = .systemFont(ofSize:11,weight:.bold)
      heading.textColor = .white
      addSubview(heading);headings.append(heading)
    }
    for option in GPUTuningProfile.FanMode.allCases { fanMode.addOption(option.title,value:option) }
    fanMode.setAccessibilityLabel(loc("Modalità ventole"))
    fanMode.onSelect={ [weak self] _ in self?.fanModeChanged() }
    addSubview(fanMode)
    for option in GPUTuningProfile.LowLatencyMode.allCases { latencyMode.addOption(option.title,value:option) }
    latencyMode.setAccessibilityLabel(loc("Modalità bassa latenza"))
    latencyMode.onSelect={ [weak self] _ in self?.latencyModeChanged() }
    addSubview(latencyMode)
    fanFixed.format={"\($0) %"};fanFixed.onCommit={[weak self] v in self?.edit{$0.fanPercent=v}};addSubview(fanFixed)
    fanCurve.xRange=20...100;fanCurve.yRange=0...100;fanCurve.editableCount=2...12
    fanCurve.xLabel={"\(Int($0))°"};fanCurve.yLabel={"\(Int($0))%"}
    fanCurve.onChange={[weak self] points in
      self?.edit{$0.fanCurve=points.map{GPUTuningProfile.FanPoint(temperature:Int($0.x),percent:Int($0.y))}}
    }
    addSubview(fanCurve)
    coreOffset.format={$0==0 ? "0 MHz":String(format:"%+d MHz",$0)};coreOffset.step=5
    coreOffset.onCommit={[weak self] v in self?.edit{$0.coreOffset=v}}
    memoryOffset.format={$0==0 ? "0 MHz":String(format:"%+d MHz",$0)};memoryOffset.step=10
    memoryOffset.onCommit={[weak self] v in self?.edit{$0.memoryOffset=v}}
    coreMaximum.format={$0==0 ? loc("Nessun limite"):"\($0) MHz"};coreMaximum.step=15
    coreMaximum.onCommit={[weak self] v in self?.edit{$0.coreMaximum=v}}
    amdCurveBox.onActivate={ [weak self] in self?.amdCurveToggled() }
    for editor in [amdCore,amdMemory] {
      editor.xLabel={"\(Int($0)) mV"};editor.yLabel={"\(Int($0))"};editor.xStep=5;editor.yStep=1
    }
    amdCore.onChange={[weak self] points in self?.amdPointsChanged(points,memory:false)}
    amdMemory.onChange={[weak self] points in self?.amdPointsChanged(points,memory:true)}
    power.onCommit={[weak self] v in self?.edit{$0.powerPercent=v}}
    temperatureBox.onActivate={ [weak self] in self?.temperatureToggled() }
    temperature.format={"\($0) °C"};temperature.onCommit={[weak self] v in self?.edit{$0.temperatureLimit=v}}
    ledMode.setAccessibilityLabel(loc("Modalità LED"))
    ledMode.onSelect={ [weak self] _ in self?.ledChanged() }
    ledColor.setAccessibilityLabel(loc("Modifica colore LED"))
    ledColor.onActivate={ [weak self] in
      guard let self else { return }
      self.editsLEDColor.toggle()
      self.updateLEDColorEditor()
    }
    for (index,row) in ledChannels.enumerated() {
      row.slider.setAccessibilityLabel(loc("LED %1$@", row.title.stringValue.lowercased()))
      row.onCommit={ [weak self] byte in
        guard let self else { return }
        let shift=(2-index)*8
        self.ledColor.rgb=(self.ledColor.rgb & ~(UInt32(255) << shift)) | (UInt32(byte) << shift)
        self.ledChanged()
      }
      addSubview(row)
    }
    ledBrightness.format={"\($0) %"};ledBrightness.onCommit={[weak self] v in self?.edit{$0.ledBrightness=v}}
    ledSpeed.addItems(withTitles:[loc("Lenta"),loc("Media"),loc("Veloce")])
    ledSpeed.setAccessibilityLabel(loc("Velocità animazione LED"))
    ledSpeed.onSelect={ [weak self] _ in self?.ledChanged() }
    for view:NSView in [coreOffset,memoryOffset,coreMaximum,amdCurveBox,amdCore,amdMemory,power,temperatureBox,temperature,
                        ledMode,ledColor,ledBrightness,ledSpeed]{addSubview(view)}
    for note in [fanNote,clockNote,limitNote,ledNote,latencyNote] {
      note.font = .systemFont(ofSize:11);note.textColor=ReadyControlStyle.note;addSubview(note)
    }
    if !fixedStore { storeObserver=NotificationCenter.default.addObserver(forName:GPUTuningStore.changed,object:nil,queue:.main){[weak self]_ in
      MainActor.assumeIsolated{self?.reload()}
    } }
    reload()
  }
  required init?(coder:NSCoder){fatalError("init(coder:) is not used")}
  deinit {
    if let storeObserver{NotificationCenter.default.removeObserver(storeObserver)}
    observation?.invalidate()
  }

  var focusableControls: [NSView] {
    layoutSubtreeIfNeeded()
    let menus = [profilePopup,gamePopup,fanMode,latencyMode,ledMode,ledSpeed]
      .filter { $0.superview != nil && $0.isEnabled }.map(\.focusableControl)
    let sliders = ([fanFixed,coreOffset,memoryOffset,coreMaximum,power,temperature,ledBrightness]+ledChannels)
      .map(\.slider).filter(\.isEnabled)
    let switches = [defaultBox,amdCurveBox,temperatureBox].map(\.toggle).filter(\.isEnabled).map { $0 as NSView }
    let buttons = pills.filter(\.isEnabled).map { $0 as NSView } +
      ([ledColor]+(renameDraft?.controls ?? [])).filter(\.isEnabled).map { $0 as NSView }
    return (menus+sliders+switches+buttons).filter { !$0.isHiddenOrHasHiddenAncestor }.sorted {
      let a=convert($0.bounds,from:$0),b=convert($1.bounds,from:$1)
      return abs(a.minY-b.minY)>4 ? a.minY<b.minY : a.minX<b.minX
    }
  }

  override func viewDidMoveToWindow() {
    super.viewDidMoveToWindow()
    if !fixedStore,window != nil,observation==nil {
      observation=PerformanceMonitor.shared.observe{[weak self] snapshot in
        MainActor.assumeIsolated{self?.live(snapshot)}
      }
    } else if window==nil{observation?.invalidate();observation=nil}
  }

  // MARK: State

  private var profile:GPUTuningProfile{store.profile(selected) ?? store.defaultProfileValue}
  /// The card in use now, else the last one seen.
  private var capabilities:GPUTuningCapabilities {
    snapshot.tuningCapabilities.isEmpty ? store.capabilities(card:nil):snapshot.tuningCapabilities
  }

  private func updateStore(_ change: (inout GPUTuningStore)->Void) {
    if fixedStore { change(&store) } else { GPUTuningStore.update(change) }
  }

  private func edit(_ change:(inout GPUTuningProfile)->Void) {
    let id=selected
    updateStore{store in
      guard let i=store.profiles.firstIndex(where:{$0.id==id}) else{return}
      change(&store.profiles[i])
    }
    if fixedStore { reload() }
  }

  private func live(_ snapshot:PerformanceSnapshot) {
    let before=(self.snapshot.tuningCapabilities,self.snapshot.tuningStatus,self.snapshot.tuningPending)
    self.snapshot=snapshot
    if let t=snapshot.values["gpu.temperature"],let f=snapshot.values["gpu.fan"],snapshot.texts["gpu.fan"]?.hasSuffix("%")==true {
      fanCurve.marker=CGPoint(x:t,y:f)
    } else if let t=snapshot.values["gpu.temperature"] {
      fanCurve.marker=CGPoint(x:t,y:Double(profile.fanMode == .fixed ? profile.fanPercent:0))
    } else{fanCurve.marker=nil}
    if before != (snapshot.tuningCapabilities,snapshot.tuningStatus,snapshot.tuningPending){reload()}
    else{updateCardLabel()}
  }

  /// Shows SNAPSHOT (previews; live views follow PerformanceMonitor).
  func show(_ snapshot:PerformanceSnapshot){live(snapshot)}

  private func reload() {
    if !fixedStore { store=GPUTuningStore.load() }
    if store.profile(selected)==nil{selected=store.defaultProfileValue.id}
    if let draft=renameDraft,
      draft.profileID != selected || store.profile(draft.profileID)?.name != draft.originalName {
      closeRename(restoreFocus: true)
    }
    let p=profile,caps=capabilities
    profilePopup.removeAllItems()
    for item in store.profiles {
      profilePopup.addItem(withTitle:item.name+(item.id==store.defaultProfileValue.id ? loc(" (predefinito)"):""))
    }
    profilePopup.selectItem(at:store.profiles.firstIndex{$0.id==selected} ?? 0)
    deleteButton.isEnabled=store.profiles.count>1
    defaultBox.isOn=store.defaultProfileValue.id==selected
    defaultBox.isEnabled = !defaultBox.isOn
    if let game {
      gameLabel.stringValue=loc("Profilo di “%1$@”", game.title)
      gamePopup.removeAllItems()
      gamePopup.addItem(withTitle:loc("Predefinito (%1$@)", store.defaultProfileValue.name))
      for item in store.profiles{gamePopup.addItem(withTitle:item.name)}
      if let own=store.games[game.id],let i=store.profiles.firstIndex(where:{$0.id==own}){gamePopup.selectItem(at:i+1)}
      else{gamePopup.selectItem(at:0)}
    }

    // Fans
    fanMode.selectValue(p.fanMode)
    let fanMin=Int(caps.number("fan.min") ?? 0),fanMax=Int(caps.number("fan.max") ?? 100)
    fanFixed.set(range:fanMin...max(fanMin+1,fanMax),value:p.fanPercent)
    fanCurve.points=p.fanCurve.map{CGPoint(x:$0.temperature,y:$0.percent)}
    fanFixed.isHidden=p.fanMode != .fixed
    fanCurve.isHidden=p.fanMode != .curve
    let emergency=caps.number("fan.emergency").map{"\(Int($0)) °C"} ?? loc("10 °C sotto il limite della scheda")
    if !caps.isEmpty && !caps.flag("fan.control") {
      fanNote.stringValue=loc("Questa scheda non permette di comandare le ventole dal driver.")
    } else {
      let safety=loc("Per sicurezza, con qualsiasi impostazione, da %1$@ le ventole salgono fino al 100%.", emergency)
      if p.fanMode == .curve {
        fanNote.stringValue=loc("Trascina i punti; doppio clic aggiunge un punto, Opzione-clic lo toglie. Il cerchio vuoto è la lettura attuale. ")+safety
      } else {
        fanNote.stringValue=safety
      }
    }

    // Clocks and voltage
    let nvidia=caps.isNVIDIA || caps.isEmpty
    let amd=caps.isAMD
    for row in [coreOffset,memoryOffset,coreMaximum]{row.isHidden = !nvidia}
    if nvidia {
      coreOffset.set(range:rangeOf(caps,"clock.core_offset",fallback:-300...1000),value:p.coreOffset)
      memoryOffset.set(range:rangeOf(caps,"clock.memory_offset",fallback:-1000...2000),value:p.memoryOffset)
      let ceiling=Int(caps.number("clock.core_max.max") ?? 2500)
      coreMaximum.set(range:0...max(1,ceiling),value:p.coreMaximum)
      coreOffset.isHidden = !caps.isEmpty && !caps.flag("clock.offset")
      memoryOffset.isHidden=coreOffset.isHidden || (caps.number("clock.memory_offset.max") ?? 1)<=(caps.number("clock.memory_offset.min") ?? 0)
      coreMaximum.isHidden = !caps.isEmpty && !caps.flag("clock.core_max.control")
    }
    amdCurveBox.isHidden = !amd
    amdCurveBox.isOn=p.amdCurveEnabled
    let sclk=caps.points("amd.sclk"),mclk=caps.points("amd.mclk")
    let showTable=amd && p.amdCurveEnabled && !sclk.isEmpty
    amdCore.isHidden = !showTable;amdMemory.isHidden = !showTable || mclk.isEmpty
    if showTable {
      let volts=caps.range("amd.voltage.range") ?? 800...1250
      amdCore.xRange=Double(volts.lowerBound)...Double(volts.upperBound)
      amdMemory.xRange=amdCore.xRange
      let core=caps.range("amd.sclk.range") ?? 800...1800,memory=caps.range("amd.mclk.range") ?? 167...1200
      amdCore.yRange=Double(core.lowerBound)...Double(core.upperBound)
      amdMemory.yRange=Double(memory.lowerBound)...Double(memory.upperBound)
      amdCore.yLabel={"\(Int($0)) MHz"};amdMemory.yLabel={"\(Int($0)) MHz"}
      amdCore.points=(p.amdCore.isEmpty ? sclk:merge(p.amdCore,into:sclk)).map{CGPoint(x:$0.millivolts,y:$0.megahertz)}
      amdMemory.points=(p.amdMemory.isEmpty ? mclk:merge(p.amdMemory,into:mclk)).map{CGPoint(x:$0.millivolts,y:$0.megahertz)}
    }
    if amd {
      switch caps.values["curve"] {
      case "points":clockNote.stringValue=p.amdCurveEnabled
        ? loc("Livelli core (sopra) e memoria (sotto): tensione in orizzontale, frequenza in verticale. I valori sono limitati a quelli che il VBIOS permette.")
        : loc("La tabella frequenza/tensione della scheda è modificabile punto per punto.")
      case "restart" where snapshot.usesGPUService:
        clockNote.stringValue = loc("Per modificare la tabella OverDrive, attiva la curva nel profilo predefinito o in quello di un gioco e riapri Ready.")
      case "restart":clockNote.stringValue=p.amdCurveEnabled
        ? loc("La tabella si legge dalla scheda quando amdgpu parte con OverDrive: riavvia il gioco per modificarla.")
        : loc("Attivando la curva, al prossimo avvio del gioco amdgpu parte con OverDrive e la tabella diventa modificabile.")
      default:clockNote.stringValue=loc("Questa scheda non espone la tabella frequenza/tensione.")
      }
    } else if caps.isEmpty {
      clockNote.stringValue=loc("Intervalli generici: quelli esatti della scheda compaiono dopo il primo avvio di un gioco. ") +
        loc("Sulle Radeon si modifica invece la tabella frequenza/tensione.")
    } else {
      clockNote.stringValue=loc("Il driver NVIDIA per Linux sposta tutta la curva frequenza/tensione (offset) e la taglia in cima (frequenza massima, utile per l'undervolt); i singoli punti non sono modificabili.")
    }

    // Latency
    let latency=p.lowLatency ?? .off
    latencyMode.selectValue(latency)
    switch latency {
    case .off:latencyNote.stringValue=loc("Bassa latenza per ogni gioco, anche senza Reflex o Anti-Lag 2. Utile quando il limite è la scheda video.")
    case .on:latencyNote.stringValue=loc("Al massimo un fotogramma in attesa della scheda video. Vale dal prossimo avvio del gioco.")
    case .ultra:latencyNote.stringValue=loc("Ogni fotogramma parte appena in tempo per la scheda video: latenza minima, qualche fps in meno. ") +
      loc("Nei giochi con Reflex o Anti-Lag 2 li attiva anche se spenti nel gioco. Vale dal prossimo avvio del gioco.")
    }

    // Limits
    let pDefault=caps.number("power.default") ?? 0
    let pMin=pDefault>0 ? Int(((caps.number("power.min") ?? pDefault*0.5)/pDefault*100).rounded(.up)):50
    let pMax=pDefault>0 ? Int(((caps.number("power.max") ?? pDefault*1.5)/pDefault*100).rounded(.down)):150
    power.format={pDefault>0 ? "\($0) % · \(Int((pDefault*Double($0)/100).rounded())) W":"\($0) %"}
    power.set(range:max(1,min(pMin,100))...max(100,pMax),value:p.powerPercent)
    power.isHidden = !caps.isEmpty && !caps.flag("power.control")
    let tempSupported=caps.isEmpty || caps.flag("temperature.control")
    temperatureBox.isHidden = !tempSupported
    temperatureBox.isOn=p.temperatureLimit>0
    let tMin=Int(caps.number("temperature.min") ?? 65),tMax=Int(caps.number("temperature.max") ?? 90)
    temperature.set(range:tMin...max(tMin+1,tMax),value:p.temperatureLimit>0 ? p.temperatureLimit:Int(caps.number("temperature.default") ?? 83))
    temperature.isHidden = !tempSupported || p.temperatureLimit==0
    var limits=[String]()
    if !caps.isEmpty && !caps.flag("power.control"){limits.append(loc("Il VBIOS non permette di cambiare il limite di potenza."))}
    if !tempSupported{limits.append(loc("Il limite di temperatura non è modificabile su questa scheda: usa la curva delle ventole."))}
    else if let d=caps.number("temperature.default"){limits.append(loc("Obiettivo di fabbrica %1$@ °C; la scheda rallenta per restarci sotto.", "\(Int(d))"))}
    limitNote.stringValue=limits.joined(separator:" ")

    // LED
    let modes=caps.values["led.modes"].map{Set($0.split(separator:",").map(String.init))}
    let available=GPUTuningProfile.LEDMode.allCases.filter{$0 == .unchanged || modes?.contains($0.engineName) ?? true}
    ledMode.removeAllItems()
    for option in available { ledMode.addOption(option.title,value:option) }
    ledMode.selectValue(p.ledMode)
    let color=UInt32(p.ledColor.trimmingCharacters(in:CharacterSet(charactersIn:"#")),radix:16) ?? 0xff0000
    ledColor.rgb=color & 0x00ff_ffff
    for (index,row) in ledChannels.enumerated() {
      row.set(range:0...255,value:Int((ledColor.rgb >> ((2-index)*8)) & 255))
    }
    ledBrightness.set(range:0...100,value:p.ledBrightness)
    ledSpeed.selectItem(at:min(2,max(0,p.ledSpeed)))
    let ledSupported=caps.isEmpty || caps.flag("led")
    let colored=p.ledMode == .steady || p.ledMode == .breathing
    ledMode.isHidden = !ledSupported
    ledColor.isHidden = !ledSupported || !colored
    updateLEDColorEditor(notify:false)
    let dimmable=caps.values["led.brightness"].map{$0.split(separator:",").contains(Substring(p.ledMode.engineName))}
    ledBrightness.isHidden = !ledSupported || p.ledMode == .unchanged || p.ledMode == .off || dimmable==false
    ledSpeed.isHidden = !ledSupported || !(p.ledMode == .breathing || p.ledMode == .cycle) || (caps.values["led.speed"]=="0")
    if !ledSupported {
      ledNote.stringValue=loc("LED non controllabili su questa scheda (%1$@).", caps.values["led.reason"] ?? loc("nessun controller riconosciuto"))
    } else if let name=caps.values["led.name"] {
      ledNote.stringValue=loc("Controller di %1$@. Le modifiche non vengono salvate nella scheda: a fine partita torna com'era.", name)
    } else {
      ledNote.stringValue=loc("Funziona sulle schede con un controller LED riconosciuto; a fine partita la scheda torna com'era.")
    }
    updateCardLabel()
    onHeightChange?()
    needsLayout=true
  }

  private func rangeOf(_ caps:GPUTuningCapabilities,_ key:String,fallback:ClosedRange<Int>)->ClosedRange<Int> {
    guard let lo=caps.number(key+".min"),let hi=caps.number(key+".max"),hi>lo else{return fallback}
    return Int(lo)...Int(hi)
  }
  /// The profile's points for levels the card has; the card's for the rest.
  private func merge(_ own:[GPUTuningProfile.ClockPoint],into card:[GPUTuningProfile.ClockPoint])->[GPUTuningProfile.ClockPoint] {
    card.map{level in own.first{$0.level==level.level} ?? level}
  }

  private func updateCardLabel() {
    let caps=capabilities
    var parts=[String]()
    if snapshot.hasGPU,!snapshot.tuningCapabilities.isEmpty {
      let name=PCIDeviceNames.shared.name(vendor:snapshot.gpuVendor,device:snapshot.gpuDevice,subsystemVendor:nil,subsystem:nil)?.product
      parts.append(name ?? String(format:"GPU %04x:%04x",snapshot.gpuVendor,snapshot.gpuDevice))
      let running=store.profile(forGame:snapshot.gameID)
      if snapshot.tuningPending{parts.append(loc("applicazione in corso…"))}
      else if snapshot.tuningStatus.errors.isEmpty{parts.append(loc("profilo “%1$@” applicato", running.name))}
      else {
        let names=["power":loc("potenza"),"temperature":loc("temperatura"),"clock.core_offset":loc("offset core"),"clock.memory_offset":loc("offset memoria"),
                   "clock.core_max":loc("frequenza massima"),"amd.overdrive":loc("curva"),"fan":loc("ventole"),"led":loc("LED"),"clock.offset":loc("offset")]
        let restart = snapshot.usesGPUService ? loc(" (riapri Ready)") : loc(" (serve riavviare il gioco)")
        parts.append(loc("non applicato: ")+snapshot.tuningStatus.errors.map{
          ($0.key.isEmpty ? "?":names[$0.key] ?? $0.key)+($0.detail=="restart" ? restart:$0.detail.isEmpty ? "":" (\($0.detail))")
        }.joined(separator:", "))
      }
    } else if !caps.isEmpty,let card=store.lastCard {
      let ids=card.split(separator:":").compactMap{UInt32($0,radix:16)}
      let name=ids.count==2 ? PCIDeviceNames.shared.name(vendor:ids[0],device:ids[1],subsystemVendor:nil,subsystem:nil)?.product:nil
      parts.append(loc("Nessuna partita in corso: i valori si applicano all'avvio del gioco. Intervalli di %1$@.", name ?? "GPU "+card))
    } else {
      parts.append(loc("Nessuna partita in corso: i valori si applicano all'avvio del gioco con la GPU esterna."))
    }
    let text=parts.joined(separator:" · ")
    if cardLabel.stringValue != text{cardLabel.stringValue=text;needsLayout=true}
  }

  // MARK: Actions

  private func profileChosen() {
    let i=profilePopup.indexOfSelectedItem
    guard i>=0,i<store.profiles.count else{return}
    selected=store.profiles[i].id
    if let game {
      // In a game, choosing a profile also makes it the game's own.
      let id=selected
      updateStore{$0.games[game.id]=id;$0.gameTitles[game.id]=game.title}
    }
    reload()
  }
  private func gameChosen() {
    guard let game else{return}
    let i=gamePopup.indexOfSelectedItem
    let chosen:UUID?=i>0 && i-1<store.profiles.count ? store.profiles[i-1].id:nil
    updateStore{store in
      if let chosen{store.games[game.id]=chosen;store.gameTitles[game.id]=game.title}
      else{store.games[game.id]=nil}
    }
    selected=chosen ?? store.defaultProfileValue.id
    reload()
  }
  private func defaultToggled() {
    let id=selected
    updateStore{$0.defaultProfile=id}
    if fixedStore { reload() }
  }
  private func newProfile(copying:Bool) {
    var p=copying ? profile:GPUTuningProfile(name:"")
    p.id=UUID()
    let names=Set(store.profiles.map(\.name))
    let base=copying ? loc("%1$@ copia", profile.name):loc("Profilo")
    var name=base,n=2
    while names.contains(name){name="\(base) \(n)";n+=1}
    p.name=name
    updateStore{$0.profiles.append(p)}
    selected=p.id
    if let game{let id=p.id;updateStore{$0.games[game.id]=id;$0.gameTitles[game.id]=game.title}}
    reload()
  }
  private func renameProfile() {
    if renameDraft != nil {
      closeRename(restoreFocus: true)
      return
    }
    let current=profile
    let field=GPUProfileNameField(name: current.name)
    field.identifier=NSUserInterfaceItemIdentifier("gpu.profile.name." + UUID().uuidString)
    field.onKey=onKey
    let draft=RenameDraft(profileID:current.id,originalName:current.name,field:field)
    draft.cancel.identifier=NSUserInterfaceItemIdentifier("gpu.profile.rename.cancel")
    draft.confirm.setAccessibilityLabel(loc("Conferma il nome del profilo"))
    draft.cancel.setAccessibilityLabel(loc("Annulla la rinomina del profilo"))
    draft.confirm.onActivate={ [weak self] in self?.commitRename() }
    draft.cancel.onActivate={ [weak self] in self?.closeRename(restoreFocus:true) }
    field.onActivate={ [weak self] in self?.commitRename() }
    field.onCancel={ [weak self] in self?.closeRename(restoreFocus:true) }
    field.onChange={ [weak field,weak confirm=draft.confirm] in
      confirm?.isEnabled=field?.normalizedName != nil
    }
    draft.confirm.isEnabled=field.normalizedName != nil
    renameDraft=draft
    renameButton.setAccessibilityExpanded(true)
    draft.controls.forEach { addSubview($0) }
    needsLayout=true
    onHeightChange?()
    window?.makeFirstResponder(field)
    DispatchQueue.main.async { [weak self,weak field] in
      guard let self,let field,self.renameDraft?.field === field else { return }
      self.layoutSubtreeIfNeeded()
      _=field.scrollToVisible(field.bounds)
    }
  }

  private func commitRename() {
    guard let draft=renameDraft,let name=draft.field.normalizedName else { return }
    let id=draft.profileID
    let oldName=draft.originalName
    closeRename(restoreFocus:true)
    guard id == selected else { return }
    updateStore { current in
      guard let index=current.profiles.firstIndex(where:{ $0.id == id && $0.name == oldName }) else { return }
      current.profiles[index].name=name
    }
    reload()
  }

  private func closeRename(restoreFocus:Bool) {
    guard let draft=renameDraft else { return }
    renameDraft=nil
    renameButton.setAccessibilityExpanded(false)
    if restoreFocus,draft.controls.contains(where:{ $0 === window?.firstResponder }) {
      window?.makeFirstResponder(renameButton)
    }
    draft.controls.forEach { $0.removeFromSuperview() }
    needsLayout=true
    onHeightChange?()
  }

  func dismissOpenMenu(focused:NSView) -> Bool {
    guard renameDraft != nil,focused === self || focused.isDescendant(of:self) else { return false }
    closeRename(restoreFocus:true)
    return true
  }

  private func deleteProfile() {
    guard store.profiles.count>1 else{return}
    let id=selected
    updateStore{$0.remove(id)}
    selected=(fixedStore ? store:GPUTuningStore.load()).defaultProfileValue.id
    reload()
  }
  private func latencyModeChanged() {
    guard let mode=latencyMode.selectedValue as? GPUTuningProfile.LowLatencyMode else { return }
    edit{$0.lowLatency=mode == .off ? nil:mode}
  }
  private func fanModeChanged() {
    guard let mode=fanMode.selectedValue as? GPUTuningProfile.FanMode else { return }
    edit{$0.fanMode=mode}
  }
  private func amdCurveToggled() {
    let on = !amdCurveBox.isOn
    let caps=capabilities
    edit{p in
      p.amdCurveEnabled=on
      if on,p.amdCore.isEmpty{p.amdCore=caps.points("amd.sclk");p.amdMemory=caps.points("amd.mclk")}
    }
  }
  private func amdPointsChanged(_ points:[CGPoint],memory:Bool) {
    let caps=capabilities
    let levels=caps.points(memory ? "amd.mclk":"amd.sclk")
    guard levels.count==points.count else{return}
    let table=zip(levels,points).map{GPUTuningProfile.ClockPoint(level:$0.level,megahertz:Int($1.y),millivolts:Int($1.x))}
    edit{p in if memory{p.amdMemory=table} else{p.amdCore=table}}
  }
  private func temperatureToggled() {
    let on = !temperatureBox.isOn
    let target=Int(capabilities.number("temperature.default") ?? 83)
    edit{$0.temperatureLimit=on ? target:0}
  }
  private func ledChanged() {
    guard let mode=ledMode.selectedValue as? GPUTuningProfile.LEDMode else { return }
    let color=String(format:"%06X",ledColor.rgb),speed=max(0,ledSpeed.indexOfSelectedItem)
    edit{$0.ledMode=mode;$0.ledColor=color;$0.ledSpeed=speed}
  }

  private func updateLEDColorEditor(notify: Bool=true) {
    if ledColor.isHidden { editsLEDColor=false }
    ledColor.setAccessibilityExpanded(editsLEDColor)
    ledChannels.forEach { $0.isHidden = !editsLEDColor }
    if notify { needsLayout=true;onHeightChange?() }
  }

  // MARK: Layout

  func preferredHeight(for width:CGFloat)->CGFloat{layoutContent(width:width,apply:false)}
  override func layout(){super.layout();_=layoutContent(width:bounds.width,apply:true)}

  private func noteHeight(_ note:NSTextField,_ width:CGFloat)->CGFloat {
    note.stringValue.isEmpty ? 0:ceil(note.attributedStringValue.boundingRect(with:NSSize(width:max(1,width-NSTextField.sideInsets),height:400),
                                                                              options:[.usesLineFragmentOrigin]).height)+4
  }

  @discardableResult private func layoutContent(width:CGFloat,apply:Bool)->CGFloat {
    var y:CGFloat=0
    // Profile line
    let actions = [newButton, duplicateButton, renameButton, deleteButton]
    let actionsWidth = actions.reduce(CGFloat.zero) { $0 + max(90, $1.preferredWidth) + 8 } - 8
    let popupWidth = min(max(0, width - 56), min(360, max(220, width - 70 - actionsWidth)))
    if apply {
      profileLabel.frame = NSRect(x: 0, y: y + 8, width: 52, height: 16)
      profilePopup.frame = NSRect(x: 56, y: y, width: popupWidth, height: 32)
    }
    var x = 70 + popupWidth
    for button in actions {
      let w=max(90,button.preferredWidth)
      if x+w>width{x=0;y+=40}
      if apply{button.frame=NSRect(x:x,y:y,width:w,height:32)};x+=w+8
    }
    y+=42
    if let draft=renameDraft {
      let buttonWidth:CGFloat=96
      let gap:CGFloat=8
      let fieldWidth=max(0,width-2*(buttonWidth+gap))
      if apply {
        draft.field.frame=NSRect(x:0,y:y,width:fieldWidth,height:34)
        draft.confirm.frame=NSRect(x:fieldWidth+gap,y:y,width:buttonWidth,height:34)
        draft.cancel.frame=NSRect(x:fieldWidth+buttonWidth+2*gap,y:y,width:buttonWidth,height:34)
      }
      y+=44
    }
    if apply{defaultBox.frame=NSRect(x:0,y:y,width:min(width,420),height:28)}
    if game != nil {
      let gx=min(width,420)+10
      if gx+420<=width {
        if apply{gameLabel.frame=NSRect(x:gx,y:y+3,width:190,height:16);gamePopup.frame=NSRect(x:gx+194,y:y-2,width:min(360,width-gx-194),height:32)}
      } else {
        y+=34
        if apply{gameLabel.frame=NSRect(x:0,y:y+3,width:190,height:16);gamePopup.frame=NSRect(x:194,y:y-2,width:min(360,max(0,width-194)),height:32)}
      }
    }
    y+=36
    let resetWidth=max(150,resetButton.preferredWidth)
    let cardHeight=max(34,noteHeight(cardLabel,max(100,width-resetWidth-12)))
    if apply {
      cardLabel.frame=NSRect(x:0,y:y+8,width:max(100,width-resetWidth-12),height:cardHeight)
      resetButton.frame=NSRect(x:width-resetWidth,y:y,width:resetWidth,height:34)
    }
    y+=cardHeight+14

    // Sections: two columns when wide.
    let columns=width>=760 ? 2:1
    let columnWidth=(width-CGFloat(columns-1)*28)/CGFloat(columns)
    var bottoms=[CGFloat](repeating:y,count:columns)
    func section(_ index:Int,_ build:(CGFloat,inout CGFloat)->Void) {
      let column=bottoms.enumerated().min{$0.element<$1.element}!.offset
      var cy=bottoms[column]
      let cx=CGFloat(column)*(columnWidth+28)
      if apply{headings[index].frame=NSRect(x:cx,y:cy,width:columnWidth,height:16)}
      cy+=24
      build(cx,&cy)
      bottoms[column]=cy+18
    }
    func place(_ view:NSView,_ cx:CGFloat,_ cy:inout CGFloat,_ height:CGFloat,gap:CGFloat=8) {
      guard !view.isHidden else{return}
      if apply{view.frame=NSRect(x:cx,y:cy,width:columnWidth,height:height)};cy+=height+gap
    }
    func note(_ field:NSTextField,_ cx:CGFloat,_ cy:inout CGFloat) {
      let h=noteHeight(field,columnWidth)
      if apply{field.frame=NSRect(x:cx,y:cy,width:columnWidth,height:h)};cy+=h
    }
    section(4){cx,cy in
      place(latencyMode,cx,&cy,32)
      note(latencyNote,cx,&cy)
    }
    section(0){cx,cy in
      place(fanMode,cx,&cy,32)
      place(fanFixed,cx,&cy,TuningSliderRow.height)
      place(fanCurve,cx,&cy,170,gap:10)
      note(fanNote,cx,&cy)
    }
    section(1){cx,cy in
      for row in [coreOffset,memoryOffset,coreMaximum]{place(row,cx,&cy,TuningSliderRow.height)}
      place(amdCurveBox,cx,&cy,28)
      place(amdCore,cx,&cy,180,gap:10)
      place(amdMemory,cx,&cy,120,gap:10)
      note(clockNote,cx,&cy)
    }
    section(2){cx,cy in
      place(power,cx,&cy,TuningSliderRow.height)
      place(temperatureBox,cx,&cy,28)
      place(temperature,cx,&cy,TuningSliderRow.height)
      note(limitNote,cx,&cy)
    }
    section(3){cx,cy in
      if !ledMode.isHidden {
        let modeWidth=min(columnWidth-(ledColor.isHidden ? 0:118),260)
        if apply {
          ledMode.frame=NSRect(x:cx,y:cy,width:max(0,modeWidth),height:32)
          ledColor.frame=NSRect(x:cx+modeWidth+8,y:cy,width:110,height:32)
        }
        cy+=40
      }
      for channel in ledChannels { place(channel,cx,&cy,TuningSliderRow.height) }
      place(ledBrightness,cx,&cy,TuningSliderRow.height)
      if !ledSpeed.isHidden{if apply{ledSpeed.frame=NSRect(x:cx,y:cy,width:160,height:32)};cy+=40}
      note(ledNote,cx,&cy)
    }
    return bottoms.max() ?? y
  }
}
