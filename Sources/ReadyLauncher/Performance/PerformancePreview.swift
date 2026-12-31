// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import ReadyTelemetry

/// `ready --performance-overlay-preview DIRECTORY`: drives the real counters
/// path without a game. A synthetic engine writes GPU sensors and present times
/// into a session file exactly as ReadyGPU.dylib and ReadyVulkanPresent do;
/// PerformanceMonitor reads it with the Mac's sensors; the on-screen display
/// (column and row) and the overlay widget are rendered to PNG files.
@MainActor enum PerformancePreview {
  static func run(directory:URL)->Int32 {
    let environment = ProcessInfo.processInfo.environment
    let jsonOnly = environment["READY_PERFORMANCE_PREVIEW_JSON_ONLY"] == "1"
    let synthetic = jsonOnly || environment["READY_PERFORMANCE_PREVIEW_SYNTHETIC"] == "1"
    guard let session=GameTelemetrySession(sessionID:UUID()) else{print("telemetry file: failed");return 1}
    setenv(READY_TELEMETRY_ENVIRONMENT,session.path,1)
    guard let shared=ready_telemetry_shared() else{print("engine side: map failed");return 1}
    // GPU block, as the NVML sampler publishes it.
    ready_telemetry_gpu_begin(shared)
    shared.pointee.gpu_vendor=0x10de;shared.pointee.gpu_device=0x1e07
    withUnsafeMutableBytes(of:&shared.pointee.gpu_driver){_=strlcpy($0.baseAddress!.assumingMemoryBound(to:CChar.self),"nvidia",32)}
    let values:[(ReadyGPUSensor,Double)]=[(READY_GPU_CORE_CLOCK_MHZ,1845),(READY_GPU_CORE_CLOCK_MAX_MHZ,2100),
      (READY_GPU_MEMORY_CLOCK_MHZ,7000),(READY_GPU_SHADER_CLOCK_MHZ,1845),(READY_GPU_LOAD_PERCENT,97),
      (READY_GPU_MEMORY_CONTROLLER_PERCENT,61),(READY_GPU_TEMPERATURE_C,71),(READY_GPU_POWER_W,248.4),
      (READY_GPU_POWER_LIMIT_W,260),(READY_GPU_FAN_COUNT,2),(READY_GPU_FAN_PERCENT,58),(READY_GPU_VRAM_USED_MIB,8120),
      (READY_GPU_VRAM_TOTAL_MIB,11264),(READY_GPU_BAR1_USED_MIB,210),(READY_GPU_BAR1_TOTAL_MIB,256),
      (READY_GPU_PCIE_GENERATION,3),(READY_GPU_PCIE_WIDTH,4),(READY_GPU_PCIE_RX_MIB_S,812),(READY_GPU_PCIE_TX_MIB_S,95),
      (READY_GPU_PERFORMANCE_STATE,0),(READY_GPU_CLOCK_LIMIT_REASONS,4)]
    withUnsafeMutableBytes(of:&shared.pointee.gpu){raw in
      let slots=raw.bindMemory(to:Double.self)
      for(sensor,value)in values{slots[Int(sensor.rawValue)]=value}
    }
    ready_telemetry_gpu_end(shared,clock_gettime_nsec_np(CLOCK_UPTIME_RAW))
    // Five seconds of frames around 90 FPS with periodic hitches, ending now.
    let now=clock_gettime_nsec_np(CLOCK_UPTIME_RAW)
    var times=[UInt64](),t=now-5_000_000_000
    var index=0
    while t<now {
      times.append(t);index+=1
      t+=index%97==0 ? 34_000_000:UInt64(10_500_000+(index*7919)%1_800_000)
    }
    for time in times{ready_telemetry_record_frame(shared,time)}
    // The stream to Ready's window, as ReadyVulkanPresent records it: PyroWave
    // at 2560x1440, shown at the 120 Hz screen's pace behind the game's frames.
    session.setRequestedMegabits(3000)
    guard ready_telemetry_requested_mbps(shared)==3000 else{print("bitrate request: not received");return 1}
    var info=ReadyTelemetryStreamInfo()
    info.transport=READY_STREAM_PYROWAVE.rawValue;info.chroma=444
    info.source_width=2560;info.source_height=1440;info.output_width=2560;info.output_height=1440
    info.refresh_hz=120;info.target_mbps=3000;info.budget_bytes=3_125_000
    ready_telemetry_publish_stream_info(shared,&info)
    for(n,time)in times.enumerated() {
      var frame=ReadyTelemetryStreamFrame()
      frame.shown_ns=time+6_000_000+UInt64((n*104729)%1_500_000)
      frame.latency_us=UInt32(6_000+(n*104729)%1_500_000/1000)
      frame.gpu_us=UInt32(4_100+(n*31)%700);frame.encode_us=UInt32(1_350+(n*17)%240)
      frame.decode_us=UInt32(1_900+(n*13)%400);frame.display_us=UInt32(380+(n*7)%120)
      frame.bytes=UInt32(2_900_000+(n*7919)%200_000)
      ready_telemetry_record_stream(shared,&frame)
    }
    // Tuning, both directions: Ready's request read by the engine side, the
    // engine's capabilities and answer read back by Ready.
    var tuned=GPUTuningProfile(name:"Silenzioso")
    tuned.fanMode = .curve;tuned.powerPercent=90;tuned.coreOffset=105;tuned.memoryOffset=400;tuned.coreMaximum=1860
    tuned.temperatureLimit=78;tuned.ledMode = .steady;tuned.ledColor="2D8CFF";tuned.ledBrightness=60
    session.setTuning(tuned.requestText)
    var seen:UInt64=0
    var requested=[CChar](repeating:0,count:Int(READY_TELEMETRY_TEXT))
    guard ready_telemetry_take_tuning(shared,&seen,&requested,requested.count),String(cString:requested)==tuned.requestText else{
      print("tuning request: not received");return 1
    }
    ready_telemetry_publish_capabilities(shared,Self.nvidiaCapabilities)
    ready_telemetry_publish_status(shared,seen,"power=ok 234W\ntemperature=ok 78C\nclock.core_offset=ok +105MHz\n" +
      "clock.memory_offset=ok +400MHz\nclock.core_max=ok 1860MHz\nfan=ok curve\nled=ok applied\n")
    session.attach(supervisorPID:getpid())
    var latest=PerformanceSnapshot()
    // A one-shot synthetic burst is stale by the second CPU sample.
    // Keep its live graph while the independent process sensors warm up.
    session.update(&latest)
    if synthetic {
      latest.systemChannels = ["system.cpu", "system.memory"]
      latest.values["system.cpu"] = 42
      latest.values["system.memory"] = 8.6
      latest.values["game.cpu"] = 63
    } else {
      PerformanceMonitor.shared.remembersCards=false
      PerformanceMonitor.shared.begin(session)
      let observation = PerformanceMonitor.shared.observe { sample in
        if !latest.hasFrames && sample.values["stream.encode"] != nil {
          latest = sample
        } else {
          for (key, value) in sample.values where key.hasPrefix("system.") || key.hasPrefix("game.") {
            latest.values[key] = value
          }
          for (key, value) in sample.texts where key.hasPrefix("system.") { latest.texts[key] = value }
        }
      }
      let deadline=Date().addingTimeInterval(4)
      while Date()<deadline,!(latest.hasFrames && latest.values["system.cpu"] != nil && latest.values["game.cpu"] != nil &&
                              latest.values["stream.encode"] != nil) {
        RunLoop.main.run(until:Date().addingTimeInterval(0.1))
      }
      observation.invalidate()
    }
    // The resident renderer keeps its writer while a fresh game opens a
    // reader. The new session counts only the frames after it attached.
    let rendererFile = URL(fileURLWithPath: session.path)
    guard let resident = GameTelemetrySession(sessionID: UUID(), rendererFile: rendererFile) else {
      print("resident telemetry: reader unavailable")
      return 1
    }
    var before = PerformanceSnapshot()
    resident.update(&before)
    for frame in 1...3 { ready_telemetry_record_frame(shared, now + UInt64(frame) * 10_000_000) }
    var after = PerformanceSnapshot()
    resident.update(&after)
    resident.close()
    guard before.values["frames"] == 0, after.values["frames"] == 3, after.hasGPU,
      FileManager.default.fileExists(atPath: rendererFile.path) else {
      print("resident telemetry: session baseline or ownership mismatch")
      return 1
    }
    print("resident telemetry: new frames 3/3, GPU data and owner file retained")
    if !synthetic { PerformanceMonitor.shared.end(session) }
    for sensor in PerformanceSensors.all{print(sensor.id,"=",sensor.format(latest))}
    guard latest.hasFrames,latest.hasGPU else{print("snapshot: incomplete");return 1}
    guard latest.streamInfo.transport == .pyrowave,latest.values["stream.bitrate"] != nil,latest.streamFrameTimes.count>1 else{
      print("stream: not read back");return 1
    }

    try? FileManager.default.createDirectory(at:directory,withIntermediateDirectories:true)
    var column=PerformanceOverlaySettings();column.showOnGame=true
    column.sensors=["fps","frametime","fps.average","fps.liveLow1","fps.low1","frames.stutter","frametime.p99","gpu.load","gpu.core_clock","gpu.temperature",
                    "gpu.power","gpu.fan","gpu.vram","system.cpu","system.memory","game.cpu",
                    "stream.fps","stream.frametime","stream.encode","stream.decode","stream.latency","stream.bitrate"]
    column.graphSource = .both
    var row=column;row.layout = .row;row.corner = .bottomRight
    row.sensors=["fps","fps.liveLow1","frametime","gpu.load","gpu.temperature","system.cpu"]
    var fixtures = [("osd-column", column, latest), ("osd-row", row, latest)]
    if synthetic {
      var compact = column
      compact.size = .small
      compact.graphSource = .game
      compact.sensors = ["fps", "frametime", "fps.liveLow1", "gpu.load", "gpu.temperature", "gpu.vram",
                         "system.cpu", "system.gpu", "system.memory"]
      var compactSnapshot = latest
      compactSnapshot.gpuProfile = GPUCounterProfile(vendor: 0x10de, device: 0x1e07, driver: "nvidia-620.85.02",
        supported: 0x38e7fffcccecff)
      compactSnapshot.systemChannels?.insert("system.gpu")
      compactSnapshot.values["system.gpu"] = 28
      fixtures.append(("osd-compact", compact, compactSnapshot))

      var dense = column
      dense.size = .large
      dense.sensors = PerformanceSensors.all.map(\.id)
      var denseSnapshot = latest
      denseSnapshot.gpuProfile = GPUCounterProfile(wire: "v1 4318 7687 nvidia \(GPUCounterProfile.known) 0")
      fixtures.append(("osd-dense", dense, denseSnapshot))
      dense.layout = .row
      fixtures.append(("osd-dense-row", dense, denseSnapshot))

      var apple = column
      apple.sensors = ["fps", "frametime", "gpu.load", "system.cpu", "game.cpu"]
      apple.moveGroup(.system, by: -1, among: [.frames, .system, .game])
      var appleSnapshot = latest
      appleSnapshot.streamInfo.transport = .apple
      appleSnapshot.gpuProfile = nil
      appleSnapshot.gpuVendor = 0
      appleSnapshot.streamFrameTimes = []
      fixtures.append(("osd-apple", apple, appleSnapshot))
    }
    for (name, settings, snapshot) in fixtures {
      if !jsonOnly {
        let game = NSView(frame: CGRect(x: 0, y: 0, width: 1280, height: 720))
        game.wantsLayer = true
        game.layer?.backgroundColor = NSColor(red: 0.18, green: 0.26, blue: 0.34, alpha: 1).cgColor
        let osd = PerformanceOSDView(settings: settings)
        game.addSubview(osd)
        osd.show(snapshot)
        write(game, to: directory.appendingPathComponent(name + ".png"))
      }
      do {
        var projection = snapshot
        projection.streamInfo.outputWidth = 1280
        projection.streamInfo.outputHeight = 720
        let content = DisplayPerformanceContent(projection, settings: settings, widgetWidth: 900)
        try JSONEncoder().encode(content).write(to: directory.appendingPathComponent(name + ".json"), options: .atomic)
      } catch {
        print("Qt performance preview: \(error.localizedDescription)")
        return 1
      }
    }
    let page=NSView(frame:NSRect(x:0,y:0,width:980,height:10));page.wantsLayer=true
    page.layer?.backgroundColor=NSColor(white:0.07,alpha:1).cgColor
    let widget=PerformanceWidgetView(settings:column)
    widget.appearance=NSAppearance(named:.darkAqua)
    widget.show(latest)
    let height=widget.preferredHeight(for:900)
    page.setFrameSize(NSSize(width:980,height:height+40))
    widget.frame=NSRect(x:40,y:20,width:900,height:height);page.addSubview(widget)
    widget.layoutSubtreeIfNeeded()
    if !jsonOnly { write(page,to:directory.appendingPathComponent("overlay-widget.png")) }
    let projection = DisplayPageControls()
    projection.select(page, title: "", message: "", background: NSColor(white: 0.07, alpha: 1))
    do {
      try JSONEncoder().encode(projection.capture())
        .write(to: directory.appendingPathComponent("overlay-widget.json"), options: .atomic)
    } catch {
      print("Qt widget preview: \(error.localizedDescription)")
      return 1
    }
    // Personalizza: counters, the display's look and the PyroWave bitrate.
    let customize=PerformanceCustomizeView(settings: column)
    var picker = latest
    // Reproduce a captured capability list in this preview only. Never
    // substitute readings in a live session or publish synthetic telemetry.
    if let wire = environment["READY_PREVIEW_GPU_PROFILE"] {
      guard let profile = GPUCounterProfile(wire: wire) else { print("invalid sensor inventory"); return 1 }
      picker.gpuProfile = profile
      picker.gpuDevice = profile.device
      picker.gpuVendor = profile.vendor
      picker.gpuDriver = profile.driver
      let ids = GPUCounters.entries.filter { picker.availableChannels.offers($0.sensor.id) }.map { $0.sensor.id }
      do {
        let data = try JSONSerialization.data(withJSONObject: ids)
        try data.write(to: directory.appendingPathComponent("gpu-counters.json"), options: .atomic)
      } catch {
        print("could not write sensor inventory")
        return 1
      }
      print("READY_PREVIEW_GPU counters=\(ids.count)")
    }
    customize.refreshChannels(picker)
    let customizePage = NSView(frame: .zero)
    customizePage.wantsLayer = true
    customizePage.layer?.backgroundColor=NSColor(white:0.07,alpha:1).cgColor
    customizePage.addSubview(customize)
    projection.select(customizePage, title: "", message: "", background: NSColor(white: 0.07, alpha: 1))
    func exportChooser(_ name: String) throws {
      let height = customize.preferredHeight(for: 900)
      customizePage.setFrameSize(CGSize(width: 980, height: height + 40))
      customize.frame = CGRect(x: 40, y: 20, width: 900, height: height)
      if !jsonOnly { write(customizePage, to: directory.appendingPathComponent(name + ".png")) }
      try JSONEncoder().encode(projection.capture())
        .write(to: directory.appendingPathComponent(name + ".json"), options: .atomic)
    }

    func chooserAction(_ id: String) -> PerformancePickerButton? {
      customize.focusableControls.compactMap { $0 as? PerformancePickerButton }
        .first { $0.identifier?.rawValue == "performance.picker." + id }
    }

    do {
      try exportChooser("customize")
      if let menu = chooserAction("menu.gpu") {
        menu.activate()
        try exportChooser("customize-gpu")
        menu.activate()
      }
      if let expand = chooserAction("preview-size") {
        expand.activate()
        try exportChooser("customize-preview")
      }
    } catch {
      print("Qt chooser preview: \(error.localizedDescription)")
      return 1
    }

    if synthetic { print("written:", directory.path); return 0 }

    // Prestazioni › Performance, on the RTX (live answer above) and on a Vega.
    guard latest.tuningCapabilities.isNVIDIA,latest.tuningStatus.errors.isEmpty,!latest.tuningStatus.items.isEmpty else{
      print("tuning answer: not read back");return 1
    }
    var nvidiaStore=GPUTuningStore();nvidiaStore.profiles=[GPUTuningProfile(name:"Predefinito"),tuned]
    nvidiaStore.defaultProfile=tuned.id
    var amdProfile=GPUTuningProfile(name:"Vega undervolt")
    amdProfile.fanMode = .fixed;amdProfile.fanPercent=45;amdProfile.powerPercent=120;amdProfile.amdCurveEnabled=true
    let amdCaps=GPUTuningCapabilities(text:Self.amdCapabilities)
    amdProfile.amdCore=amdCaps.points("amd.sclk").map{var p=$0;p.millivolts=min(p.millivolts,1050);return p}
    amdProfile.ledMode = .cycle
    var amdStore=GPUTuningStore();amdStore.profiles=[amdProfile];amdStore.defaultProfile=amdProfile.id
    var amdSnapshot=PerformanceSnapshot();amdSnapshot.gpuVendor=0x1002;amdSnapshot.gpuDevice=0x687f
    amdSnapshot.tuningCapabilities=amdCaps
    amdSnapshot.tuningStatus=GPUTuningStatus(text:"power=ok 264W\namd.overdrive=ok points=8 write=0 commit=1\nfan=ok fixed\nled=ok applied\n")
    amdSnapshot.values["gpu.temperature"]=64
    for(name,store,snapshot)in [("tuning-nvidia",nvidiaStore,latest),("tuning-amd",amdStore,amdSnapshot)] {
      let view=GPUTuningView(place:.settings,store:store)
      view.show(snapshot)
      let h=view.preferredHeight(for:900)
      let canvas=NSView(frame:NSRect(x:0,y:0,width:980,height:h+40));canvas.wantsLayer=true
      canvas.layer?.backgroundColor=NSColor(white:0.07,alpha:1).cgColor
      view.frame=NSRect(x:40,y:20,width:900,height:h);canvas.addSubview(view)
      write(canvas,to:directory.appendingPathComponent(name+".png"))
    }
    print("written:",directory.path)
    return 0
  }

