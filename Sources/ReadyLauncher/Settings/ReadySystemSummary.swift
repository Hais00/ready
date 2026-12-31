// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore

/// The settings index owns the inventory for as long as it is visible.
/// Both renderers use these labels and bar frames, independently of the
/// selected detail document. There are no settings actions in this view.
@MainActor final class ReadySystemSummary: NSView {
  private(set) var info: SettingsSystemInfo
  var onUpdate: ((SettingsSystemInfo) -> Void)?
  private var readTask: Task<Void,Never>?
  private var lastViewport = CGSize.zero
  private var projection: DisplayPageProjection?
  private let reader: @Sendable () -> SettingsSystemInfo
  override var isFlipped: Bool { true }

  init(cached:SettingsSystemInfo?, reader:@escaping @Sendable () -> SettingsSystemInfo) {
    self.info = cached ?? .initial()
    self.reader = reader
    super.init(frame:.zero)
    identifier = .init("ready.settings.system")
    setAccessibilityRole(.group)
    setAccessibilityLabel(loc("Sistema"))
  }
  required init?(coder:NSCoder) { fatalError("init(coder:) is not used") }

  override func viewDidMoveToWindow() {
    super.viewDidMoveToWindow()
    let workspace = NSWorkspace.shared.notificationCenter
    workspace.removeObserver(self)
    NotificationCenter.default.removeObserver(self)
    readTask?.cancel()
    guard window != nil else { return }
    for notification in [NSWorkspace.didMountNotification, NSWorkspace.didUnmountNotification,
                         NSWorkspace.didRenameVolumeNotification] {
      workspace.addObserver(self,selector:#selector(sourceChanged(_:)),name:notification,object:nil)
    }
    NotificationCenter.default.addObserver(self,selector:#selector(sourceChanged(_:)),
      name:NSApplication.didBecomeActiveNotification,object:NSApp)
    refresh()
  }

  @objc private func sourceChanged(_ note:Notification) { refresh() }

  func refresh() {
    guard window != nil else { return }
    readTask?.cancel()
    let read = reader
    readTask = Task.detached(priority:.utility) { [weak self] in
      guard !Task.isCancelled else { return }
      let result = read()
      guard !Task.isCancelled else { return }
      await self?.receive(result)
    }
  }

  private func receive(_ value:SettingsSystemInfo) {
    guard !Task.isCancelled, window != nil, info != value else { return }
    info = value
    lastViewport = .zero
    projection = nil
    onUpdate?(value)
  }

  func capture() -> DisplayPageProjection? {
    guard !bounds.isEmpty else { return nil }
    if let projection { return projection }
    let display = DisplayPageControls()
    display.select(self,title:info.model,message:"")
    projection = display.capture()
    return projection
  }

  func arrange(in viewport: CGSize) {
    guard viewport.width > 0, viewport.height > 0, lastViewport != viewport else { return }
    lastViewport = viewport
    projection = nil
    subviews.forEach { $0.removeFromSuperview() }
    frame = CGRect(origin:.zero,size:viewport)

    let small = viewport.width < 465
    let inset: CGFloat = small ? 6 : 16
    let width = max(0,viewport.width - 2*inset)
    let step = max(35, min(49, floor(viewport.height * 0.075)))
    let bodySize:CGFloat = small ? 14 : 16
    var y:CGFloat = 0

    func label(_ text:String, x:CGFloat, width w:CGFloat, size:CGFloat, strong:Bool = false,
               muted:Bool = false, right:Bool = false, at top:CGFloat, height:CGFloat) {
      let field = NSTextField(labelWithString:text)
      field.font = .systemFont(ofSize:size,weight:strong ? .semibold : .regular)
      field.textColor = .init(white:1,alpha:muted ? 0.72 : 0.98)
      field.alignment = right ? .right : .left
      field.lineBreakMode = .byTruncatingTail
      field.maximumNumberOfLines = 1
      let h = ceil(field.intrinsicContentSize.height)
      field.frame = CGRect(x:inset+x,y:top+floor((height-h)/2),width:max(0,w),height:h)
      addSubview(field)
    }
    func line(_ top:CGFloat, fraction:CGFloat = 1, height:CGFloat = 1, alpha:CGFloat = 0.13) {
      guard fraction > 0 else { return }
      let bar = NSView(frame:CGRect(x:inset+2,y:top,width:max(0,(width-4)*fraction),height:height))
      bar.wantsLayer = true
      bar.layer?.cornerRadius = height/2
      bar.layer?.backgroundColor = NSColor(white:1,alpha:alpha).cgColor
      bar.setAccessibilityElement(false)
      addSubview(bar)
    }
    func pair(_ name:String,_ value:String, size:CGFloat, height:CGFloat, heading:Bool = false) {
      let font = NSFont.systemFont(ofSize:size,weight:heading ? .semibold : .regular)
      let headWidth = ceil((name as NSString).size(withAttributes:[.font:font]).width) + 6
      let valueSize = heading ? bodySize : size
      let valueWidth = ceil((value as NSString).size(withAttributes:[.font:NSFont.systemFont(ofSize:valueSize)]).width) + 6
      if headWidth + valueWidth + 18 > width {
        let h = max(20,ceil(size*1.35))
        label(name,x:0,width:width,size:size,strong:heading,muted:!heading,at:y,height:h)
        label(value,x:0,width:width,size:valueSize,muted:heading,at:y+h,height:h)
        y += 2*h + 8
      } else {
        label(name,x:0,width:width-valueWidth-12,size:size,strong:heading,muted:!heading,at:y,height:height)
        label(value,x:width-valueWidth,width:valueWidth,size:valueSize,muted:heading,right:true,at:y,height:height)
        y += height
      }
    }

    pair(info.model,info.system,size:small ? 21 : 25,height:step+6,heading:true)
    line(y+2)
    y += 8
    for (name,value) in info.details { pair(name,value,size:bodySize,height:step) }
    y += min(26,step*0.52)
    label(loc("Dischi"),x:0,width:width,size:small ? 18 : 20,strong:true,at:y,height:32)
    if info.volumes.count > 1 {
      label(loc("%1$@ volumi",String(info.volumes.count)),x:width/2,width:width/2,size:bodySize,
            muted:true,right:true,at:y,height:32)
    }
    y += 36
    for volume in info.volumes {
      let top = y
      let size:CGFloat = small ? 13 : 15
      let text = volume.space
      let spaceWidth = ceil((text as NSString).size(withAttributes:[.font:NSFont.systemFont(ofSize:size)]).width) + 8
      let stacked = width-spaceWidth < 114
      label(volume.name,x:0,width:stacked ? width : width-spaceWidth-10,size:bodySize,strong:true,at:y,height:26)
      if stacked { y += 21 }
      label(text,x:stacked ? 0 : width-spaceWidth,width:stacked ? width : spaceWidth,
            size:size,muted:true,right:!stacked,at:y,height:26)
      line(y+32,height:4,alpha:0.16)
      line(y+32,fraction:volume.used,height:4,alpha:0.88)
      y = max(y+56,top+floor(step*1.46))
    }
    if info.volumes.isEmpty {
      label(info.loading ? loc("Caricamento…") : loc("Nessun volume disponibile"),x:0,width:width,size:bodySize,muted:true,at:y,height:28)
      y += 36
    }
    frame.size.height = max(viewport.height,y)
  }
}
