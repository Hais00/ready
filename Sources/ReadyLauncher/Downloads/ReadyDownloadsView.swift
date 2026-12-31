// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import CoreImage
import LauncherCore
import QuartzCore

private func readyBytes(_ value:Int64)->String{ByteCountFormatter.string(fromByteCount:value,countStyle:.file)}

@MainActor final class ReadyDownloadArtwork:NSView {
  private let gray=CALayer(),reveal=CALayer(),color=CALayer()
  private var sourceID:ObjectIdentifier?,epoch=UUID()
  private(set) var fraction:Double=0
  var onDisplayImageChanged: (() -> Void)?
  private(set) var displayImages: (gray: CGImage?, color: CGImage?) = (nil, nil) {
    didSet {
      gray.contents = displayImages.gray
      color.contents = displayImages.color
      onDisplayImageChanged?()
    }
  }
  override init(frame:NSRect){super.init(frame:frame);wantsLayer=true;layer?.backgroundColor=NSColor(white:0.09,alpha:1).cgColor;layer?.masksToBounds=true;reveal.masksToBounds=true;for l in [gray,color]{l.contentsGravity = .resizeAspectFill};layer?.addSublayer(gray);layer?.addSublayer(reveal);reveal.addSublayer(color)}
  required init?(coder:NSCoder){fatalError("init(coder:) is not used")}
  override var isFlipped:Bool{true}
  override func hitTest(_ point:NSPoint)->NSView?{nil}
  func setProgress(_ value:Double){fraction=value.isFinite ? min(1,max(0,value)):0;needsLayout=true}
  func setImage(_ image:CGImage?){
    guard let image else{releaseImage();return};let id=ObjectIdentifier(image);guard id != sourceID else{return};sourceID=id;let generation=UUID();epoch=generation
    let cap:CGFloat=bounds.width>1000 ? 1440:960
    DispatchQueue.global(qos:.userInitiated).async{[weak self]in
      let source=CIImage(cgImage:image),ratio=min(1,cap/CGFloat(image.width)),small=source.transformed(by:CGAffineTransform(scaleX:ratio,y:ratio))
      let context=CIContext(options:[.useSoftwareRenderer:true])
      let original=context.createCGImage(small,from:small.extent),desaturated=context.createCGImage(small.applyingFilter("CIColorControls",parameters:[kCIInputSaturationKey:0]),from:small.extent)
      DispatchQueue.main.async{[weak self]in guard let self,self.epoch==generation else{return};self.displayImages=(desaturated,original);self.needsLayout=true}
    }
  }
  func releaseImage(){
    epoch=UUID();sourceID=nil
    if displayImages.gray != nil || displayImages.color != nil { displayImages = (nil, nil) }
  }
  override func layout(){super.layout();CATransaction.begin();CATransaction.setDisableActions(true);gray.frame=bounds;reveal.frame=CGRect(x:0,y:0,width:bounds.width*fraction,height:bounds.height);color.frame=bounds;CATransaction.commit()}
  var snapshot:(revealWidth:CGFloat,hasImage:Bool){(reveal.frame.width,color.contents != nil)}
}

struct DisplayDownloadCurve: Encodable {
  struct Point: Encodable {
    let x: Double
    let y: Double
  }
  let rate: String
  let points: [Point]
}

