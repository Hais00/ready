// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore
import QuartzCore

/// Trackpad/wheel scrolling stays vertical even during table relayout.
private final class ReadyAchievementsClipView:NSClipView {
  override func constrainBoundsRect(_ proposedBounds:NSRect)->NSRect{
    var value=super.constrainBoundsRect(proposedBounds);value.origin.x=0;return value
  }
}

@MainActor final class ReadyAchievementRowView:NSView {
  let iconView=NSImageView(),titleField=NSTextField(labelWithString:""),stateField=NSTextField(labelWithString:"")
  override var isFlipped:Bool{true}
  override init(frame:NSRect){
    super.init(frame:frame)
    iconView.imageScaling = .scaleProportionallyUpOrDown;iconView.wantsLayer=true;iconView.layer?.cornerRadius=6;iconView.layer?.masksToBounds=true
    titleField.font = .systemFont(ofSize:14,weight:.medium);titleField.textColor = .white
    stateField.font = .systemFont(ofSize:12);stateField.textColor = ReadyControlStyle.note
    for text in [titleField,stateField]{text.maximumNumberOfLines=1;text.lineBreakMode = .byTruncatingTail;addSubview(text)}
    addSubview(iconView);setAccessibilityElement(true);setAccessibilityRole(.cell)
  }
  required init?(coder:NSCoder){fatalError("init(coder:) not supported")}
  func configure(title:String,state:String,image:NSImage?){
    titleField.stringValue=title;stateField.stringValue=state;iconView.image=image ?? NSImage(systemSymbolName:"trophy",accessibilityDescription:nil)
    iconView.contentTintColor=image==nil ? ReadyControlStyle.note:nil
    setAccessibilityLabel(title+", "+state);needsLayout=true
  }
  func releaseContent(){iconView.image=nil;iconView.layer?.contents=nil;iconView.wantsLayer=false;titleField.stringValue="";stateField.stringValue=""}
  override func layout(){
    super.layout();iconView.frame=NSRect(x:8,y:max(0,(bounds.height-44)/2),width:44,height:44)
    titleField.frame=NSRect(x:64,y:10,width:max(0,bounds.width-68),height:23)
    stateField.frame=NSRect(x:64,y:34,width:max(0,bounds.width-68),height:20)
  }
}

