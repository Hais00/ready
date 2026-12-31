// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore

struct GameOptionsSelection:Equatable {
  let variantID:String
  let engine:GraphicsEngine
  let controllerMode:ControllerInputMode
  let externalGPUSelection:ExternalGPUExecutionSelection?
  let externalGPUSelectionChanged:Bool
  /// The GPU chosen for the in-process engine; nil when the runtime is not the engine.
  var engineGPU:EngineGPUChoice?=nil
  var nativeGPU: NativeGPUChoice?
  /// What draws on the Apple GPU; nil when the runtime is not the engine.
  var engineRenderer: EngineRenderer?
  /// DLSS on MetalFX with D3DMetal; nil when the runtime is not the engine.
  var metalFX: Bool?
  var wineBackend: ReadyWineBackendChoice?
  var linuxVSync: Bool?
  /// Controller profiles for this game; nil when the version does not use Ready's controllers.
  var controllers: GameControllerAssignment?
  /// The chosen version's launch parameters when edited (empty clears them); nil leaves them as saved.
  var launchParameters: LaunchParameters?

  init(
    variantID:String,engine:GraphicsEngine,controllerMode:ControllerInputMode,
    externalGPUSelection:ExternalGPUExecutionSelection?=nil,
    externalGPUSelectionChanged:Bool=false
  ){
    self.variantID=variantID;self.engine=engine;self.controllerMode=controllerMode
    self.externalGPUSelection=externalGPUSelection;self.externalGPUSelectionChanged=externalGPUSelectionChanged
  }
}

private final class OptionsDocument:ReadyListDocument {
  var onKey:((NSEvent)->Bool)?
  override var isFlipped:Bool{true}
  override var acceptsFirstResponder:Bool{true}
  override func becomeFirstResponder()->Bool{true}
  override func keyDown(with event:NSEvent){if onKey?(event) != true{super.keyDown(with:event)}}
}

private final class OptionsButton:NSButton,ReadyListItem {
  var invoke:(()->Void)?,onKey:((NSEvent)->Bool)?,onFocus:(()->Void)?
  var selected=false{didSet{needsDisplay=true;setAccessibilityValue(selected ? 1:0)}}
  var primary=false,showsSelection=false
  var detail=""{didSet{detailLabel.stringValue=detail;setAccessibilityLabel(title+(detail.isEmpty ? "":". "+detail));needsLayout=true}}
  private let titleLabel=NSTextField(wrappingLabelWithString:""),detailLabel=NSTextField(wrappingLabelWithString:"")
  private var hovered=false
  override var isFlipped:Bool{true}
  override var title:String{didSet{titleLabel.stringValue=title;setAccessibilityLabel(title+(detail.isEmpty ? "":". "+detail));needsLayout=true}}
  override var isEnabled:Bool{didSet{needsDisplay=true;needsLayout=true}}
  init(_ text:String,id:String,detail:String="",primary:Bool=false,selection:Bool=false,action:@escaping()->Void){
    super.init(frame:.zero);self.primary=primary;showsSelection=selection;invoke=action
    isBordered=false;focusRingType = .none;setButtonType(.momentaryPushIn);target=self;self.action=#selector(clicked)
    wantsLayer=true;title=text;self.detail=detail;titleLabel.stringValue=text;detailLabel.stringValue=detail
    identifier=NSUserInterfaceItemIdentifier(id);setAccessibilityIdentifier(id);setAccessibilityLabel(text+(detail.isEmpty ? "":". "+detail))
    for label in [titleLabel,detailLabel]{label.setAccessibilityElement(false);label.isSelectable=false;label.maximumNumberOfLines=3;addSubview(label)}
    titleLabel.font = .systemFont(ofSize:14,weight:.semibold);detailLabel.font = .systemFont(ofSize:12)
  }
  required init?(coder:NSCoder){fatalError("init(coder:) is not used")}
  @objc private func clicked(){if isEnabled{invoke?()}}
  override var acceptsFirstResponder:Bool{isEnabled && !isHiddenOrHasHiddenAncestor}
  override func becomeFirstResponder()->Bool{onFocus?();needsDisplay=true;return true}
  override func resignFirstResponder()->Bool{needsDisplay=true;return true}
  override func hitTest(_ point:NSPoint)->NSView?{
    guard !isHidden,bounds.contains(convert(point,from:superview))else{return nil};return self
  }
  override func keyDown(with event:NSEvent){if onKey?(event) != true{super.keyDown(with:event)}}
  override func updateTrackingAreas(){trackingAreas.forEach(removeTrackingArea);addTrackingArea(NSTrackingArea(rect:bounds,options:[.mouseEnteredAndExited,.activeInKeyWindow,.inVisibleRect,.enabledDuringMouseDrag],owner:self,userInfo:nil));super.updateTrackingAreas()}
  override func mouseEntered(with event:NSEvent){hovered=true;needsDisplay=true}
  override func mouseExited(with event:NSEvent){hovered=false;needsDisplay=true}
  override func resetCursorRects(){super.resetCursorRects();if isEnabled{addCursorRect(bounds,cursor:.pointingHand)}}
  override var intrinsicContentSize:NSSize{NSSize(width:ceil((title as NSString).size(withAttributes:[.font:NSFont.systemFont(ofSize:14,weight:.semibold)]).width)+32,height:40)}
  func preferredHeight(width:CGFloat)->CGFloat{
    let available=max(24,width-(showsSelection ? 42:24))
    let main=min(52,ceil(titleLabel.attributedStringValue.boundingRect(with:NSSize(width:available,height:200),options:[.usesLineFragmentOrigin,.usesFontLeading]).height))
    let sub=detail.isEmpty ? 0:min(48,ceil(detailLabel.attributedStringValue.boundingRect(with:NSSize(width:available,height:200),options:[.usesLineFragmentOrigin,.usesFontLeading]).height))+4
    return max(40,main+sub+24)
  }
  override func layout(){
    super.layout();let inset:CGFloat=showsSelection ? 34:12,width=max(0,bounds.width-inset-12)
    let main=min(52,max(17,ceil(titleLabel.attributedStringValue.boundingRect(with:NSSize(width:max(1,width),height:200),options:[.usesLineFragmentOrigin,.usesFontLeading]).height)))
    let sub=detail.isEmpty ? 0:min(48,max(15,ceil(detailLabel.attributedStringValue.boundingRect(with:NSSize(width:max(1,width),height:200),options:[.usesLineFragmentOrigin,.usesFontLeading]).height)))
    let y=max(5,(bounds.height-main-(sub>0 ? sub+4:0))/2)
    titleLabel.frame=NSRect(x:inset,y:y,width:width,height:main);detailLabel.frame=NSRect(x:inset,y:y+main+4,width:width,height:sub);detailLabel.isHidden=detail.isEmpty
    let alpha:CGFloat=isEnabled ? 1:0.43
    titleLabel.textColor=NSColor(white:primary ? 0.06:0.94,alpha:alpha);detailLabel.textColor=NSColor(white:primary ? 0.20:0.65,alpha:alpha)
  }
  override func draw(_ dirtyRect:NSRect){
    let listItem = superview is OptionsDocument
    let focused = !listItem && window?.firstResponder === self
    let tone:CGFloat = listItem ? (selected ? 0.17 : 0.095) : primary ? (isHighlighted ? 0.70:hovered ? 1:0.92):(isHighlighted ? 0.30:selected ? 0.23:hovered && isEnabled ? 0.19:0.115)
    let path=NSBezierPath(roundedRect:bounds.insetBy(dx:1,dy:1),xRadius:8,yRadius:8)
    NSColor(white:tone,alpha:isEnabled ? 1:0.7).setFill();path.fill()
    if focused || (selected && !listItem){NSColor(white:focused ? 0.95:0.48,alpha:isEnabled ? 1:0.35).setStroke();path.lineWidth=focused ? 2:1;path.stroke()}
    if showsSelection{
      let mark=NSRect(x:12,y:bounds.midY-7,width:14,height:14)
      NSColor(white:selected ? 0.95:0.46,alpha:isEnabled ? 1:0.4).setStroke();let circle=NSBezierPath(ovalIn:mark);circle.lineWidth=1.2;circle.stroke()
      if selected{NSColor(white:0.94,alpha:isEnabled ? 1:0.4).setFill();NSBezierPath(ovalIn:mark.insetBy(dx:4,dy:4)).fill()}
    }
  }
  func finish(){invoke=nil;onKey=nil;onFocus=nil;layer?.removeAllAnimations()}
}