/// The right side of the job in front: phase, percentage, a hairline progress bar, the speed
/// as a soft area curve and two quiet figures. One translucent panel, nothing else.
@MainActor private final class ReadyDownloadChart:NSView {
  var samples=[ReadyDownloadSpeedSample](){didSet{needsDisplay=true}}
  var running=false{didSet{needsDisplay=true}}
  var phase=""{didSet{needsDisplay=true}}
  var percentText="—"{didSet{needsDisplay=true}}
  var fraction:Double=0{didSet{needsDisplay=true}}
  var received:Int64?{didSet{needsDisplay=true}}
  var verifying=false{didSet{needsDisplay=true}}
  /// What the curve measures: "Download" for a new install, "Installazione" for an update.
  var rateCaption=""{didSet{needsDisplay=true}}
  /// Bytes the job really takes from the network, when known.
  var downloadTotal:Int64?{didSet{needsDisplay=true}}
  var receivedText:String{
    guard let received else{return ""}
    return downloadTotal.map{loc("Scaricati %1$@ di %2$@",readyBytes(received),readyBytes($0))} ?? loc("Scaricati %1$@",readyBytes(received))
  }
  var peakText:String{
    guard let peak=samples.map(\.bytesPerSecond).max(),peak>0 else{return ""}
    return loc("Picco")+"  "+readyBytes(Int64(min(1e15,peak)))+"/s"
  }
  override var isFlipped:Bool{true}
  override func hitTest(_ point:NSPoint)->NSView?{nil}
  var displayCurve: DisplayDownloadCurve {
    let current = running ? (samples.last?.bytesPerSecond ?? 0) : 0
    let rate = readyBytes(Int64(min(1e15, max(0, current)))) + "/s"
    guard samples.count > 1, let first = samples.first, let last = samples.last else {
      return DisplayDownloadCurve(rate: rate, points: [])
    }
    let maximum = max(1, samples.map(\.bytesPerSecond).max() ?? 1)
    let duration = max(1, last.time - first.time)
    return DisplayDownloadCurve(rate: rate, points: samples.map {
      .init(x: ($0.time - first.time) / duration, y: min(1, max(0, $0.bytesPerSecond / maximum)))
    })
  }
  private func text(_ string:String,_ size:CGFloat,_ weight:NSFont.Weight,_ alpha:CGFloat,mono:Bool=false,kern:CGFloat=0)->NSAttributedString{
    NSAttributedString(string:string,attributes:[.font:mono ? NSFont.monospacedDigitSystemFont(ofSize:size,weight:weight):NSFont.systemFont(ofSize:size,weight:weight),
      .foregroundColor:NSColor.white.withAlphaComponent(alpha),.kern:kern])
  }
  override func draw(_ dirtyRect:NSRect){
    let panel=NSBezierPath(roundedRect:bounds.insetBy(dx:0.5,dy:0.5),xRadius:18,yRadius:18)
    NSColor.black.withAlphaComponent(0.34).setFill();panel.fill()
    NSColor.white.withAlphaComponent(0.08).setStroke();panel.lineWidth=1;panel.stroke()
    let pad:CGFloat=20,width=bounds.width-pad*2
    text(phase.uppercased(),10.5,.semibold,0.55,kern:1.1).draw(at:CGPoint(x:pad,y:18))
    if !verifying,!rateCaption.isEmpty{
      let caption=text(rateCaption.uppercased(),10.5,.semibold,0.4,kern:1.1),size=caption.size()
      caption.draw(at:CGPoint(x:bounds.width-pad-size.width,y:18))
    }
    let big=text(percentText,38,.light,0.96,mono:true);big.draw(at:CGPoint(x:pad-2,y:32))
    let curve=displayCurve
    if !verifying{
      let rate=text(curve.rate,15,.medium,running ? 0.9:0.45,mono:true),size=rate.size()
      rate.draw(at:CGPoint(x:bounds.width-pad-size.width,y:32+big.size().height-size.height-6))
    }
    // Hairline progress.
    let track=CGRect(x:pad,y:86,width:width,height:3)
    NSColor.white.withAlphaComponent(0.12).setFill();NSBezierPath(roundedRect:track,xRadius:1.5,yRadius:1.5).fill()
    NSColor.white.withAlphaComponent(0.9).setFill()
    NSBezierPath(roundedRect:CGRect(x:track.minX,y:track.minY,width:max(3,track.width*CGFloat(min(1,max(0,fraction)))),height:3),xRadius:1.5,yRadius:1.5).fill()
    // Speed as a soft area under a smooth line.
    let plot=CGRect(x:pad,y:104,width:width,height:max(1,bounds.height-104-38))
    if verifying || curve.points.count<2{
      let dash=NSBezierPath();dash.move(to:CGPoint(x:plot.minX,y:plot.maxY));dash.line(to:CGPoint(x:plot.maxX,y:plot.maxY))
      dash.setLineDash([2,4],count:2,phase:0);NSColor.white.withAlphaComponent(0.18).setStroke();dash.lineWidth=1;dash.stroke()
      let hint=text(verifying ? loc("Controllo dei file già installati"):loc("In attesa di dati"),11,.regular,0.45),size=hint.size()
      hint.draw(at:CGPoint(x:plot.midX-size.width/2,y:plot.midY-size.height/2))
    }else{
      let points=curve.points.map{CGPoint(x:plot.minX+CGFloat($0.x)*plot.width,y:plot.maxY-CGFloat($0.y)*plot.height*0.92)}
      let line=NSBezierPath();line.move(to:points[0])
      for i in 1..<points.count{
        let a=points[i-1],b=points[i],mid=CGPoint(x:(a.x+b.x)/2,y:(a.y+b.y)/2)
        line.curve(to:mid,controlPoint1:CGPoint(x:(a.x+mid.x)/2,y:a.y),controlPoint2:CGPoint(x:(a.x+mid.x)/2,y:mid.y))
        if i==points.count-1{line.line(to:b)}
      }
      let area=line.copy() as! NSBezierPath
      area.line(to:CGPoint(x:points.last!.x,y:plot.maxY));area.line(to:CGPoint(x:points[0].x,y:plot.maxY));area.close()
      NSGraphicsContext.saveGraphicsState();area.addClip()
      NSGradient(starting:NSColor.white.withAlphaComponent(0.22),ending:NSColor.white.withAlphaComponent(0))?.draw(in:plot,angle:90)
      NSGraphicsContext.restoreGraphicsState()
      NSColor.white.withAlphaComponent(0.88).setStroke();line.lineWidth=1.5;line.lineJoinStyle = .round;line.lineCapStyle = .round;line.stroke()
      if running,let last=points.last{NSColor.white.setFill();NSBezierPath(ovalIn:CGRect(x:last.x-3,y:last.y-3,width:6,height:6)).fill()}
    }
    // Two quiet figures.
    let footY=bounds.height-28
    if !verifying,!receivedText.isEmpty{text(receivedText,11,.regular,0.55,mono:true).draw(at:CGPoint(x:pad,y:footY))}
    if !verifying,!peakText.isEmpty{
      let label=text(peakText,11,.regular,0.55,mono:true),size=label.size()
      label.draw(at:CGPoint(x:bounds.width-pad-size.width,y:footY))
    }
  }
}