  static let nvidiaCapabilities="""
    vendor=nvidia
    fan.count=2
    fan.control=1
    fan.min=30
    fan.max=100
    temperature.slowdown=91
    temperature.shutdown=94
    fan.emergency=88
    temperature.control=1
    temperature.default=83
    temperature.min=65
    temperature.max=90
    power.control=1
    power.default=260
    power.min=100
    power.max=330
    clock.offset=1
    clock.core_offset.min=-1000
    clock.core_offset.max=1000
    clock.memory_offset.min=-2000
    clock.memory_offset.max=6000
    clock.core_max.control=1
    clock.core_max.min=300
    clock.core_max.max=2160
    curve=offset
    led=1
    led.name=MSI GeForce RTX 2080 Ti Gaming X Trio
    led.modes=off,static,breathing,cycle
    led.brightness=static,breathing,cycle
    led.speed=1

    """
  static let amdCapabilities="""
    vendor=amdgpu
    fan.count=1
    fan.control=1
    fan.min=0
    fan.max=100
    temperature.slowdown=85
    temperature.shutdown=115
    fan.emergency=82
    temperature.control=0
    power.control=1
    power.default=220
    power.min=0
    power.max=330
    clock.offset=0
    clock.core_max.control=0
    curve=points
    amd.overdrive=1
    amd.sclk.range=852:1800
    amd.mclk.range=167:1200
    amd.voltage.range=800:1200
    amd.sclk=0:852:800;1:991:900;2:1084:950;3:1138:1000;4:1200:1050;5:1401:1100;6:1536:1150;7:1630:1200
    amd.mclk=3:945:1100
    led=1
    led.name=Sapphire Radeon RX Vega 56/64 Nitro+
    led.modes=off,static,cycle
    led.brightness=static
    led.speed=0

    """

  private static func write(_ view:NSView,to url:URL) {
    view.layoutSubtreeIfNeeded()
    guard let image=view.bitmapImageRepForCachingDisplay(in:view.bounds) else{return}
    view.cacheDisplay(in:view.bounds,to:image)
    try? image.representation(using:.png,properties:[:])?.write(to:url)
  }
}