/// In-window settings with draft-only state. The owner persists or launches
/// through onCommit, and may report a failure without rebuilding this popup.
final class GameOptionsPopup:NSView {
  var onCommit:((GameOptionsSelection,Bool)->Void)?,onCancel:(()->Void)?,onQuit:(()->Void)?,onAchievements:(()->Void)?
  var onCloudSaves: (() -> Void)?
  private enum Section:String,CaseIterable {case version,graphics,controller,launch
    var title:String{switch self{case .version:return loc("Versione");case .graphics:return loc("Grafica");case .controller:return loc("Controller");case .launch:return loc("Avvio")}}
  }
  /// The three fields of Avvio for one version, as text.
  private struct LaunchDraft:Equatable {var arguments="",environment="",dllOverrides=""}
  private var launchDrafts=[String:LaunchDraft]()
  private let argumentsLabel=NSTextField(labelWithString:loc("Argomenti")),environmentLabel=NSTextField(labelWithString:loc("Variabili d’ambiente · una per riga, NOME=valore")),dllLabel=NSTextField(labelWithString:loc("Override DLL · Wine, es. d3dcompiler_47=n"))
  private let argumentsField=NSTextField(string:""),dllField=NSTextField(string:""),environmentScroll=NSScrollView(),environmentView=NSTextView()
  private let game:Game,running:Bool
  private let initialExternalGPUSelection:ExternalGPUExecutionSelection?
  private let externalGPUSelectionLoadFailed:Bool
  private let admittedExternalGPURequests:[ExternalGPUExecutionRequest]
  private var externalGPUSelection:ExternalGPUExecutionSelection?
  private var externalGPUSelectionChanged=false
  /// In-process engine: one GPU list (Automatica, GPU Apple, each external GPU) replaces the adapter and
  /// local-engine lists, which belong to the old runtimes.
  private let engineGPUOptions:[EngineGPUOption]?
  private var engineGPU:EngineGPUChoice
  private let nativeGPUOptions: [NativeGPUOption]
  private var nativeGPU: NativeGPUChoice
  private var engineRenderer = EngineRenderer.automatic
  private var metalFX = false
  private let cardAttached: Bool
  private let rendererOptions: (EngineRenderer.Wine) -> [EngineRendererOption]
  private var vsyncChoices: [String: Bool] = [:]
  /// Ready's controllers serve the Windows versions that run in the engine.
  private let controllerLibrary: ControllerLibrary?
  private let engineHasControllers: Bool
  private var controllerAssignment: GameControllerAssignment
  private var wineChoices: [String: ReadyWineBackendChoice] = [:]
  private var variantID:String?,engine:GraphicsEngine,windowsController:ControllerInputMode,nativeController:ControllerInputMode
  private var section:Section = .version,finished=false,busy=false,cancelling=false
  private var focusID="game.options.section.version"
  private weak var previousResponder:NSResponder?
  private var attached=false,sectionOffsets=[Section:NSPoint]()
  private let panel=NSView(),leftScroll=NSScrollView(),rightScroll=NSScrollView(),leftDocument=OptionsDocument(),rightDocument=OptionsDocument()
  private let heading=NSTextField(labelWithString:loc("Opzioni del gioco")),gameName=NSTextField(wrappingLabelWithString:""),sectionTitle=NSTextField(labelWithString:""),explanation=NSTextField(wrappingLabelWithString:""),errorLabel=NSTextField(wrappingLabelWithString:"")
  private var sections=[OptionsButton](),choices=[OptionsButton](),cancelButton:OptionsButton!,saveButton:OptionsButton!,playButton:OptionsButton!,quitButton:OptionsButton!,achievementsButton:OptionsButton!
  private var steamCloudButton: OptionsButton!
  override var isFlipped:Bool{true}
  override var acceptsFirstResponder:Bool{!finished}
  init(
    game:Game,selectedVariantID:String?=nil,running:Bool=false,profileID:UUID?=nil,
    savedExternalGPUSelection:ExternalGPUExecutionSelection?=nil,
    externalGPUSelectionLoadFailed:Bool=false,
    admittedExternalGPURequests:[ExternalGPUExecutionRequest]=[],
    engineGPUOptions:[EngineGPUOption]?=nil,savedEngineGPU:EngineGPUChoice = .automatic,
    nativeGPUDevices: [ExternalGPUDeviceInfo] = [], savedNativeGPU: NativeGPUChoice = .automatic,
    rendererOptions: @escaping (EngineRenderer.Wine) -> [EngineRendererOption] = EngineRendererOption.available,
    controllerLibrary:ControllerLibrary?=nil,engineHasControllers:Bool=true
  ){
    self.game=game;self.running=running
    self.controllerLibrary=engineGPUOptions == nil ? nil:controllerLibrary
    self.engineHasControllers=engineHasControllers
    controllerAssignment=profileID.flatMap{controllerLibrary?.games[ControllerLibrary.gameKey(profile:$0,gameID:game.id)]} ?? GameControllerAssignment()
    cardAttached = (engineGPUOptions ?? []).contains { if case .external = $0.choice { true } else { false } }
    if var options=engineGPUOptions{
      if !options.contains(where:{$0.choice==savedEngineGPU}),let saved=EngineGPUOption.unavailable(savedEngineGPU,devices:ExternalGPUMonitor.connectedHardware()){options.append(saved)}
      self.engineGPUOptions=options
    }else{self.engineGPUOptions=nil}
    engineGPU=savedEngineGPU
    nativeGPU = savedNativeGPU
    nativeGPUOptions = NativeGPUOption.available(devices: nativeGPUDevices, saved: savedNativeGPU)
    // As they are now: D3DMetal's installation can end while this is open.
    let renderers = [EngineRenderer.Wine.darwin: rendererOptions(.darwin), .linux: rendererOptions(.linux)]
    self.rendererOptions = { renderers[$0] ?? [] }
    if let profileID {
      engineRenderer = EngineRendererChoice.load(profile: profileID, gameID: game.id)
      metalFX = EngineRendererChoice.metalFX(profile: profileID, gameID: game.id)
    }
    if let profileID, engineGPUOptions != nil, ReadyLinuxWineProfile.isPackaged {
      for item in game.variants {
        wineChoices[item.id] = ReadyWineBackendChoice.load(profileID, game, item)
        vsyncChoices[item.id] = ReadyWineBackendChoice.vsyncEnabled(profileID, game, item)
      }
    }
    initialExternalGPUSelection=savedExternalGPUSelection;externalGPUSelection=savedExternalGPUSelection
    self.externalGPUSelectionLoadFailed=externalGPUSelectionLoadFailed
    self.admittedExternalGPURequests=admittedExternalGPURequests.filter{
      guard let profileID else{return false}
      return $0.selection.profileID==profileID && $0.selection.gameID==game.id
    }
    engine=game.engine;windowsController=game.controllerInputMode ?? .automatic
    nativeController=game.controllerInputMode == .gameInput ? .gameInput:.automatic
    variantID=game.variants.first(where:{$0.id==selectedVariantID})?.id ?? game.currentVariant?.id
    super.init(frame:.zero);wantsLayer=true;autoresizingMask=[.width,.height];layer?.backgroundColor=NSColor.black.withAlphaComponent(0.35).cgColor;layer?.zPosition=600
    identifier=NSUserInterfaceItemIdentifier("game.options");setAccessibilityIdentifier("game.options")
    panel.identifier=NSUserInterfaceItemIdentifier("game.options.panel");panel.wantsLayer=true;panel.layer?.backgroundColor=NSColor(white:0.065,alpha:1).cgColor;panel.layer?.cornerRadius=14;panel.layer?.borderWidth=1;panel.layer?.borderColor=NSColor(white:0.30,alpha:1).cgColor;panel.layer?.masksToBounds=true;addSubview(panel)
    // The panel uses flipped document coordinates, independent of its NSView.
    panel.isHidden=false;gameName.stringValue=String(game.title.prefix(512));gameName.maximumNumberOfLines=2
    heading.font = .systemFont(ofSize:23,weight:.semibold);gameName.font = .systemFont(ofSize:14);sectionTitle.font = .systemFont(ofSize:19,weight:.semibold)
    for label in [heading,gameName,sectionTitle,explanation,errorLabel]{label.textColor=NSColor(white:0.94,alpha:1);panel.addSubview(label)}
    gameName.textColor=NSColor(white:0.65,alpha:1);explanation.font = .systemFont(ofSize:13);explanation.textColor=NSColor(white:0.70,alpha:1);errorLabel.font = .systemFont(ofSize:12);errorLabel.textColor=NSColor(white:0.94,alpha:1);errorLabel.isHidden=true;errorLabel.isSelectable=true
    for scroll in [leftScroll,rightScroll]{scroll.drawsBackground=false;scroll.contentView.drawsBackground=false;scroll.hasVerticalScroller=true;scroll.autohidesScrollers=true;scroll.scrollerStyle = .overlay;scroll.automaticallyAdjustsContentInsets=false;scroll.contentInsets=NSEdgeInsets(top:0,left:0,bottom:0,right:0);panel.addSubview(scroll)}
    leftScroll.documentView=leftDocument;rightScroll.documentView=rightDocument
    rightDocument.addSubview(sectionTitle);rightDocument.addSubview(explanation)
    setUpLaunchEditors()
    leftDocument.identifier=NSUserInterfaceItemIdentifier("game.options.sections");rightDocument.identifier=NSUserInterfaceItemIdentifier("game.options.choices")
    sections=Section.allCases.map{item in
      let button=makeButton(item.title,id:"game.options.section."+item.rawValue){[weak self]in self?.selectSection(item,enter:true)};leftDocument.addSubview(button);return button
    }
    cancelButton=makeButton(running ? loc("Chiudi"):loc("Annulla"),id:"game.options.cancel"){[weak self]in self?.cancel()}
    saveButton=makeButton(loc("Salva"),id:"game.options.save"){[weak self]in self?.commit(launch:false)}
    playButton=makeButton(loc("Salva e gioca"),id:"game.options.play",primary:true){[weak self]in self?.commit(launch:true)}
    quitButton=makeButton(loc("Chiudi gioco"),id:"game.options.quit",primary:true){[weak self]in self?.quit()}
    let achievementsTitle = game.store == .epic ? loc("Obiettivi Epic") : loc("Obiettivi Steam")
    achievementsButton=makeButton(achievementsTitle,id:"game.options.achievements"){[weak self]in guard let self,!self.busy else{return};self.onAchievements?()}
    achievementsButton.isHidden=(game.store != .steam && game.store != .epic)
    let cloudTitle = game.store == .epic ? "Epic Cloud" : "Steam Cloud"
    let cloudID = game.store == .epic ? "game.options.epic-cloud" : "game.options.steam-cloud"
    steamCloudButton = makeButton(cloudTitle, id: cloudID) { [weak self] in
      guard let self, !self.busy else { return }
      self.onCloudSaves?()
    }
    steamCloudButton.isHidden = (game.store != .steam && game.store != .epic) || running
    for button in [cancelButton,saveButton,playButton,quitButton,achievementsButton,steamCloudButton]{panel.addSubview(button!)}
    rightDocument.onKey={[weak self]event in self?.handleKey(event) ?? false}
    buildChoices();refreshState()
  }
  required init?(coder:NSCoder){fatalError("init(coder:) is not used")}
  private var variant:GameVariant?{game.variants.first{$0.id==variantID}}
  private let graphicsChoices:[GraphicsEngine]=[.automatic,.vulkanKosmic,.d3dMetal]
  private var effectiveController:ControllerInputMode{variant?.platform == .macOS ? nativeController:windowsController}
  var selection:GameOptionsSelection?{variant.map{
    var value=GameOptionsSelection(
      variantID:$0.id,engine:engine,controllerMode:effectiveController,
      externalGPUSelection:externalGPUSelection,externalGPUSelectionChanged:externalGPUSelectionChanged)
    if $0.platform == .macOS { value.nativeGPU = nativeGPU }
    else if engineGPUOptions != nil{value.engineGPU=engineGPU;value.engineRenderer=engineRenderer;value.metalFX=metalFX}
    value.wineBackend = wineChoices[$0.id]
    if value.wineBackend == .linuxV1 { value.linuxVSync = vsyncChoices[$0.id] }
    if controllerProfilesAvailable { value.controllers = controllerAssignment }
    return value
  }}
  private func makeButton(_ title:String,id:String,detail:String="",primary:Bool=false,choice:Bool=false,action:@escaping()->Void)->OptionsButton{
    let button=OptionsButton(title,id:id,detail:detail,primary:primary,selection:choice,action:action)
    button.onKey={[weak self]event in self?.handleKey(event) ?? false}
    button.onFocus={[weak self]in self?.focusID=id}
    return button
  }
  private func setUpLaunchEditors(){
    for label in [argumentsLabel,environmentLabel,dllLabel]{label.font = .systemFont(ofSize:12,weight:.semibold);label.textColor=NSColor(white:0.80,alpha:1);rightDocument.addSubview(label)}
    for (field,id) in [(argumentsField,"game.options.launch.arguments"),(dllField,"game.options.launch.dll")]{
      field.font = .monospacedSystemFont(ofSize:12,weight:.regular);field.isBordered=true;field.drawsBackground=true
      field.backgroundColor=NSColor(white:0.12,alpha:1);field.textColor=NSColor(white:0.94,alpha:1);field.focusRingType = .none
      field.lineBreakMode = .byTruncatingTail;field.usesSingleLineMode=true;field.cell?.isScrollable=true
      field.identifier=NSUserInterfaceItemIdentifier(id);field.setAccessibilityIdentifier(id);rightDocument.addSubview(field)
    }
    argumentsField.placeholderString=loc("run \"Z:\\Giochi\\gioco.exe\" --execute")
    dllField.placeholderString="d3dcompiler_47=n"
    argumentsField.setAccessibilityLabel(loc("Argomenti di avvio"));dllField.setAccessibilityLabel(loc("Override DLL di Wine"))
    environmentView.font = .monospacedSystemFont(ofSize:12,weight:.regular);environmentView.textColor=NSColor(white:0.94,alpha:1)
    environmentView.backgroundColor=NSColor(white:0.12,alpha:1);environmentView.insertionPointColor = .white
    environmentView.isRichText=false;environmentView.isAutomaticQuoteSubstitutionEnabled=false;environmentView.isAutomaticDashSubstitutionEnabled=false
    environmentView.isAutomaticTextReplacementEnabled=false;environmentView.isAutomaticSpellingCorrectionEnabled=false;environmentView.isContinuousSpellCheckingEnabled=false
    environmentView.isVerticallyResizable=true;environmentView.isHorizontallyResizable=false;environmentView.textContainer?.widthTracksTextView=true
    environmentView.setAccessibilityIdentifier("game.options.launch.environment");environmentView.setAccessibilityLabel(loc("Variabili d’ambiente"))
    environmentScroll.documentView=environmentView;environmentScroll.hasVerticalScroller=true;environmentScroll.autohidesScrollers=true
    environmentScroll.borderType = .bezelBorder;environmentScroll.drawsBackground=false;rightDocument.addSubview(environmentScroll)
    for field in [argumentsField,dllField]{field.target=self;field.action=#selector(launchFieldChanged)}
    showLaunchEditors(false)
  }
  @objc private func launchFieldChanged(){storeLaunchDraft();refreshState()}
  private var launchEditors:[NSView]{[argumentsLabel,argumentsField,environmentLabel,environmentScroll,dllLabel,dllField]}
  private func showLaunchEditors(_ shown:Bool){launchEditors.forEach{$0.isHidden = !shown}}
  /// The saved parameters of a version as the three fields show them.
  private func savedLaunchDraft(_ id:String)->LaunchDraft{
    guard let item=game.variants.first(where:{$0.id==id}),let saved=game.launchParameters(for:item)else{return LaunchDraft()}
    return LaunchDraft(arguments:LaunchParameters.formatArguments(saved.arguments),environment:LaunchParameters.formatEnvironment(saved.environment),dllOverrides:saved.dllOverrides)
  }
  private func launchDraft(_ id:String)->LaunchDraft{launchDrafts[id] ?? savedLaunchDraft(id)}
  /// Keeps what the fields hold as the current version's draft while they are shown.
  private func storeLaunchDraft(){
    guard section == .launch,let id=variantID else{return}
    launchDrafts[id]=LaunchDraft(arguments:argumentsField.stringValue,environment:environmentView.string,dllOverrides:dllField.stringValue)
  }
  private func loadLaunchDraft(){
    guard let id=variantID else{return}
    let draft=launchDraft(id);argumentsField.stringValue=draft.arguments;environmentView.string=draft.environment;dllField.stringValue=draft.dllOverrides
  }
  /// The current version's edited parameters, nil when unchanged; throws what is wrong with them.
  private func editedLaunchParameters()throws->LaunchParameters?{
    storeLaunchDraft()
    guard let id=variantID,let draft=launchDrafts[id],draft != savedLaunchDraft(id)else{return nil}
    var value=try LaunchParameters.parse(arguments:draft.arguments,environment:draft.environment,dllOverrides:draft.dllOverrides)
    if variant?.platform == .macOS{value.dllOverrides=""}
    return value
  }
  private var launchSummary:String{
    guard let id=variantID else{return loc("Nessuno")}
    let draft=launchDraft(id)
    guard let value=try? LaunchParameters.parse(arguments:draft.arguments,environment:draft.environment,dllOverrides:draft.dllOverrides)else{return loc("Da correggere")}
    var parts=[String]()
    if !value.arguments.isEmpty{parts.append(value.arguments.count == 1 ? loc("1 argomento"):loc("%1$@ argomenti", "\(value.arguments.count)"))}
    if !value.environment.isEmpty{parts.append(value.environment.count == 1 ? loc("1 variabile"):loc("%1$@ variabili", "\(value.environment.count)"))}
    if !value.dllOverrides.isEmpty{parts.append(loc("override DLL"))}
    return parts.isEmpty ? loc("Nessun parametro"):parts.joined(separator:" · ")
  }
  private func buildChoices(){
    choices.forEach{$0.finish();$0.removeFromSuperview()};choices.removeAll()
    showLaunchEditors(section == .launch)
    if section == .launch{loadLaunchDraft()}
    sectionTitle.stringValue=section.title
    switch section{
    case .version:
      for item in game.variants{
        let detail=item.installed ? loc("Installato"):loc("Da installare")
        choices.append(makeButton(item.title,id:"game.options.variant."+item.id,detail:detail,choice:true){[weak self]in self?.chooseVariant(item.id)})
      }
    case .graphics where variant?.platform == .macOS:
      for (index, option) in nativeGPUOptions.enumerated() {
        choices.append(makeButton(option.title, id: "game.options.native.gpu.\(index)", detail: option.detail,
                                  choice: true) { [weak self] in
          guard let self, !self.running, !self.busy, self.variant?.platform == .macOS else { return }
          self.nativeGPU = option.choice
          self.clearError()
          self.refreshState()
        })
      }
    case .graphics where engineGPUOptions != nil:
      if let variant, ReadyLinuxWineProfile.isPackaged, ReadyLinuxWineProfile.applies(to: game, variant: variant) {
        for item in ReadyWineBackendChoice.allCases {
          choices.append(makeButton(item.title, id: "game.options.wine." + item.rawValue, detail: item.detail,
            choice: true) { [weak self] in
              guard let self, !self.running, !self.busy else { return }
              self.wineChoices[variant.id] = item
              self.clearError()
              self.refreshState()
            })
        }
        choices.append(makeButton("VSync", id: "game.options.linux.vsync", choice: true) { [weak self] in
          guard let self, !self.running, !self.busy, self.hasLinuxVSync,
                self.wineChoices[variant.id] == .linuxV1 else { return }
          self.vsyncChoices[variant.id] = !(self.vsyncChoices[variant.id] ?? true)
          self.clearError()
          self.refreshState()
        })
      }
      for(index,option)in (engineGPUOptions ?? []).enumerated(){
        choices.append(makeButton(option.title,id:"game.options.gpu.\(index)",detail:option.detail,choice:true){[weak self]in self?.chooseEngineGPU(option.choice)})
      }
      // Every renderer of either Wine: the ones that do not apply to the current choices are hidden.
      for item in EngineRenderer.allCases {
        guard let option = (rendererOptions(.darwin) + rendererOptions(.linux)).first(where: { $0.choice == item }) else { continue }
        choices.append(makeButton(option.title, id: "game.options.renderer." + item.rawValue, detail: option.detail, choice: true) { [weak self] in
          guard let self, !self.running, !self.busy, self.variant?.platform == .windows else { return }
          self.engineRenderer = item
          self.clearError()
          self.refreshState()
        })
      }
      choices.append(makeButton("DLSS", id: "game.options.metalfx", choice: true) { [weak self] in
        guard let self, !self.running, !self.busy, self.offersMetalFX else { return }
        self.metalFX.toggle()
        self.clearError()
        self.refreshState()
      })
    case .graphics:
      choices.append(makeButton(
        loc("GPU Apple · locale"),id:"game.options.adapter.local",
        detail:"",choice:true
      ){[weak self]in self?.chooseLocalGPU()})
      for request in admittedExternalGPURequests{
        let selection=request.selection
        let label=externalGPUChoiceLabel(request)
        choices.append(makeButton(
          label.title,id:externalGPUChoiceID(selection),detail:label.detail,choice:true
        ){[weak self]in self?.chooseExternalGPU(selection)})
      }
      if let savedExternalGPUSelection,
        !admittedExternalGPURequests.contains(where:{$0.selection==savedExternalGPUSelection}){
        let label=externalGPUChoiceLabel(forUnavailable:savedExternalGPUSelection)
        choices.append(makeButton(
          label.title,id:"game.options.adapter.saved-unavailable",detail:label.detail,choice:true
        ){})
      }
      for item in graphicsChoices{
        choices.append(makeButton(
          loc("Motore locale · %1$@", "\(item.title)"),id:"game.options.engine."+item.rawValue,
          detail:item == .d3dMetal ? loc("Percorso Apple locale in valutazione."):loc("Motore usato quando è selezionata Apple in locale."),choice:true
        ){[weak self]in self?.chooseEngine(item)})
      }
    case .controller where controllerProfilesAvailable:
      let library=controllerLibrary!
      choices.append(makeButton(loc("Profilo predefinito"),id:"game.options.controller-profile.default",detail:loc("Ogni controller usa il profilo predefinito del suo tipo."),choice:true){[weak self]in self?.chooseControllerProfile(nil)})
      for family in ControllerFamily.allCases{
        // The default is already the first choice, unless this game names it on purpose.
        for item in library.profiles(family) where item.id != library.defaultProfile(family).id || controllerAssignment.profiles.values.contains(item.id){
          choices.append(makeButton(item.name,id:"game.options.controller-profile."+item.id.uuidString,detail:loc("Solo per %1$@ · il gioco vede un controller %2$@.", "\(family.title)", "\((usesLinuxWine ? .xbox360:item.identity).title)"),choice:true){[weak self]in self?.chooseControllerProfile(item)})
        }
      }
      choices.append(makeButton(loc("Controller disattivato"),id:"game.options.controller-profile.off",detail:loc("Il gioco non riceve nulla dai controller. Il tasto PS o Xbox apre comunque l’interfaccia di Ready."),choice:true){[weak self]in
        guard let self,!self.running,!self.busy else{return}
        self.controllerAssignment.disabled=true;self.clearError();self.refreshState()
      })
      for item in usesLinuxWine ? []:ControllerInputMode.engineModes{
        choices.append(makeButton(loc("Libreria XInput · %1$@", "\(item.engineTitle)"),id:"game.options.controller."+item.rawValue,detail:item.engineDetail,choice:true){[weak self]in self?.chooseController(item)})
      }
    case .controller:
      for item in controllerModes{
        let detail:String
        switch item{case .automatic:detail=loc("Usa la gestione compatibile con il gioco e l’overlay.");case .gameInput:detail=loc("Lascia al gioco la gestione del controller.");case .forceBuiltin:detail=loc("XInput Wine, disponibile solo per Windows.")}
        choices.append(makeButton({let rest=item.title.components(separatedBy:" · ").dropFirst().joined(separator:" · ");return rest.isEmpty ? item.title:rest}(),id:"game.options.controller."+item.rawValue,detail:detail,choice:true){[weak self]in self?.chooseController(item)})
      }
    case .launch:break
    }
    choices.forEach{rightDocument.addSubview($0)}
  }
  private func refreshState(){
    guard !finished else{return}
    for(index,item)in Section.allCases.enumerated(){
      sections[index].selected=item==section
      switch item{
      case .version:sections[index].detail=variant?.title ?? loc("Nessuna versione")
      case .graphics:
        if variant?.platform == .macOS {
          sections[index].detail = nativeGPUOptions.first { $0.choice == nativeGPU }?.title ?? loc("Automatica")
        }
        else if let options=engineGPUOptions{sections[index].detail=options.first(where:{$0.choice==engineGPU})?.title ?? loc("Automatica")}
        else if externalGPUSelection != nil{sections[index].detail=loc("GPU Vulkan esterna")}
        else{sections[index].detail=engineName(engine)}
      case .controller where controllerProfilesAvailable:sections[index].detail=controllerSummary
      case .controller where controllerLibrary != nil && (variant?.platform == .macOS || !engineHasControllers):sections[index].detail=loc("Gestito da macOS")
      case .controller:sections[index].detail=effectiveController == .automatic ? loc("Automatico"):effectiveController == .gameInput ? loc("Input del gioco"):"XInput Wine"
      case .launch:sections[index].detail=launchSummary
      }
    }
    let editable = !running && !busy && variant != nil
    argumentsField.isEditable=editable;environmentView.isEditable=editable
    dllField.isEditable=editable && variant?.platform != .macOS
    dllField.textColor=NSColor(white:dllField.isEditable ? 0.94:0.5,alpha:1)
    for(index,button)in choices.enumerated(){
      switch section{
      case .version:button.selected=game.variants[index].id==variantID;button.isEnabled = !running && !busy
      case .graphics where variant?.platform == .macOS:
        button.selected = nativeGPUOptions[index].choice == nativeGPU
        button.isEnabled = !running && !busy
      case .graphics where engineGPUOptions != nil:
        let isWindows=variant?.platform == .windows
        button.isHidden = !isWindows
        let id = button.identifier?.rawValue ?? ""
        if id == "game.options.linux.vsync", let variant {
          button.isHidden = !isWindows || !hasLinuxVSync
          let enabled = vsyncChoices[variant.id] ?? true
          button.title = enabled ? loc("VSync · attivo") : loc("VSync · disattivato se supportato")
          button.detail = usesAppleGPU
            ? (enabled ? loc("Sincronizza il gioco con lo schermo del Mac.") : loc("Mostra ogni immagine appena è pronta. Può causare tagli nell’immagine."))
            : enabled ? loc("Sincronizza il gioco con il monitor esterno.") :
            loc("Richiede il cambio immediato su KMS. Può causare tagli nell’immagine. Se non disponibile resta attivo.")
          button.selected = enabled
        } else if id.hasPrefix("game.options.wine."), let variant {
          button.selected = wineChoices[variant.id].map { id == "game.options.wine." + $0.rawValue } ?? false
        } else if id.hasPrefix("game.options.renderer.") {
          let shown = usesAppleGPU ? rendererOptions(usesLinuxWine ? .linux : .darwin) : []
          let option = shown.first { id == "game.options.renderer." + $0.choice.rawValue }
          button.isHidden = !isWindows || option == nil
          if let option { button.detail = option.detail }
          // A choice made for the other Wine acts as Automatic in this one.
          let effective = shown.contains { $0.choice == engineRenderer } ? engineRenderer : .automatic
          button.selected = id == "game.options.renderer." + effective.rawValue
        } else if id == "game.options.metalfx" {
          button.isHidden = !offersMetalFX
          button.title = metalFX ? loc("DLSS con MetalFX · attivo") : loc("DLSS con MetalFX · disattivato")
          button.detail = loc("Nei giochi a 64 bit con DLSS usa l’upscaling di Apple. Vale quando disegna D3DMetal.")
          button.selected = metalFX
        } else {
          button.selected = isWindows && (engineGPUOptions ?? []).enumerated().contains {
            id == "game.options.gpu.\($0.offset)" && $0.element.choice == engineGPU
          }
        }
        button.isEnabled = !running && !busy && isWindows
      case .graphics:
        let selectedVariant=variant
        let isWindows=selectedVariant?.platform == .windows
        if button.identifier?.rawValue=="game.options.adapter.local"{
          button.detail=loc("Seleziona Apple in locale per rimuovere la preferenza GPU esterna.")
          button.selected=externalGPUSelection==nil
          button.isEnabled = !running && !busy && isWindows
        }else if button.identifier?.rawValue.hasPrefix("game.options.adapter.external.")==true{
          let selection=admittedExternalGPURequests.first(where:{externalGPUChoiceID($0.selection)==button.identifier?.rawValue})?.selection
          button.isHidden = !isWindows
          button.selected=isWindows && selection==externalGPUSelection
          button.isEnabled = !running && !busy && isWindows
        }else if button.identifier?.rawValue=="game.options.adapter.saved-unavailable"{
          button.isHidden = !isWindows
          button.selected=isWindows && externalGPUSelection==initialExternalGPUSelection && externalGPUSelection != nil
          button.isEnabled=false
        }else{
          let engineID=button.identifier?.rawValue.replacingOccurrences(of:"game.options.engine.",with:"") ?? ""
          button.isHidden = !isWindows
          button.selected=graphicsChoices.first(where:{$0.rawValue==engineID})==engine
          button.isEnabled = !running && !busy && isWindows
        }
      case .controller where controllerProfilesAvailable:
        let id=button.identifier?.rawValue ?? ""
        button.isEnabled = !running && !busy
        if let mode=ControllerInputMode.allCases.first(where:{id=="game.options.controller."+$0.rawValue}){button.selected=mode==effectiveController.engineMode}
        else if id.hasSuffix(".off"){button.selected=controllerAssignment.disabled}
        else if id.hasSuffix(".default"){button.selected=controllerAssignment.isDefault}
        else{button.selected = !controllerAssignment.disabled && controllerAssignment.profiles.values.contains{id.hasSuffix($0.uuidString)}}
      case .controller:let mode=controllerModes[index];button.selected=mode==(controllerModes.contains(effectiveController) ? effectiveController:.automatic);button.isEnabled = !running && !busy && variant != nil && !(variant?.platform == .macOS && mode == .forceBuiltin)
      case .launch:break
      }
    }
    if running{explanation.stringValue=loc("Gioco in esecuzione. Le opzioni sono consultabili; chiudi il gioco per modificarle.")}
    else if variant==nil{explanation.stringValue=loc("Nessuna versione disponibile per questo gioco.")}
    else if section == .launch{explanation.stringValue=variant?.platform == .macOS ? loc("Parametri aggiunti a ogni avvio di questo eseguibile per Mac, in questo profilo. Gli argomenti seguono quelli del gioco; le variabili di Ready non si possono cambiare."):loc("Parametri aggiunti a ogni avvio di questo eseguibile, in questo profilo. Gli argomenti seguono quelli del gioco, separati da spazi; usa le virgolette per i percorsi con spazi. Le variabili e le DLL che Ready imposta da sé restano di Ready.")}
    else if section == .graphics && variant?.platform == .macOS{explanation.stringValue=loc("La traduzione da Metal a Vulkan è sperimentale. Richiede un gioco compatibile e la GPU esterna selezionata.")}
    else if section == .controller && controllerProfilesAvailable && usesLinuxWine{explanation.stringValue=loc("Scegli come si comportano i controller in questo gioco. Con Wine Linux x64 il gioco vede sempre un controller Xbox: levette, grilletti, pulsanti e vibrazione funzionano, mentre touchpad, sensori e grilletti adattivi non arrivano al gioco. Calibrazione e profili restano gli stessi.")}
    else if section == .controller && controllerProfilesAvailable{explanation.stringValue=loc("Scegli come si comportano i controller in questo gioco. La calibrazione resta quella di ogni controller. I profili si creano in Impostazioni › Controller; un profilo scelto qui vale per il suo tipo di controller, gli altri tipi usano il predefinito.")}
    else if section == .controller && controllerLibrary != nil && variant?.platform == .macOS{explanation.stringValue=loc("I profili dei controller sono disponibili per i giochi Windows. Questa versione per Mac legge i controller direttamente da macOS.")}
    else if section == .controller && controllerLibrary != nil && !engineHasControllers{explanation.stringValue=loc("Questo motore non supporta i controller di Ready. Durante il gioco Ready li restituisce a macOS e il motore li legge da lì, senza profili né calibrazione. Aggiorna il motore per usarli.")}
    else if section == .controller && variant?.platform == .macOS{explanation.stringValue=loc("Automatico e Input del gioco si applicano a macOS. Forza XInput Wine è disponibile solo per Windows.")}
    else if section == .graphics, let variant, engineGPUOptions != nil,
      ReadyLinuxWineProfile.isPackaged, ReadyLinuxWineProfile.applies(to: game, variant: variant) {
      explanation.stringValue = loc("Scegli Wine e la GPU per questa versione. I salvataggi sono separati per ambiente. EAC v2 non è supportato.")
    }
    else if section == .graphics && engineGPUOptions != nil{explanation.stringValue=usesAppleGPU && !rendererOptions(.darwin).isEmpty
      ? loc("Scegli la GPU per la versione Windows e che cosa disegna il gioco sulla GPU Apple.")
      : loc("Scegli la GPU per la versione Windows. Il motore di Ready usa Direct3D su Vulkan con la GPU scelta. Configura l’uscita video in Libreria › Motori.")}
    else if section == .graphics && externalGPUSelectionLoadFailed{explanation.stringValue=loc("Non è possibile leggere la preferenza GPU esterna. Seleziona Apple in locale e salva per rimuoverla.")}
    else if section == .graphics && admittedExternalGPURequests.isEmpty && externalGPUSelection==nil{explanation.stringValue=loc("Nessuna GPU esterna è disponibile per questo gioco. Se una preferenza GPU esterna salvata non è disponibile, l’avvio non passerà automaticamente al percorso locale.")}
    else{explanation.stringValue=section == .version ? loc("Scegli la versione del gioco. Le modifiche si applicano solo al salvataggio."):section == .graphics ? loc("Scegli Apple in locale o una GPU esterna per la versione Windows. La preferenza del motore locale resta separata."):loc("La modalità scelta si applica dal prossimo avvio.")}
    saveButton.isHidden=running;playButton.isHidden=running || variant==nil;quitButton.isHidden = !running
    saveButton.isEnabled = !busy && variant != nil;playButton.isEnabled=saveButton.isEnabled;quitButton.isEnabled = !busy
    steamCloudButton.isEnabled = !busy
    playButton.title=variant?.installed == false ? loc("Salva e installa"):loc("Salva e gioca")
    needsLayout=true;layoutSubtreeIfNeeded()
  }
  private func engineName(_ engine:GraphicsEngine)->String{switch engine{case .automatic:return loc("Automatico");case .dxmtMetal:return "DXMT";case .d3dMetal:return "D3DMetal";case .dxvkKosmic:return "DXVK · KosmicKrisp";case .dxvkMolten:return "DXVK · MoltenVK";case .vkd3dKosmic:return "VKD3D · KosmicKrisp";case .vulkanKosmic:return "Vulkan · KosmicKrisp";case .vulkanMolten:return "Vulkan · MoltenVK";case .wineD3D:return "WineD3D"}}
  private var savedExternalGPUSelection:ExternalGPUExecutionSelection?{initialExternalGPUSelection}
  private func externalGPUChoiceID(_ selection:ExternalGPUExecutionSelection)->String{
    "game.options.adapter.external.\(selection.adapterUUID).\(selection.route.rawValue).\(selection.presentationMode.rawValue)"
  }
  private func externalGPUChoiceLabel(_ request:ExternalGPUExecutionRequest)->(title:String,detail:String){
    guard let snapshot=request.snapshot,let provider=snapshot.provider else{return (loc("GPU Vulkan esterna"),loc("GPU esterna"))}
    let vendor=snapshot.identity.vendor == .amd ? "AMD":"NVIDIA"
    let route:String
    switch request.selection.route{case .nativeVulkan:route=loc("Vulkan nativo");case .dxvk:route="DXVK";case .vkd3dProton:route="VKD3D-Proton"}
    let driver:String
    switch provider.guestDriver{case .amdRADV:driver="RADV";case .nvidiaProprietary:driver=loc("driver NVIDIA");case .nvidiaNVK:driver="NVK"}
    return ("\(vendor) · \(snapshot.identity.model) · \(route)",loc("GPU Vulkan esterna · %1$@", driver))
  }
  private func externalGPUChoiceLabel(forUnavailable selection:ExternalGPUExecutionSelection)->(title:String,detail:String){
    let route:String
    switch selection.route{case .nativeVulkan:route=loc("Vulkan nativo");case .dxvk:route="DXVK";case .vkd3dProton:route="VKD3D-Proton"}
    return (loc("GPU esterna salvata · %1$@", route),loc("Non disponibile ora. L’avvio non passerà automaticamente alla GPU locale."))
  }
  private func selectSection(_ value:Section,enter:Bool){
    guard !finished else{return}
    if value != section{storeLaunchDraft();sectionOffsets[section]=rightScroll.contentView.bounds.origin;section=value;buildChoices();refreshState();let origin=sectionOffsets[value] ?? .zero;rightScroll.contentView.scroll(to:rightScroll.contentView.constrainBoundsRect(NSRect(origin:origin,size:rightScroll.contentView.bounds.size)).origin)}
    if enter{focusRight()}
  }
  private func chooseVariant(_ value:String){
    guard !running,!busy,let selected=game.variants.first(where:{$0.id==value})else{return}
    storeLaunchDraft();variantID=value;if section == .launch{loadLaunchDraft()}
    if selected.platform == .macOS{
      self.externalGPUSelection=initialExternalGPUSelection;externalGPUSelectionChanged=false
    }
    clearError();refreshState()
  }
  private func chooseEngineGPU(_ value:EngineGPUChoice){guard !running,!busy,variant?.platform == .windows else{return};engineGPU=value;clearError();refreshState()}
  private func chooseEngine(_ value:GraphicsEngine){guard !running,!busy,variant?.platform == .windows else{return};engine=value;clearError();refreshState()}
  private func chooseLocalGPU(){guard !running,!busy,variant?.platform == .windows else{return};externalGPUSelection=nil;externalGPUSelectionChanged=true;clearError();refreshState()}
  private func chooseExternalGPU(_ value:ExternalGPUExecutionSelection){
    guard !running,!busy,variant?.platform == .windows,
      admittedExternalGPURequests.contains(where:{$0.selection==value})else{return}
    externalGPUSelection=value;externalGPUSelectionChanged=true;clearError();refreshState()
  }
  /// Without profiles: an engine that has no controllers of Ready still chooses its XInput.
  private var controllerModes:[ControllerInputMode]{
    controllerLibrary != nil && variant?.platform == .windows ? ControllerInputMode.engineModes:ControllerInputMode.allCases
  }
  private var controllerProfilesAvailable:Bool{
    guard controllerLibrary != nil,let variant,variant.platform == .windows else{return false}
    return engineHasControllers || usesLinuxWine
  }
  /// The Linux Wine takes the virtual controllers from a socket that knows only Xbox pads.
  private var usesLinuxWine:Bool{variant.map{wineChoices[$0.id] == .linuxV1} ?? false}
  /// No card draws this game with the choices as they are: only then is there a renderer to choose.
  private var usesAppleGPU: Bool {
    engineGPU == .apple || engineGPU == .automatic && !cardAttached
  }
  /// Only where D3DMetal can draw the game.
  private var offersMetalFX: Bool {
    variant?.platform == .windows && usesAppleGPU && !usesLinuxWine && engineRenderer != .vulkan
      && rendererOptions(.darwin).contains { $0.choice == .d3dMetal }
  }
  /// DXMT follows the screen by itself.
  private var hasLinuxVSync: Bool {
    guard usesLinuxWine else { return false }
    return !usesAppleGPU || rendererOptions(.linux).contains { $0.choice == .vulkan } && engineRenderer != .dxmt
  }
  private var controllerSummary:String{
    if controllerAssignment.disabled{return loc("Disattivato")}
    let names=controllerAssignment.profiles.values.compactMap{controllerLibrary?.profile($0)?.name}.sorted()
    return names.isEmpty ? loc("Profilo predefinito"):names.joined(separator:", ")
  }
  private func chooseControllerProfile(_ profile:ControllerProfile?){
    guard !running,!busy else{return}
    controllerAssignment.disabled=false
    if let profile{
      let family=profile.family.rawValue
      controllerAssignment.profiles[family]=controllerAssignment.profiles[family]==profile.id ? nil:profile.id
    }else{controllerAssignment.profiles=[:]}
    clearError();refreshState()
  }
  private func chooseController(_ value:ControllerInputMode){
    guard !running,!busy,let variant,!(variant.platform == .macOS && value == .forceBuiltin)else{return}
    if variant.platform == .macOS{nativeController=value}else{windowsController=value};clearError();refreshState()
  }
  private func commit(launch:Bool){
    guard !finished,!running,!busy,var selection else{return}
    do{selection.launchParameters=try editedLaunchParameters()}catch{
      if section != .launch{selectSection(.launch,enter:false)}
      showError(locError(error));return
    }
    guard let callback=onCommit else{showError(loc("Il salvataggio delle opzioni non è disponibile."));return}
    busy=true;refreshState();callback(selection,launch)
  }
  private func quit(){
    guard !finished,running,!busy else{return}
    guard let callback=onQuit else{showError(loc("La chiusura del gioco non è disponibile."));return}
    busy=true;refreshState();callback()
  }
  private func cancel(){guard !finished,!cancelling else{return};cancelling=true;let callback=onCancel;callback?();if !finished{finish()}}
  private func clearError(){errorLabel.stringValue="";errorLabel.isHidden=true}
  func showError(_ message:String){guard !finished else{return};busy=false;errorLabel.stringValue=String(message.prefix(1000));errorLabel.isHidden=message.isEmpty;refreshState();NSAccessibility.post(element:errorLabel,notification:.valueChanged)}
  override func viewDidMoveToWindow(){
    super.viewDidMoveToWindow()
    if !attached,let window{attached=true;previousResponder=window.firstResponder;DispatchQueue.main.async{[weak self,weak window]in guard let self,!self.finished,self.window===window else{return};self.focusInitial()}}
  }
  func focusInitial(){guard !finished else{return};focus(sections[Section.allCases.firstIndex(of:section) ?? 0])}
  private func focus(_ view:NSView){
    guard !finished else{return}
    if let button=view as?OptionsButton{guard button.isEnabled,!button.isHiddenOrHasHiddenAncestor else{return};focusID=button.identifier?.rawValue ?? focusID}
    else{focusID="game.options.info"}
    window?.makeFirstResponder(view)
    rightScroll.layer?.borderWidth=view===rightDocument ? 1:0;rightScroll.layer?.borderColor=NSColor(white:0.6,alpha:1).cgColor
    if view !== rightDocument{_=view.scrollToVisible(view.bounds)}
  }
  private var usableChoices:[OptionsButton]{choices.filter{$0.isEnabled && !$0.isHiddenOrHasHiddenAncestor}}
  private var visibleFooter:[OptionsButton]{[cancelButton,achievementsButton,steamCloudButton,saveButton,playButton,quitButton].compactMap{$0}.filter{!$0.isHidden}}
  private var footer:[OptionsButton]{visibleFooter.filter{$0.isEnabled}}
  private var focusTargets:[NSView]{sections+((usableChoices.isEmpty ? [rightDocument]:usableChoices)as[NSView])+footer}
  private var focused:NSView?{let current=window?.firstResponder as?NSView;return focusTargets.first{$0===current} ?? focusTargets.first{($0.identifier?.rawValue ?? "game.options.info")==focusID}}
  /// The text fields of the launch options, below the rows.
  private var launchFields:[NSView]{
    guard section == .launch else{return[]}
    return([(argumentsField,argumentsField.isEditable),(environmentView,environmentView.isEditable),(dllField,dllField.isEditable)]as[(NSView,Bool)])
      .filter{$0.1}.map{$0.0}
  }
  private var editedField:Int?{
    guard let editor=window?.firstResponder as?NSTextView else{return nil}
    return launchFields.firstIndex{$0===editor || (editor.isFieldEditor && $0===editor.delegate)}
  }
  private func edit(_ field:NSView){
    focusID="game.options.launch.arguments";window?.makeFirstResponder(field);_=field.scrollToVisible(field.bounds)
  }
  private func focusRight(){
    if let field=launchFields.first{edit(field);return}
    if let row=usableChoices.first(where:{$0.selected}) ?? usableChoices.first{focus(row)}else{focus(rightDocument)}
  }
  @discardableResult func handleController(_ action:ControllerNavigation.Action)->Bool{
    guard !finished else{return false}
    switch action{
    case .cancel:cancel()
    case .activate:
      if let button=focused as?OptionsButton{button.performClick(nil)}
    case .move(let direction):move(direction)
    case .profiles,.previousStore,.nextStore:break
    };return true
  }
  private func move(_ direction:ControllerNavigation.Direction){
    let current=focused
    if let row=sections.firstIndex(where:{$0===current}){
      if direction == .right{focusRight()}
      else if direction == .up || direction == .down{let index=max(0,min(sections.count-1,row+(direction == .up ? -1:1)));selectSection(Section.allCases[index],enter:false);focus(sections[index])}
      return
    }
    if let index=footer.firstIndex(where:{$0===current}){
      if direction == .up{focusRight()}else if direction == .left || direction == .right{focus(footer[max(0,min(footer.count-1,index+(direction == .left ? -1:1)))])}
      return
    }
    if let index=editedField,direction == .up || direction == .down{
      let fields=launchFields,next=index+(direction == .up ? -1:1)
      if fields.indices.contains(next){edit(fields[next])}else if next>0,let first=footer.first{focus(first)}
      return
    }
    if direction == .left{focus(sections[Section.allCases.firstIndex(of:section) ?? 0]);return}
    if current===rightDocument{
      if direction == .up || direction == .down{let clip=rightScroll.contentView,rect=NSRect(origin:NSPoint(x:clip.bounds.minX,y:clip.bounds.minY+(direction == .up ? -64:64)),size:clip.bounds.size);clip.scroll(to:clip.constrainBoundsRect(rect).origin);rightScroll.reflectScrolledClipView(clip)}
    }else if direction == .up || direction == .down{
      let rows=usableChoices,index=rows.firstIndex(where:{$0===current}) ?? 0,next=index+(direction == .up ? -1:1)
      if next>=rows.count,let first=footer.first{focus(first)}else if !rows.isEmpty{focus(rows[max(0,min(rows.count-1,next))])}
    }
  }
  @discardableResult func handleKey(_ event:NSEvent)->Bool{
    guard !finished else{return false}
    if event.keyCode==53{cancel();return true}
    guard event.modifierFlags.intersection([.command,.control,.option]).isEmpty else{return false}
    switch event.keyCode{
    case 48:
      let targets=focusTargets;guard !targets.isEmpty else{return true};let index=targets.firstIndex(where:{$0===focused}) ?? 0,delta=event.modifierFlags.contains(.shift) ? -1:1
      focus(targets[(index+delta+targets.count)%targets.count]);return true
    case 123:return handleController(.move(.left));case 124:return handleController(.move(.right));case 125:return handleController(.move(.down));case 126:return handleController(.move(.up))
    case 36,76,49:return handleController(.activate)
    default:return false
    }
  }
  override func keyDown(with event:NSEvent){if !handleKey(event){super.keyDown(with:event)}}
  override func mouseDown(with event:NSEvent){if !finished,!panel.frame.contains(convert(event.locationInWindow,from:nil)){cancel()}}
  override func layout(){
    super.layout();guard !finished else{return}
    let margin:CGFloat=min(28,max(10,min(bounds.width,bounds.height)*0.035)),w=max(0,min(920,bounds.width-margin*2)),h=max(0,min(620,bounds.height-margin*2))
    panel.frame=NSRect(x:bounds.midX-w/2,y:bounds.midY-h/2,width:w,height:h)
    // NSView panel coordinates are unflipped; lay out in the popup's visual
    // top-down coordinates by explicitly converting each rectangle below.
    let pad:CGFloat=w<600 ? 16:24,available=max(0,w-pad*2),gap:CGFloat=12
    func place(_ view:NSView,_ rect:NSRect){view.frame=NSRect(x:rect.minX,y:h-rect.maxY,width:rect.width,height:rect.height)}
    place(heading,NSRect(x:pad,y:18,width:available,height:29));place(gameName,NSRect(x:pad,y:52,width:available,height:34))
    let buttons=visibleFooter,minimum=buttons.map{max(86,$0.intrinsicContentSize.width)}
    var groups=[[OptionsButton]](),current=[OptionsButton](),used:CGFloat=0
    for(index,button)in buttons.enumerated(){let width=min(available,minimum[index]);if !current.isEmpty,used+gap+width>available{groups.append(current);current=[];used=0};current.append(button);used+=(used>0 ? gap:0)+width};if !current.isEmpty{groups.append(current)}
    let footerHeight=CGFloat(groups.count)*40+CGFloat(max(0,groups.count-1))*8,footerTop=max(90,h-pad-footerHeight)
    for(index,row)in groups.enumerated(){var x=pad;for button in row{let width=min(available,max(86,button.intrinsicContentSize.width));place(button,NSRect(x:x,y:footerTop+CGFloat(index)*48,width:width,height:40));x+=width+gap}}
    let errorHeight:CGFloat=errorLabel.isHidden ? 0:min(64,max(30,textHeight(errorLabel,width:available)))
    place(errorLabel,NSRect(x:pad,y:footerTop-errorHeight-8,width:available,height:errorHeight))
    let bodyTop:CGFloat=98,bodyHeight=max(0,footerTop-(errorHeight>0 ? errorHeight+16:12)-bodyTop),leftWidth=min(230,max(120,available*0.29)),rightX=pad+leftWidth+16,rightWidth=max(0,w-pad-rightX)
    place(leftScroll,NSRect(x:pad,y:bodyTop,width:leftWidth,height:bodyHeight));place(rightScroll,NSRect(x:rightX,y:bodyTop,width:rightWidth,height:bodyHeight));rightScroll.wantsLayer=true
    var y:CGFloat=0
    for button in sections{let height=max(72,button.preferredHeight(width:leftWidth));button.frame=NSRect(x:0,y:y,width:leftWidth,height:height);y+=height+8;button.layoutSubtreeIfNeeded()}
    leftDocument.frame=NSRect(x:0,y:0,width:leftWidth,height:max(bodyHeight,y-8))
    let rowWidth=max(0,rightWidth-12);sectionTitle.frame=NSRect(x:4,y:0,width:max(0,rowWidth-8),height:26)
    let introHeight=textHeight(explanation,width:max(1,rowWidth-8));explanation.frame=NSRect(x:4,y:36,width:max(0,rowWidth-8),height:introHeight);y=explanation.frame.maxY+16
    for button in choices where !button.isHidden{let height=button.preferredHeight(width:rowWidth);button.frame=NSRect(x:0,y:y,width:rowWidth,height:height);y+=height+8;button.layoutSubtreeIfNeeded()}
    if section == .launch{
      let fieldWidth=max(0,rowWidth-8)
      argumentsLabel.frame=NSRect(x:4,y:y,width:fieldWidth,height:18);argumentsField.frame=NSRect(x:4,y:y+22,width:fieldWidth,height:26);y+=60
      environmentLabel.frame=NSRect(x:4,y:y,width:fieldWidth,height:18);environmentScroll.frame=NSRect(x:4,y:y+22,width:fieldWidth,height:120)
      environmentView.frame=NSRect(origin:.zero,size:environmentScroll.contentSize);environmentView.minSize=NSSize(width:0,height:environmentScroll.contentSize.height)
      environmentView.maxSize=NSSize(width:CGFloat.greatestFiniteMagnitude,height:CGFloat.greatestFiniteMagnitude);environmentView.textContainer?.containerSize=NSSize(width:environmentScroll.contentSize.width,height:CGFloat.greatestFiniteMagnitude);y+=154
      dllLabel.frame=NSRect(x:4,y:y,width:fieldWidth,height:18);dllField.frame=NSRect(x:4,y:y+22,width:fieldWidth,height:26);y+=60
    }
    rightDocument.frame=NSRect(x:0,y:0,width:rightWidth,height:max(bodyHeight,y))
    for scroll in [leftScroll,rightScroll]{let clip=scroll.contentView;clip.scroll(to:clip.constrainBoundsRect(clip.bounds).origin);scroll.reflectScrolledClipView(clip)}
  }
  private func textHeight(_ label:NSTextField,width:CGFloat)->CGFloat{max(18,label.wrappedHeight(width))}
  func finish(){
    guard !finished else{return};finished=true
    let previous=previousResponder,oldWindow=window,parent=superview
    let ownsFocus=oldWindow?.firstResponder===self || (oldWindow?.firstResponder as?NSView)?.isDescendant(of:self)==true
    onCommit=nil;onCancel=nil;onQuit=nil;onAchievements=nil;onCloudSaves=nil;rightDocument.onKey=nil
    argumentsField.target=nil;dllField.target=nil
    for button in sections+choices+[cancelButton,saveButton,playButton,quitButton,achievementsButton,steamCloudButton].compactMap({$0}){button.finish()}
    sections.removeAll();choices.removeAll();layer?.removeAllAnimations();panel.layer?.removeAllAnimations();previousResponder=nil
    removeFromSuperview();if ownsFocus{oldWindow?.makeFirstResponder(previous ?? parent)}
  }
  var draftSnapshot:(variantID:String?,engine:GraphicsEngine,windowsController:ControllerInputMode,nativeController:ControllerInputMode,section:String,busy:Bool,finished:Bool){(variantID,engine,windowsController,nativeController,section.rawValue,busy,finished)}
  var layoutSnapshot:(panel:NSRect,left:NSRect,right:NSRect,focus:String,error:String,choiceCount:Int){(panel.frame,leftScroll.frame,rightScroll.frame,focusID,errorLabel.stringValue,choices.filter{!$0.isHidden}.count)}
}