@MainActor private final class ReadyDownloadControl:NSButton {
  var invoke:(()->Void)?,onKey:((NSEvent)->Bool)?
  private var hovered=false
  init(_ title:String,_ body:@escaping()->Void){super.init(frame:.zero);self.title=title;invoke=body;target=self;action=#selector(run);isBordered=false;focusRingType = .none;wantsLayer=true;setAccessibilityLabel(title)}
  required init?(coder:NSCoder){fatalError("init(coder:) is not used")}
  @objc private func run(){invoke?()}
  override var acceptsFirstResponder:Bool{isEnabled}
  override func becomeFirstResponder()->Bool{needsDisplay=true;return true}
  override func resignFirstResponder()->Bool{needsDisplay=true;return true}
  override func keyDown(with event:NSEvent){if onKey?(event) != true{super.keyDown(with:event)}}
  override func updateTrackingAreas(){trackingAreas.forEach(removeTrackingArea);addTrackingArea(NSTrackingArea(rect:bounds,options:[.mouseEnteredAndExited,.activeInKeyWindow,.inVisibleRect],owner:self,userInfo:nil));super.updateTrackingAreas()}
  override func mouseEntered(with event:NSEvent){hovered=true;needsDisplay=true}
  override func mouseExited(with event:NSEvent){hovered=false;needsDisplay=true}
  override func resetCursorRects(){super.resetCursorRects();if isEnabled{addCursorRect(bounds,cursor:.pointingHand)}}
  override func draw(_ dirtyRect:NSRect){
    NSColor(white:hovered ? 0.32:0.15,alpha:0.88).setFill();let path=NSBezierPath(roundedRect:bounds.insetBy(dx:1,dy:1),xRadius:8,yRadius:8);path.fill()
    if window?.firstResponder===self{NSColor.white.setStroke();path.lineWidth=2;path.stroke()}
    let style=NSMutableParagraphStyle();style.alignment = .center
    let text=NSAttributedString(string:title,attributes:[.font:NSFont.systemFont(ofSize:13,weight:.semibold),.foregroundColor:NSColor.white.withAlphaComponent(isEnabled ? 1:0.4),.paragraphStyle:style]);text.draw(in:CGRect(x:6,y:(bounds.height-text.size().height)/2,width:bounds.width-12,height:text.size().height))
  }
}

struct DisplayDownloadAction: Encodable {
  let id: String
  let title: String
  let enabled: Bool
}

struct DisplayDownloadRow: Encodable {
  let id: String
  let title: String
  let status: String
  let percent: String
  let fraction: Double
  let artworkGray: String?
  let artworkColor: String?
  let curve: DisplayDownloadCurve?
  let actions: [DisplayDownloadAction]
  /// The right-hand panel of the job in front, as the Mac draws it.
  let phase: String
  let rateCaption: String
  let received: String
  let peak: String
  let verifying: Bool
}

struct DisplayDownloadsContent: Encodable {
  let empty: String
  let active: DisplayDownloadRow?
  let queued: [DisplayDownloadRow]
  let completed: [DisplayDownloadRow]
}

@MainActor private final class ReadyDownloadCard:NSView {
  let section=NSTextField(labelWithString:loc("In corso")),artwork=ReadyDownloadArtwork(),name=NSTextField(labelWithString:""),status=NSTextField(labelWithString:""),percent=NSTextField(labelWithString:"")
  let chart=ReadyDownloadChart(),percentBox=NSView(),shade=CAGradientLayer()
  private(set) var controls=[ReadyDownloadControl]()
  private var displayActionIDs = [String]()
  var job:ReadyDownloadJob,hero:Bool,onControl:((String,String)->Void)?,onKey:((NSEvent)->Bool)?
  var requestedArtwork=false
  override var isFlipped:Bool{true}
  init(job:ReadyDownloadJob,hero:Bool){self.job=job;self.hero=hero;super.init(frame:.zero);wantsLayer=true;layer?.masksToBounds=true;addSubview(artwork);shade.colors=[NSColor.black.withAlphaComponent(0.04).cgColor,NSColor.black.withAlphaComponent(0.8).cgColor];shade.locations=[0.15,1];artwork.layer?.addSublayer(shade)
    section.isHidden = !hero;section.textColor = .white;section.font = .systemFont(ofSize:14,weight:.semibold);addSubview(section)
    name.font = .systemFont(ofSize:hero ? 34:21,weight:.bold);status.font = .systemFont(ofSize:13);percent.font = .monospacedDigitSystemFont(ofSize:hero ? 36:22,weight:.semibold)
    for label in [name,status,percent]{label.textColor = .white;label.lineBreakMode = .byTruncatingTail}
    percent.alignment = .center;percentBox.wantsLayer=true;percentBox.layer?.backgroundColor=NSColor.black.withAlphaComponent(0.55).cgColor;percentBox.layer?.cornerRadius=12;addSubview(percentBox);percentBox.addSubview(percent);addSubview(chart);addSubview(name);addSubview(status)
  }
  required init?(coder:NSCoder){fatalError("init(coder:) is not used")}
  func update(job:ReadyDownloadJob,title:String,samples:[ReadyDownloadSpeedSample],gamePaused:Bool){
    self.job=job;name.stringValue=title;artwork.setProgress(job.state=="completed" ? 1:(job.fraction ?? 0))
    let shown=job.verifyFraction ?? job.fraction
    let value=job.state=="completed" ? 100:shown.map{min(99,Int(floor($0*100)))}
    percent.stringValue=value.map{"\($0)%"} ?? "—%"
    let labels=["queued":loc("In coda"),"running":loc("Download in corso"),"downloading":loc("Download in corso"),"preparing":loc("Preparazione"),"verifying":loc("Verifica dei file"),"pausing":loc("Pausa in corso"),"cancelling":loc("Annullamento"),"paused":loc("In pausa"),"completed":loc("Completato"),"failed":loc("Errore"),"cancelled":loc("Annullato · file conservati"),"retry_wait":loc("Attesa rete"),"authorization_required":loc("Accesso allo store richiesto"),"interrupted":loc("Ripresa in preparazione")]
    var text=labels[job.state] ?? job.state
    if job.isUpdate,["running","downloading"].contains(job.state){text=loc("Aggiornamento in corso")}
    if job.automaticPause,job.pauseReason=="game"{text=loc("In pausa durante il gioco")}
    if job.state=="queued",gamePaused{text=loc("In coda · pausa durante il gioco")}
    if job.state=="completed",!job.hasInstalledVariant{text=loc("Scaricato · eseguibile da verificare")}
    if let verify=job.verifyBytes{text+=" · "+readyBytes(verify.done)+" / "+readyBytes(verify.total)}
    else if job.isUpdate,job.state != "completed",let done=job.completed{
      // The game's whole size is what gets installed; the network part is usually small.
      let received=job.networkBytes ?? 0
      text+=" · "+(job.downloadTotal.map{loc("Scaricati %1$@ di %2$@",readyBytes(received),readyBytes($0))} ?? loc("Scaricati %1$@",readyBytes(received)))
      if let total=job.total{text+=" · "+loc("Installati %1$@ di %2$@",readyBytes(done),readyBytes(total))}
    }
    else if let done=job.completed{text+=" · "+readyBytes(done);if let total=job.total{text+=" / "+readyBytes(total)}}
    if let error = job.error {
      let messages = ["disk_full": loc("Spazio insufficiente"), "network_error": loc("Rete non disponibile"),
        "network_timeout": loc("Connessione scaduta"), "authentication_required": loc("Accedi allo store"),
        "integrity_error": loc("Verifica dei file non riuscita"), "worker_interrupted": loc("Trasferimento interrotto"),
        "installation_busy": loc("Installazione in uso"), "installation_changed": loc("La cartella del gioco è cambiata"),
        "steam_plan_changed": loc("Steam ha pubblicato una versione diversa"),
        "steam_content_local_changes": loc("File Steam locali modificati"),
        "steam_content_receipt_mismatch": loc("La ricevuta Steam non corrisponde al profilo"),
        "steam_publication_conflict": loc("Installazione Steam modificata durante la verifica"),
        "steam_content_stage_conflict": loc("La cartella temporanea Steam non corrisponde al download"),
        "not_authorized": loc("L’account non è autorizzato per questa edizione"),
        "rate_limited": loc("Steam ha chiesto di riprovare più tardi"),
        "epic_baseline_unavailable": loc("Manifest della versione precedente non disponibile"),
        "epic_build_changed": loc("Epic ha pubblicato una build diversa"),
        "epic_local_changes": loc("File locali modificati"), "epic_local_conflict": loc("Conflitto con file locali"),
        "encrypted_buildpatch": loc("Manifest Epic cifrato incompatibile"),
        "epic_atomic_swap_unavailable": loc("Il volume non supporta l’aggiornamento atomico"),
        "invalid_storage_reservation": loc("Prenotazione dello spazio scaduta")]
      text += " · " + (messages[error] ?? loc("Operazione non riuscita"))
    }
    status.stringValue = text
    chart.samples=samples;chart.running=job.workerActive && job.phase=="downloading"
    chart.verifying=job.state=="verifying";chart.phase=job.isUpdate && job.state != "verifying" ? loc("Aggiornamento"):(labels[job.state] ?? job.state)
    chart.rateCaption=job.isUpdate ? loc("Installazione"):loc("Download");chart.downloadTotal=job.downloadTotal
    chart.percentText=value.map{"\($0)%"} ?? "—";chart.fraction=job.state=="completed" ? 1:(shown ?? 0);chart.received=job.networkBytes
    var actions=[(String,String)]()
    if job.workerActive || ["queued","retry_wait"].contains(job.state){actions.append((loc("Pausa"),"pause"))}
    if ["paused","interrupted"].contains(job.state){actions.append((loc("Riprendi"),"resume"))}
    if ["failed","retry_wait"].contains(job.state) || (job.state == "cancelled" && job.raw["nativeEpic"] as? Bool != true && job.raw["nativeSteam"] as? Bool != true) {
      actions.append((loc("Riprova"),"retry"))
    }
    if !["completed","cancelled"].contains(job.state){actions.append((loc("Annulla"),"cancel"))}
    displayActionIDs = actions.map(\.1)
    if controls.map(\.title) != actions.map(\.0){controls.forEach{$0.removeFromSuperview()};controls=actions.map{title,action in ReadyDownloadControl(title){[weak self]in guard let self else{return};self.onControl?(self.job.id,action)}};controls.forEach{addSubview($0)}}
    for button in controls{button.onKey=onKey;button.isEnabled = !(gamePaused&&button.title==loc("Riprendi"))}
    setAccessibilityLabel(title+", "+text+", "+percent.stringValue);needsLayout=true
  }
  override func layout(){
    super.layout();CATransaction.begin();CATransaction.setDisableActions(true);artwork.frame=bounds;shade.frame=bounds;layer?.cornerRadius=hero ? 0:12;CATransaction.commit()
    let inset:CGFloat=hero ? max(128,bounds.width*0.08):24,boxWidth:CGFloat=hero ? 160:100
    percentBox.isHidden=hero
    percentBox.frame=CGRect(x:bounds.width-24-boxWidth,y:bounds.height-(hero ? 124:88),width:boxWidth,height:hero ? 88:56);percent.frame=percentBox.bounds.insetBy(dx:4,dy:hero ? 20:12)
    chart.isHidden = !hero;chart.frame=CGRect(x:max(inset,bounds.width-48-380),y:bounds.height-24-212,width:380,height:212)
    section.frame=CGRect(x:inset,y:120,width:300,height:24)
    name.frame=CGRect(x:inset,y:bounds.height-(hero ? 164:148),width:max(100,bounds.width-inset-(hero ? 440:boxWidth+66)),height:hero ? 50:32)
    status.frame=CGRect(x:inset,y:name.frame.maxY+4,width:max(100,bounds.width-inset-(hero ? 460:boxWidth+66)),height:24)
    for(i,button)in controls.enumerated(){button.frame=CGRect(x:inset+CGFloat(i)*112,y:bounds.height-51,width:104,height:34)}
  }
  func releaseArtwork(){requestedArtwork=false;artwork.releaseImage()}
  func displayRow(stageImage: (CGImage) -> String?) -> DisplayDownloadRow {
    let images = artwork.displayImages
    return DisplayDownloadRow(id: job.id, title: name.stringValue, status: status.stringValue,
      percent: percent.stringValue, fraction: job.state == "completed" ? 1 : (job.verifyFraction ?? job.fraction ?? 0),
      artworkGray: images.gray.flatMap(stageImage), artworkColor: images.color.flatMap(stageImage),
      curve: hero ? chart.displayCurve : nil, actions: zip(controls, displayActionIDs).map { button, id in
        DisplayDownloadAction(id: id, title: button.title, enabled: button.isEnabled)
      }, phase: chart.phase, rateCaption: chart.verifying ? "" : chart.rateCaption,
      received: chart.verifying ? "" : chart.receivedText, peak: chart.verifying ? "" : chart.peakText,
      verifying: chart.verifying)
  }