@MainActor final class ReadyAchievementsView:NSView,ReadyDialogContentSizing,NSTableViewDataSource,NSTableViewDelegate,DisplaySelectableRows {
  enum Presentation {case page,sidebar}
  nonisolated var maximumViewportHeight:CGFloat{850}
  let network:ReadyStoreSession,appID:UInt32,gameID:String,namespace:String?
  private let presentation:Presentation
  private let icons:ReadyAchievementIcons
  private let stateCache:ReadyAchievementCache?
  private let cells=NSHashTable<ReadyAchievementRowView>.weakObjects()
  private var cacheRead:Task<Void,Never>?,cacheEpoch=UUID()
  private var totalCount=0,unlockedCount=0,schemaVersion=0,stateComplete=true
  private let heading=NSTextField(labelWithString:loc("Obiettivi"))
  private var rows=[ReadyAchievement]()
  private var listVersion = UUID()
  var onDisplayProjectionChanged: (() -> Void)?
  private let edgeFade=CAGradientLayer()
  private let summary=NSTextField(labelWithString:loc("Caricamento…"))
  private let note=NSTextField(wrappingLabelWithString:"")
  private let table=ReadyListTable(),scroll=NSScrollView(),detail=NSTextField(wrappingLabelWithString:"")
  private let more=ReadySocialButton(title:loc("Carica altri"),target:nil,action:nil)
  private var items=[ReadyAchievement](),loading=false,hasMore=false,requestID:String?,schemaHash:UInt32?
  private var disposed=false,wasOnline=false
  var isRefreshing:Bool{loading || cacheRead != nil}
  private var boundGeneration:UUID,boundAccount:String
  init(network:ReadyStoreSession,gameID:String,namespace:String?=nil,appID:UInt32=0,presentation:Presentation = .page,cacheDirectory:URL?=nil,iconLoader:ReadyAchievementIcons?=nil,stateCache:ReadyAchievementCache?=nil){
    self.network=network;self.gameID=gameID;self.namespace=namespace;self.appID=appID;self.presentation=presentation;self.stateCache=stateCache;icons=iconLoader ?? ReadyAchievementIcons(directory:cacheDirectory);boundGeneration=network.generation;boundAccount=network.state.steamID;wasOnline=network.state.online;super.init(frame:NSRect(x:0,y:0,width:1000,height:720))
    icons.onChange={[weak self]in self?.refreshIcons()}
    identifier=NSUserInterfaceItemIdentifier(presentation == .sidebar ? "game.session.achievements":"ready.achievements.page")
    heading.font = .systemFont(ofSize:22,weight:.bold);heading.textColor = .white
    summary.font = .systemFont(ofSize:19,weight:.semibold);summary.textColor = .white
    for label in [note,detail]{label.textColor = ReadyControlStyle.note;label.font = .systemFont(ofSize:13)}
    let column=NSTableColumn(identifier:NSUserInterfaceItemIdentifier("achievement"));column.minWidth=0;column.resizingMask = .autoresizingMask;table.addTableColumn(column);table.headerView=nil
    table.style = .plain;table.intercellSpacing = .zero
    table.columnAutoresizingStyle = .lastColumnOnlyAutoresizingStyle;table.autoresizingMask = .width
    table.rowHeight=66;table.backgroundColor = .clear;table.dataSource=self;table.delegate=self
    table.target=self;table.doubleAction=#selector(selectAchievement)
    let clip=ReadyAchievementsClipView();clip.drawsBackground=false;scroll.contentView=clip
    scroll.documentView=table;scroll.hasVerticalScroller=false;scroll.hasHorizontalScroller=false;scroll.autohidesScrollers=true;scroll.drawsBackground=false
    scroll.verticalScrollElasticity = .none;scroll.horizontalScrollElasticity = .none
    scroll.automaticallyAdjustsContentInsets=false;scroll.contentInsets=NSEdgeInsetsZero
    scroll.wantsLayer=true;edgeFade.colors=[NSColor.clear.cgColor,NSColor.black.cgColor,NSColor.black.cgColor,NSColor.clear.cgColor]
    edgeFade.startPoint=CGPoint(x:0.5,y:0);edgeFade.endPoint=CGPoint(x:0.5,y:1);scroll.layer?.mask=edgeFade
    more.target=self;more.action=#selector(loadMore)
    for view in [summary,note,detail,scroll,more,heading]{addSubview(view)}
    heading.isHidden=presentation != .sidebar
  }
  convenience init(network:ReadyStoreSession,appID:UInt32,presentation:Presentation = .page,cacheDirectory:URL?=nil,iconLoader:ReadyAchievementIcons?=nil,stateCache:ReadyAchievementCache?=nil){
    self.init(network:network,gameID:String(appID),namespace:nil,appID:appID,presentation:presentation,cacheDirectory:cacheDirectory,iconLoader:iconLoader,stateCache:stateCache)
  }
  required init?(coder:NSCoder){fatalError("init(coder:) not supported")}
  override var isFlipped:Bool{true}
  override func layout(){
    super.layout();let w=bounds.width,h=bounds.height
    if presentation == .sidebar{
      heading.frame=NSRect(x:0,y:0,width:w,height:32)
      summary.font = .systemFont(ofSize:14,weight:.medium);summary.frame=NSRect(x:0,y:40,width:w,height:24)
      note.frame=NSRect(x:0,y:68,width:w,height:42)
    }else{
      summary.frame=NSRect(x:0,y:0,width:w,height:34)
      note.frame=NSRect(x:0,y:42,width:w,height:38)
    }
    note.isHidden=note.stringValue.isEmpty;detail.isHidden=detail.stringValue.isEmpty;more.isHidden = !hasMore
    let top=note.isHidden ? (presentation == .sidebar ? 72.0:42.0):note.frame.maxY+8
    let bottom:CGFloat=(detail.isHidden ? 0:88)+(hasMore ? 44:0)
    scroll.frame=NSRect(x:0,y:top,width:w,height:max(100,h-top-bottom));fitTableWidth()
    detail.frame=NSRect(x:0,y:h-bottom+8,width:w,height:72);more.frame=NSRect(x:0,y:h-36,width:min(160,w),height:32)
    CATransaction.begin();CATransaction.setDisableActions(true);edgeFade.frame=scroll.bounds
    let edge=min(0.15,12/max(1,scroll.bounds.height));edgeFade.locations=[0,NSNumber(value:edge),NSNumber(value:1-edge),1]
    CATransaction.commit()
  }
  private func fitTableWidth(){
    let width=max(0,scroll.contentSize.width)
    if table.frame.width != width{table.setFrameSize(NSSize(width:width,height:table.frame.height))}
    table.tableColumns.first?.width=max(0,width-table.intercellSpacing.width)
    let clip=scroll.contentView
    if clip.bounds.minX != 0{clip.scroll(to:NSPoint(x:0,y:clip.bounds.minY))}
  }
  private var language:String{Locale.preferredLanguages.first?.hasPrefix("it")==true ? "italian":"english"}
  func start(){
    guard !disposed else{return}
    guard items.isEmpty,appID>0,let stateCache,!network.state.steamID.isEmpty,network.state.connection != "logged_out"else{fetch(reset:true);return}
    cacheRead?.cancel();cacheEpoch=UUID()
    let token=cacheEpoch,generation=network.generation,account=network.state.steamID,profile=network.profile,app=appID,locale=language
    cacheRead=Task{[weak self]in
      let snapshot=await stateCache.load(profile:profile,account:account,app:app,language:locale)
      guard let self,!Task.isCancelled,!self.disposed,self.cacheEpoch==token,self.network.generation==generation,self.network.state.steamID==account else{return}
      self.cacheRead=nil
      if let snapshot{
        self.items=snapshot.items;self.schemaHash=snapshot.schemaHash;self.schemaVersion=snapshot.schemaVersion
        self.totalCount=snapshot.total;self.unlockedCount=snapshot.unlocked;self.stateComplete=snapshot.personalStateComplete;self.hasMore=snapshot.hasMore
        self.updateSummary();self.updateRows()
      }
      self.fetch(reset:true)
    }
  }
  func stop(){
    guard !disposed else{return};disposed=true;cacheEpoch=UUID();cacheRead?.cancel();cacheRead=nil;icons.stop()
    if let requestID{network.cancel(requestID)};requestID=nil;loading=false
    cells.allObjects.forEach{$0.releaseContent()};cells.removeAllObjects();items.removeAll();rows.removeAll()
    table.dataSource=nil;table.delegate=nil;table.reloadData();detail.stringValue=""
    scroll.layer?.mask=nil;scroll.wantsLayer=false;edgeFade.colors=nil
    more.isEnabled=false
  }
  func updateConnection(){
    guard !disposed else{return}
    defer { onDisplayProjectionChanged?() }
    let identity=network.state.connection=="logged_out" ? "":network.state.steamID
    let changed=boundGeneration != network.generation || boundAccount != identity
    let online=network.state.online
    icons.setOnline(online)
    if changed || !online {
      if changed{cacheEpoch=UUID();cacheRead?.cancel();cacheRead=nil}
      let id=requestID;requestID=nil;loading=false
      boundGeneration=network.generation
      if boundAccount != identity{
        icons.reset()
        boundAccount=identity;items.removeAll();schemaHash=nil;hasMore=false
        summary.stringValue="";detail.stringValue="";updateRows()
      }
      if let id{network.cancel(id)}
    }
    more.isEnabled=online && !loading && hasMore
    if !online{note.stringValue=loc("Connettiti a %1$@ per leggere gli obiettivi.", network.store.title)}
    let reload=online && (changed || !wasOnline);wasOnline=online
    if reload{start()}
  }
  private func fetch(reset:Bool){
    defer { onDisplayProjectionChanged?() }
    guard !loading,!disposed,network.state.online else{if !network.state.online{note.stringValue=loc("Connettiti a %1$@ per leggere gli obiettivi.", network.store.title)};return}
    loading=true;more.isEnabled=false
    readPage(offset:reset ? 0:items.count,target:reset ? max(100,items.count):items.count+100,accumulated:reset ? []:items,expectedSchema:reset ? nil:schemaHash,refresh:reset,epoch:network.generation,account:network.state.steamID)
  }
  private func readPage(offset:Int,target:Int,accumulated:[ReadyAchievement],expectedSchema:UInt32?,refresh requestedRefresh:Bool,epoch:UUID,account:String){
    let limit=min(200,max(1,target-offset))
    let targetID = !gameID.isEmpty ? gameID : String(appID)
    var opts:[String:Any]=["gameID":targetID,"language":language,"offset":offset,"limit":limit,"refresh":requestedRefresh]
    if let namespace,!namespace.isEmpty{opts["namespace"]=namespace}
    requestID=network.request("achievements",options:opts){[weak self]event in
      guard let self,!self.disposed,self.network.generation==epoch,self.network.state.steamID==account else{return}
      guard ["result","error"].contains(event["type"]as?String ?? "")else{return}
      defer { self.onDisplayProjectionChanged?() }
      self.requestID=nil
      guard let page=ReadySocialData.achievements(event,app:self.appID,gameID:self.gameID,offset:offset) else{
        self.loading=false
        self.note.stringValue=ReadySocialData.error(event,operation:"achievements",store:self.network.store);self.more.isEnabled=self.hasMore;return
      }
      if let old=expectedSchema,old != page.schemaHash{
        self.loading=false
        self.items.removeAll();self.schemaHash=nil;self.hasMore=false;self.more.isEnabled=false;self.detail.stringValue="";self.summary.stringValue=loc("Obiettivi cambiati");self.note.stringValue=loc("Riapri l’elenco per caricare la versione attuale.");self.updateRows();return
      }
      let existing=Set(accumulated.map(\.key))
      guard !page.achievements.contains(where:{existing.contains($0.key)})else{
        self.loading=false;self.more.isEnabled=self.hasMore;self.note.stringValue=loc("Riapri gli obiettivi per ricaricare l’elenco.");return
      }
      let combined=accumulated+page.achievements
      if page.hasMore,combined.count<target{
        self.readPage(offset:offset+page.achievements.count,target:target,accumulated:combined,expectedSchema:page.schemaHash,refresh:false,epoch:epoch,account:account);return
      }
      self.loading=false
      let changed=self.items != combined
      self.items=combined
      self.schemaHash=page.schemaHash
      self.schemaVersion=page.schemaVersion;self.totalCount=page.total;self.unlockedCount=page.unlocked;self.stateComplete=page.personalStateComplete
      self.hasMore=page.hasMore;self.more.isEnabled=page.hasMore
      self.updateSummary();if changed{self.updateRows()}
      self.persistMetadata(account:account)
    }
  }
  private func updateSummary(){
    summary.stringValue=loc("%1$@ / %2$@ sbloccati", "\(unlockedCount)", "\(totalCount)")
    note.stringValue=stateComplete ? (hasMore ? loc("%1$@ di %2$@ caricati.", "\(items.count)", "\(totalCount)"):""):loc("%1$@ non ha fornito alcuni stati personali. Riapri l’elenco per riprovare.", network.store.title)
    more.isEnabled=network.state.online && !loading && hasMore
    needsLayout=true
  }
  private func persistMetadata(account:String){
    guard appID>0,let stateCache,let schemaHash else{return}
    let profile=network.profile,app=appID,locale=language
    let snapshot=ReadyAchievementCache.Snapshot(items:items,total:totalCount,unlocked:unlockedCount,schemaHash:schemaHash,schemaVersion:schemaVersion,personalStateComplete:stateComplete,hasMore:hasMore,loadedCount:items.count,fetchedAt:Date())
    Task{
      if await stateCache.save(snapshot,profile:profile,account:account,app:app,language:locale){return}
      guard snapshot.items.count>100 else{return};let prefix=Array(snapshot.items.prefix(100))
      let short=ReadyAchievementCache.Snapshot(items:prefix,total:snapshot.total,unlocked:snapshot.unlocked,schemaHash:snapshot.schemaHash,schemaVersion:snapshot.schemaVersion,personalStateComplete:snapshot.personalStateComplete,hasMore:prefix.count<snapshot.total,loadedCount:prefix.count,fetchedAt:snapshot.fetchedAt)
      await stateCache.save(short,profile:profile,account:account,app:app,language:locale)
    }
  }
  private func updateRows(){
    rows=items.filter{!$0.hidden || ($0.stateKnown && $0.unlocked)}
    listVersion = UUID()
    table.reloadData();fitTableWidth();detail.stringValue="";needsLayout=true
    onDisplayProjectionChanged?()
  }
  var displayListContainer: NSView? { scroll }
  var displayList: (frame: CGRect, version: String, rows: [DisplayListRow], selected: Int, background: NSColor?)? {
    let visible = table.rows(in: table.visibleRect)
    let entries = rows.enumerated().map { index, item in
      DisplayListRow(title: achievementTitle(item), kind: .achievement, detail: achievementState(item),
        tint: item.unlocked ? .white
          : NSColor(white: 0.78, alpha: 1),
        image: NSLocationInRange(index, visible) ? icons.image(for: achievementIcon(item)) : nil)
    }
    return (convert(scroll.bounds, from: scroll), listVersion.uuidString, entries, table.selectedRow, .clear)
  }
  func selectDisplayRow(_ row: Int, version: String, activate: Bool) {
    guard !disposed, version == listVersion.uuidString, rows.indices.contains(row) else { return }
    table.selectRowIndexes(IndexSet(integer: row), byExtendingSelection: false)
    table.scrollRowToVisible(row)
    selectAchievement()
  }
  func tableView(_ tableView: NSTableView, rowViewForRow row:Int) -> NSTableRowView? {
    MetalTableRowView()
  }
  func numberOfRows(in tableView:NSTableView)->Int{rows.count}
  func tableView(_ tableView:NSTableView,shouldSelectRow row:Int)->Bool{rows.indices.contains(row)}
  func tableView(_ tableView:NSTableView,viewFor tableColumn:NSTableColumn?,row:Int)->NSView?{
    guard rows.indices.contains(row)else{return nil}
    let item=rows[row]
    let id=NSUserInterfaceItemIdentifier("ready.achievement.row")
    let cell=(tableView.makeView(withIdentifier:id,owner:self)as?ReadyAchievementRowView) ?? ReadyAchievementRowView(frame:.zero);cell.identifier=id
    cells.add(cell)
    configure(cell,item:item);return cell
  }
  private func configure(_ cell:ReadyAchievementRowView,item:ReadyAchievement){
    cell.configure(title: achievementTitle(item), state: achievementState(item), image: icons.image(for: achievementIcon(item)))
  }
  private func achievementTitle(_ item: ReadyAchievement) -> String { item.name.isEmpty ? loc("Obiettivo %1$@", "\(item.key)") : item.name }
  private func achievementState(_ item: ReadyAchievement) -> String {
    if !item.stateKnown { return loc("Stato personale non disponibile") }
    if item.unlocked { return loc("Sbloccato") }
    return item.progress.map { loc("Progresso %1$@%", "\(Int($0 * 100))") } ?? loc("Da sbloccare")
  }
  private func achievementIcon(_ item: ReadyAchievement) -> String? {
    item.unlocked ? (item.icon ?? item.lockedIcon) : (item.lockedIcon ?? item.icon)
  }
  private func refreshIcons(){
    defer { onDisplayProjectionChanged?() }
    guard !disposed else{return};let visible=table.rows(in:table.visibleRect)
    guard visible.location != NSNotFound,visible.length>0 else{return}
    for row in visible.location..<min(rows.count,visible.location+visible.length){
      if let cell=table.view(atColumn:0,row:row,makeIfNecessary:false)as?ReadyAchievementRowView{configure(cell,item:rows[row])}
    }
  }
  func tableViewSelectionDidChange(_ notification:Notification){selectAchievement()}
  @objc private func selectAchievement(){
    guard rows.indices.contains(table.selectedRow)else{return};let item=rows[table.selectedRow]
    var text=item.description
    if let time=item.unlockedAt{let formatter=DateFormatter();formatter.dateStyle = .medium;formatter.timeStyle = .short;text+=loc("\nSbloccato il ")+formatter.string(from:Date(timeIntervalSince1970:Double(time)))}
    detail.stringValue=text;needsLayout=true;onDisplayProjectionChanged?()
  }
  @objc private func loadMore(){fetch(reset:false)}
}