  func routeDisplayAction(_ id: String) {
    guard let index = displayActionIDs.firstIndex(of: id), controls.indices.contains(index),
      controls[index].isEnabled else { return }
    controls[index].performClick(nil)
  }
}

@MainActor final class ReadyDownloadsView:NSView,ReadyDialogContentSizing,ReadyPageTransparentContent,ReadyPageEdgeToEdgeContent,ReadyPageBoundedScrollingContent {
  nonisolated var maximumViewportHeight:CGFloat{100000}
  var onControl:((String,String)->Void)?,titleForJob:((ReadyDownloadJob)->String)?,gameForJob:((ReadyDownloadJob)->Game?)?
  private let artworkCache:ArtworkCache
  var onDisplayProjectionChanged: (() -> Void)?
  private var jobs=[ReadyDownloadJob](),histories=[String:[ReadyDownloadSpeedSample]](),gamePaused=false
  private var cards=[String:ReadyDownloadCard](),hero:ReadyDownloadCard?,sections=[NSTextField](),empty=NSTextField(labelWithString:loc("Nessun download in corso"))
  private var scrollObserver:NSObjectProtocol?,focusedIndex=0,renderedWidth:CGFloat = -1,layoutSignature=""
  override var isFlipped:Bool{true}
  override var acceptsFirstResponder:Bool{true}
  init(frame:NSRect,artwork:ArtworkCache){artworkCache=artwork;super.init(frame:frame);wantsLayer=true;empty.textColor = .white;empty.font = .systemFont(ofSize:26,weight:.bold);addSubview(empty)}
  required init?(coder:NSCoder){fatalError("init(coder:) is not used")}
  override func viewDidMoveToWindow(){
    super.viewDidMoveToWindow();if let scrollObserver{NotificationCenter.default.removeObserver(scrollObserver);self.scrollObserver=nil}
    if window==nil{hero?.releaseArtwork();cards.values.forEach{$0.releaseArtwork()};return}
    enclosingScrollView?.contentView.postsBoundsChangedNotifications=true
    scrollObserver=NotificationCenter.default.addObserver(forName:NSView.boundsDidChangeNotification,object:enclosingScrollView?.contentView,queue:.main){[weak self]_ in MainActor.assumeIsolated{self?.refreshArtwork()}}
    needsLayout=true;refreshArtwork()
  }
  func update(_ jobs:[ReadyDownloadJob],histories:[String:[ReadyDownloadSpeedSample]]=[:],gamePaused:Bool=false){self.jobs=jobs;self.histories=histories;self.gamePaused=gamePaused;reconcile()}
  private func reconcile(){
    let running=jobs.first{$0.workerActive} ?? jobs.first{$0.automaticPause}
    if hero?.job.id != running?.id{hero?.releaseArtwork();hero?.removeFromSuperview();hero=running.map{ReadyDownloadCard(job:$0,hero:true)};if let hero{addSubview(hero)}}
    empty.isHidden=running != nil;empty.stringValue=gamePaused ? loc("Download in pausa durante il gioco"):loc("Nessun download in corso")
    let remainder=jobs.filter{$0.id != running?.id};let ids=Set(remainder.map(\.id))
    for id in Array(cards.keys)where !ids.contains(id){cards[id]?.releaseArtwork();cards.removeValue(forKey:id)?.removeFromSuperview()}
    for job in remainder where cards[job.id]==nil{let card=ReadyDownloadCard(job:job,hero:false);cards[job.id]=card;addSubview(card)}
    for card in [hero].compactMap({$0})+Array(cards.values){card.onControl=onControl;card.onKey={[weak self]in self?.handleKey($0) ?? false};card.artwork.onDisplayImageChanged={[weak self]in self?.onDisplayProjectionChanged?()};card.update(job:jobs.first{$0.id==card.job.id} ?? card.job,title:titleForJob?(card.job) ?? card.job.gameID,samples:histories[card.job.id] ?? [],gamePaused:gamePaused)}
    let signature=(hero?.job.id ?? "none")+"|"+remainder.map{$0.id+":"+String(terminal($0))}.joined(separator:"|")
    if signature != layoutSignature{layoutSignature=signature;needsLayout=true;layoutSubtreeIfNeeded()}
    refreshArtwork()
    onDisplayProjectionChanged?()
  }
  func displayContent(stageImage: (CGImage) -> String?) -> DisplayDownloadsContent {
    DisplayDownloadsContent(empty: empty.stringValue, active: hero?.displayRow(stageImage: stageImage),
      queued: jobs.filter { $0.id != hero?.job.id && !terminal($0) }.compactMap { cards[$0.id]?.displayRow(stageImage: stageImage) },
      completed: jobs.filter(terminal).sorted { $0.updatedAt > $1.updatedAt }.compactMap { cards[$0.id]?.displayRow(stageImage: stageImage) })
  }

  func scrollFromDisplay(to y: CGFloat) {
    guard let scroll = enclosingScrollView, y.isFinite else { return }
    let clip = scroll.contentView
    let proposed = NSRect(origin: NSPoint(x: clip.bounds.minX, y: max(0, y)), size: clip.bounds.size)
    let origin = clip.constrainBoundsRect(proposed).origin
    guard origin != clip.bounds.origin else { return }
    clip.scroll(to: origin)
    scroll.reflectScrolledClipView(clip)
    refreshArtwork()
  }

  func routeDisplayAction(jobID: String, actionID: String) {
    let card = hero?.job.id == jobID ? hero : cards[jobID]
    card?.routeDisplayAction(actionID)
  }

  private func terminal(_ job:ReadyDownloadJob)->Bool{["completed","cancelled","failed"].contains(job.state)}
  override func layout(){
    super.layout();let width=bounds.width;renderedWidth=width
    let heroHeight=max(420,min(590,width*0.46));hero?.frame=CGRect(x:0,y:0,width:width,height:heroHeight);empty.frame=CGRect(x:max(128,width*0.08),y:140,width:max(100,width-190),height:48)
    sections.forEach{$0.removeFromSuperview()};sections=[]
    let inset=max(128,width*0.08),rowWidth=max(180,width-inset-32)
    var y:CGFloat=hero==nil ? 240:heroHeight+34
    let groups=[(loc("In coda"),jobs.filter{$0.id != hero?.job.id && !terminal($0)}),(loc("Completati"),jobs.filter{terminal($0)}.sorted{$0.updatedAt>$1.updatedAt})]
    for(title,list)in groups{
      let label=NSTextField(labelWithString:title+" · \(list.count)");label.font = .systemFont(ofSize:21,weight:.semibold);label.textColor = .white;label.frame=CGRect(x:inset,y:y,width:rowWidth,height:32);addSubview(label);sections.append(label);y+=44
      for job in list{cards[job.id]?.frame=CGRect(x:inset,y:y,width:rowWidth,height:176);y+=192}
      y+=24
    }
    let wanted=max(500,y);if abs(frame.height-wanted)>0.5{setFrameSize(CGSize(width:width,height:wanted));NotificationCenter.default.post(name:.readyDialogContentLayoutChanged,object:self)}
    refreshArtwork()
  }
  private func refreshArtwork(){
    guard window != nil else{return}
    let nearby=visibleRect.insetBy(dx:0,dy:-220)
    for card in [hero].compactMap({$0})+Array(cards.values){
      guard nearby.intersects(card.frame) else{if card.requestedArtwork{card.releaseArtwork()};continue}
      guard let game=gameForJob?(card.job)else{continue}
      let image=artworkCache.image(for:game,role:.banner,refresh:{[weak self]in self?.refreshArtwork()});if let image{card.artwork.setImage(image);card.requestedArtwork=true}
    }
  }
  private var buttons:[ReadyDownloadControl]{([hero].compactMap{$0}+jobs.compactMap{cards[$0.id]}).flatMap(\.controls).filter{$0.isEnabled}}
  @discardableResult func handleController(_ action:ControllerNavigation.Action)->Bool{
    let controls=buttons;guard !controls.isEmpty else{return false};let current=controls.firstIndex(where:{$0===window?.firstResponder}) ?? min(focusedIndex,controls.count-1)
    switch action{
    case .move(let direction):focusedIndex=ControllerNavigation.wrappedIndex(current,count:controls.count,delta:[.left,.up].contains(direction) ? -1:1);window?.makeFirstResponder(controls[focusedIndex]);controls[focusedIndex].scrollToVisible(controls[focusedIndex].bounds);return true
    case .activate:controls[current].performClick(nil);return true
    default:return false
    }
  }
  private func handleKey(_ event:NSEvent)->Bool{switch event.keyCode{case 123,126:return handleController(.move(.left));case 124,125,48:return handleController(.move(event.modifierFlags.contains(.shift) ? .left:.right));case 36,76,49:return handleController(.activate);default:return false}}
  override func keyDown(with event:NSEvent){if !handleKey(event){super.keyDown(with:event)}}
  var presentationSnapshot:(hero:String?,queued:Int,history:Int,headerFrame:CGRect){(hero?.job.id,jobs.filter{$0.id != hero?.job.id && !terminal($0)}.count,jobs.filter{terminal($0)}.count,hero?.frame ?? .zero)}
}
