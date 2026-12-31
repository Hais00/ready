// SPDX-License-Identifier: GPL-3.0-only
import Darwin
import Foundation
import ReadyTelemetry
import ReadyHostedView

/// The shared counters of one engine session: Ready creates the file, the
/// engine fills it (READY_TELEMETRY_FILE), Ready reads it. Also measures the
/// game's own processes (everything below the session's supervisor).
final class GameTelemetrySession:@unchecked Sendable {
  static let environmentKey=READY_TELEMETRY_ENVIRONMENT
  let path:String
  let sessionID:UUID
  private let lock=NSLock()
  /// Only the title that joined this exact owner uses its GPU blocks.
  let gpuService: String?
  private var file: TelemetryFile?
  private var reader: OpaquePointer? { file?.reader }
  private var frameBuffer = [UInt64](repeating: 0, count: 256)
  private var streamBuffer = [ReadyTelemetryStreamFrame](repeating: .init(), count: 128)
  private var gpuFrames = [ReadyTelemetryGPUFrame](repeating: .init(), count: 128)
  private var gpuSamples = [FrameSample]()
  private var gpuNext: UInt64 = 0
  private var gpuAfter: UInt64 = 0
  private var gpuEnabled = false
  private var streamLate = 0
  private var nextFrame:UInt64=0
  private var statistics=FrameStatistics()
  private var supervisor:pid_t=0
  private var previousCPU:(time:UInt64,cpu:UInt64)?
  private var processCPU:Double?,processMemory:Double?,processThreads:Double?
  private var lastProcessSample:UInt64=0
  private var closed=false
  let gameID:String?,gameTitle:String?
  // Stream to Ready's window (PyroWave or framebuffer): frames shown there.
  private var nextStream:UInt64=0
  private var unshownBase: UInt32 = 0
  private var lastPositiveMetalCount: UInt64 = 0
  private var zerosAtLastPositive: UInt32 = 0
  private var streamStatistics=FrameStatistics()
  private var streamRecent=[ReadyTelemetryStreamFrame]()
  private var streamInfo=StreamInfo()
  private var requestedMegabits:UInt32?
  private var streamPolicy:StreamSettings?

  // Only for the Ready Metal renderer returning a drawable to a Mac window.
  // Keep the main-thread publication independent from process/sensor sampling.
  private let nativeLock = NSLock()
  private var nativeWriter: UnsafeMutablePointer<ReadyTelemetryShared>?
  private var nativeTickets: [RHGNativeWindowFrame] = []
  private var lastNativeTicket: UInt64 = 0

  /// Submitted FPS and confirmed stream FPS are separate. A missing Metal
  /// callback never blocks a subsequent drawable or grows this table.
  func nativeWindowFrame(_ event: RHGNativeWindowFrame) {
    nativeLock.lock()
    defer { nativeLock.unlock() }
    guard let writer = nativeWriter, event.ticket > 0 else { return }
    let index = Int(event.ticket % UInt64(nativeTickets.count))
    if !event.completed {
      guard event.ticket > lastNativeTicket, event.requestNS > 0, event.width > 0, event.height > 0 else { return }
      lastNativeTicket = event.ticket
      nativeTickets[index] = event
      if event.packetBytes == 0 {
        // PyroWave's encoder publishes the negotiated chroma and rate. A
        // framebuffer is copied exactly into the same-size BGRA drawable.
        var info = ReadyTelemetryStreamInfo()
        info.transport = StreamInfo.Transport.framebuffer.rawValue
        info.source_width = event.width
        info.source_height = event.height
        info.output_width = event.width
        info.output_height = event.height
        info.refresh_hz = Double(event.refreshHz)
        ready_telemetry_publish_stream_info(writer, &info)
      }
      ready_telemetry_record_frame(writer, event.requestNS)
      return
    }

    let request = nativeTickets[index]
    guard request.ticket == event.ticket else { return }
    nativeTickets[index].ticket = 0
    var sample = ReadyTelemetryStreamFrame()
    let shown = event.presentedTime * 1_000_000_000
    if shown.isFinite, shown > 0, shown < Double(UInt64.max), UInt64(shown) >= request.requestNS {
      sample.shown_ns = UInt64(shown)
      sample.bytes = request.packetBytes
      sample.decode_us = request.packetBytes > 0 ? request.decodeUS : 0
      sample.gpu_us = request.gpuUS
      let display = (sample.shown_ns - request.requestNS) / 1000
      sample.display_us = UInt32(exactly: display) ?? 0
      // There is no guest start timestamp or isolated encoder duration.
    }
    ready_telemetry_metal_result(writer, &sample)
  }

  init?(sessionID:UUID,gameID:String?=nil,gameTitle:String?=nil,rendererFile:URL?=nil,
        gpuService: String? = nil, nativeWindow: Bool = false) {
    self.gameID=gameID;self.gameTitle=gameTitle
    self.sessionID=sessionID
    self.gpuService = gpuService
    if let rendererFile {
      path = rendererFile.path
      guard let file = TelemetryFile(path: path, create: false) else { return nil }
      self.file = file
      let reader = file.reader
      nextFrame = ready_telemetry_frame_count(reader)
      nextStream = ready_telemetry_stream_count(reader)
      gpuNext = ready_telemetry_gpu_frame_count(reader)
      unshownBase = max(1,ready_telemetry_metal_status(reader)) - 1
      return
    }
    let directory=FileManager.default.temporaryDirectory.appendingPathComponent("ready-telemetry",isDirectory:true)
    try? FileManager.default.createDirectory(at:directory,withIntermediateDirectories:true,attributes:[.posixPermissions:0o700])
    path = directory.appendingPathComponent(sessionID.uuidString + ".bin").path
    guard let file = TelemetryFile(path: path) else { return nil }
    self.file = file
    if nativeWindow, let writer = ready_telemetry_writer_open(path) {
      nativeTickets = .init(repeating: RHGNativeWindowFrame(), count: 64)
      nativeWriter = writer
    }
  }
  deinit{close()}

  func attach(supervisorPID:pid_t){lock.lock();supervisor=supervisorPID;lock.unlock()}

  func close() {
    lock.lock();defer{lock.unlock()}
    guard !closed else{return};closed=true
    nativeLock.withLock {
      if let nativeWriter { ready_telemetry_writer_close(nativeWriter) }
      nativeWriter = nil
      nativeTickets.removeAll()
    }
    file = nil
  }

  /// Frames the engine has shown in Ready's window (stream records), total.
  func streamFrameCount()->UInt64 {
    lock.lock();defer{lock.unlock()}
    guard !closed else{return 0}
    guard let reader else{return 0}
    return ready_telemetry_stream_count(reader)
  }

  /// Frames the engine has handed to Ready's window, total, whether or not
  /// macOS told when they were shown. A virtual or remote display never tells.
  func drawnFrameCount() -> UInt64 {
    lock.lock(); defer { lock.unlock() }
    guard !closed, let reader else { return 0 }
    return ready_telemetry_stream_count(reader) + UInt64(max(1, ready_telemetry_metal_status(reader)) - 1)
  }

  /// The session is over and nothing was ever shown. False once the file is closed: it cannot tell any more.
  var drewNothing: Bool {
    lock.lock(); let open = !closed && reader != nil; lock.unlock()
    return open && drawnFrameCount() == 0
  }

  func resetStatistics() {
    lock.lock(); defer { lock.unlock() }
    gpuAfter = clock_gettime_nsec_np(CLOCK_UPTIME_RAW)
    gpuSamples.removeAll(keepingCapacity: true)
    streamLate = 0
    if let reader {
      nextFrame = ready_telemetry_frame_count(reader)
      nextStream = ready_telemetry_stream_count(reader)
      gpuNext = ready_telemetry_gpu_frame_count(reader)
      unshownBase = max(1,ready_telemetry_metal_status(reader)) - 1
    }
    statistics.reset()
    streamStatistics.reset()
    streamRecent.removeAll(keepingCapacity: true)
  }

  func useResidentCounters() {
    updateSensors(PerformanceOverlaySettings.load())
  }

  func updateSensors(_ settings: PerformanceOverlaySettings, visible: Bool = true) {
    lock.lock(); defer { lock.unlock() }
    guard !closed else { return }
    guard let reader else { return }
    let clock = settings.sensors.contains("frametime.gpu") || (settings.showGraph && settings.graphSource == .gpu)
      || ProcessInfo.processInfo.environment["READY_HUD_GPU_CLOCK"] == "1"
    if clock != gpuEnabled {
      gpuEnabled = clock
      gpuSamples.removeAll(keepingCapacity: true)
      gpuAfter = clock_gettime_nsec_np(CLOCK_UPTIME_RAW)
      gpuNext = ready_telemetry_gpu_frame_count(reader)
      ready_telemetry_enable_gpu_clock(reader, clock)
    }
    if gpuService == nil { file?.requestSensors(visible ? settings.sensors : []) }
  }

  /// Drain bounded native rings without touching sensors or constructing UI snapshots.
  func collectFrames() {
    lock.lock(); defer { lock.unlock() }
    guard !closed else { return }
    if let reader { readFrames(reader); readStream(reader); readGPUFrames(reader) }
  }

  func setStreamPolicy(_ settings: StreamSettings) {
    lock.lock(); defer { lock.unlock() }
    guard !closed, settings != streamPolicy else { return }
    guard let reader else { return }
    ready_telemetry_set_stream_policy(reader, settings.requestedRate, UInt32(settings.chroma))
    requestedMegabits = nil
    streamPolicy = settings
  }

  /// The PyroWave bitrate for the engine (Mbps); applied from its next frame.
  func setRequestedMegabits(_ value:Int) {
    lock.lock();defer{lock.unlock()}
    let mbps=UInt32(clamping:max(1,value))
    guard !closed,mbps != requestedMegabits else{return}
    guard let reader else{return}
    ready_telemetry_set_requested_mbps(reader,mbps)
    streamPolicy = nil
    requestedMegabits=mbps
  }

  /// Sends the card settings (the whole state) to the engine; written before
  /// the game starts it is also what the engine reads at boot.
  func setTuning(_ text:String) {
    lock.lock();defer{lock.unlock()}
    if gpuService == nil { file?.setTuning(text) }
  }

  /// Reads what the engine published since the last call into SNAPSHOT.
  func update(_ snapshot:inout PerformanceSnapshot) {
    lock.lock();defer{lock.unlock()}
    guard !closed else{return}
    let now=clock_gettime_nsec_np(CLOCK_UPTIME_RAW)
    if let reader {
      readFrames(reader)
      readStream(reader)
      readGPUFrames(reader)
      if gpuService == nil { file?.readGPU(into: &snapshot, now: now) }
    }
    let end = max(now, statistics.lastTime, streamStatistics.lastTime)
    snapshot.graphEnd = end
    frameValues(into:&snapshot, now:end)
    streamValues(into:&snapshot, now:end)
    snapshot.gpuFrameTimes = gpuSamples.filter { end >= $0.end && end - $0.end < FrameStatistics.second }
    snapshot.values["frametime.gpu"] = snapshot.gpuFrameTimes.last?.ms
    snapshot.gameID=gameID;snapshot.gameTitle=gameTitle
    snapshot.sessionID=sessionID
    if now-lastProcessSample>=900_000_000{lastProcessSample=now;sampleProcesses(now)}
    snapshot.values["game.cpu"]=processCPU
    snapshot.values["game.memory"]=processMemory
    snapshot.values["game.threads"]=processThreads
  }

  private func readFrames(_ reader:OpaquePointer) {
    while true {
      let requested=nextFrame
      let count=frameBuffer.withUnsafeMutableBufferPointer{ready_telemetry_read_frames(reader,&nextFrame,$0.baseAddress,$0.count)}
      let gap=nextFrame-UInt64(count) != requested
      for index in 0..<count{statistics.add(frameBuffer[index],gap:gap && index==0)}
      if count<frameBuffer.count{break}
    }
  }

  private func frameValues(into snapshot:inout PerformanceSnapshot, now:UInt64) {
    snapshot.values["frames"]=Double(statistics.presented)
    let stalled = statistics.isStale(at: now)
    snapshot.values["fps"]=stalled ? 0 : statistics.currentFPS
    snapshot.values["frametime"]=stalled ? nil : statistics.lastFrameTime
    snapshot.values["fps.average"]=statistics.averageFPS
    if statistics.minimumFPS.isFinite{snapshot.values["fps.minimum"]=statistics.minimumFPS}
    if statistics.maximumFPS.isFinite{snapshot.values["fps.maximum"]=statistics.maximumFPS}
    snapshot.values["fps.low1"]=statistics.low(0.01)
    snapshot.values["fps.low01"]=statistics.low(0.001)
    snapshot.values["frametime.p99"]=statistics.percentile(0.99)
    snapshot.values["frametime.p95"]=statistics.percentile(0.95)
    snapshot.values["fps.liveLow1"] = statistics.liveLow(at: now)
    snapshot.values["frames.stutter"] = Double(statistics.stutters)
    snapshot.frameTimes = statistics.graph(at: now)
  }

  private func readGPUFrames(_ reader: OpaquePointer) {
    guard gpuEnabled else { return }
    while true {
      let requested = gpuNext
      let count = gpuFrames.withUnsafeMutableBufferPointer {
        ready_telemetry_read_gpu_frames(reader, &gpuNext, $0.baseAddress, $0.count)
      }
      if gpuNext - UInt64(count) != requested { gpuSamples.removeAll(keepingCapacity: true) }
      for item in gpuFrames.prefix(count) where item.host_ns >= gpuAfter &&
          item.host_ns > (gpuSamples.last?.end ?? 0) && item.duration_ns > 0 && item.duration_ns < FrameStatistics.second {
        gpuSamples.append(FrameSample(end: item.host_ns, ms: Double(item.duration_ns) * 1e-6))
      }
      if count < gpuFrames.count { break }
    }
    if let last = gpuSamples.last?.end {
      gpuSamples.removeFirst(gpuSamples.prefix { last - $0.end >= FrameStatistics.second }.count)
    }
  }

  private func readStream(_ reader:OpaquePointer) {
    var info=ReadyTelemetryStreamInfo()
    if ready_telemetry_read_stream_info(reader,&info) {
      streamInfo=StreamInfo(transport:StreamInfo.Transport(rawValue:info.transport) ?? .none,chroma:info.chroma,
                            sourceWidth:info.source_width,sourceHeight:info.source_height,
                            outputWidth:info.output_width,outputHeight:info.output_height,
                            refresh:info.refresh_hz,targetMegabits:info.target_mbps,budgetBytes:info.budget_bytes)
    }
    var batch = [ReadyTelemetryStreamFrame]()
    var gap = false
    while true {
      let requested = nextStream
      let count = streamBuffer.withUnsafeMutableBufferPointer {
        ready_telemetry_read_stream(reader, &nextStream, $0.baseAddress, $0.count)
      }
      if nextStream - UInt64(count) != requested {
        gap = true
        batch.removeAll(keepingCapacity: true)
        streamRecent.removeAll(keepingCapacity: true)
      }
      batch.append(contentsOf: streamBuffer.prefix(count))
      if count < streamBuffer.count { break }
    }
    // A producer can publish callbacks from multiple Metal threads. Restore
    // presentation order before computing intervals, including across reads.
    batch.sort { $0.shown_ns < $1.shown_ns }
    for item in batch {
      if item.shown_ns <= streamStatistics.lastTime {
        streamLate += 1
        continue
      }
      streamStatistics.add(item.shown_ns, gap: gap)
      gap = false
      streamRecent.append(item)
    }
    // Two seconds of records for the per-second averages.
    if let newest=streamRecent.last?.shown_ns,let keep=streamRecent.firstIndex(where:{newest-$0.shown_ns<2_000_000_000}),keep>0 {
      streamRecent.removeFirst(keep)
    }
  }

  private func streamValues(into snapshot:inout PerformanceSnapshot, now:UInt64) {
    snapshot.streamInfo=streamInfo
    guard streamInfo.transport != .none else{return}
    snapshot.texts["stream.transport"]=streamInfo.title
    if streamInfo.outputWidth>0 {
      var text="\(streamInfo.outputWidth)×\(streamInfo.outputHeight)"
      if streamInfo.chroma==420{text+=" 4:2:0"}else if streamInfo.chroma==444{text+=" 4:4:4"}
      snapshot.texts["stream.resolution"]=text
    }
    if streamInfo.transport == .pyrowave,streamInfo.budgetBytes>0 {
      // What the engine really uses: the per-frame budget over the screen's refresh.
      snapshot.values["stream.target"]=Double(streamInfo.budgetBytes)*8*max(1,streamInfo.refresh)/1e6
    }
    if let reader {
      let status = ready_telemetry_metal_status(reader)
      if status > 0, streamInfo.transport != .display {
        let zeros = status - 1
        snapshot.values["stream.unshown"] = Double(zeros &- unshownBase)
        let positive = ready_telemetry_stream_count(reader)
        if positive != lastPositiveMetalCount {
          lastPositiveMetalCount = positive
          zerosAtLastPositive = zeros
        }
        // Do not infer dropped frames or FPS from a series of missing
        // timestamps. Resume the displayed series on the next real sample.
        if zeros &- zerosAtLastPositive >= 8 && (positive == 0 || streamStatistics.isStale(at: now)) {
          snapshot.outputTimeMissing = true
          return
        }
      }
    }
    guard streamStatistics.presented>0 else{return}
    let stalled = streamStatistics.isStale(at: now)
    snapshot.values["stream.fps"]=stalled ? 0 : streamStatistics.currentFPS
    snapshot.values["stream.frametime"]=stalled ? nil : streamStatistics.lastFrameTime
    snapshot.values["stream.fps.average"]=streamStatistics.averageFPS
    snapshot.values["stream.low1"]=streamStatistics.low(0.01)
    snapshot.values["stream.p99"]=streamStatistics.percentile(0.99)
    snapshot.values["stream.liveLow1"] = streamStatistics.liveLow(at: now)
    snapshot.values["stream.low01"] = streamStatistics.low(0.001)
    if streamStatistics.minimumFPS.isFinite { snapshot.values["stream.minimum"] = streamStatistics.minimumFPS }
    snapshot.values["stream.stutter"] = Double(streamStatistics.stutters)
    snapshot.values["stream.late"] = Double(streamLate)
    snapshot.streamFrameTimes = streamStatistics.graph(at: now)
    // The last second's frames.
    guard !stalled, let newest=streamRecent.last?.shown_ns else{return}
    let window=streamRecent.filter{newest-$0.shown_ns<1_000_000_000}
    func average(_ value:(ReadyTelemetryStreamFrame)->UInt32)->Double? {
      let known=window.map(value).filter{$0>0}
      return known.isEmpty ? nil:Double(known.reduce(0){$0+UInt64($1)})/Double(known.count)/1000
    }
    snapshot.values["stream.encode"]=average{$0.encode_us}
    snapshot.values["stream.decode"]=average{$0.decode_us}
    snapshot.values["stream.display"]=average{$0.display_us}
    snapshot.values["stream.gpu_wait"]=average{$0.gpu_us}
    snapshot.values["stream.latency"]=average{$0.latency_us}
    let bytes=window.reduce(UInt64(0)){$0+UInt64($1.bytes)}
    if bytes>0,let oldest=window.first?.shown_ns,window.count>1,newest>oldest {
      // Bytes of the frames after the first over the time they span.
      let seconds=Double(newest-oldest)/1e9
      snapshot.values["stream.bitrate"]=Double(bytes-UInt64(window[0].bytes))*8/seconds/1e6
      snapshot.values["stream.frame_size"]=Double(bytes)/Double(window.count)/1024
    }
  }

  // MARK: Game processes

  private static let timebase:Double={var info=mach_timebase_info_data_t();mach_timebase_info(&info);return Double(info.numer)/Double(info.denom)}()

  private func sampleProcesses(_ now:UInt64) {
    guard supervisor>0 else{return}
    // With a resident owner the renderer is this process. Do not walk the
    // machine's entire process table or bill unrelated launcher services.
    let family = supervisor == getpid() ? [supervisor] : Self.descendants(of:supervisor)
    var cpu:UInt64=0,memory:UInt64=0,threads=0
    for pid in family {
      var usage=rusage_info_v4()
      let ok=withUnsafeMutablePointer(to:&usage){$0.withMemoryRebound(to:rusage_info_t?.self,capacity:1){
        proc_pid_rusage(pid,RUSAGE_INFO_V4,$0)}}==0
      if ok{cpu+=usage.ri_user_time+usage.ri_system_time;memory+=usage.ri_phys_footprint}
      var task=proc_taskinfo()
      if proc_pidinfo(pid,PROC_PIDTASKINFO,0,&task,Int32(MemoryLayout<proc_taskinfo>.size))>0{threads+=Int(task.pti_threadnum)}
    }
    if let previous=previousCPU,now>previous.time,cpu>=previous.cpu {
      // rusage times are Mach absolute units; 100% is one core.
      processCPU=Double(cpu-previous.cpu)*Self.timebase/Double(now-previous.time)*100
    }
    previousCPU=(now,cpu)
    processMemory=Double(memory)/1_073_741_824
    processThreads=threads>0 ? Double(threads):nil
  }

  private static func descendants(of root:pid_t)->[pid_t] {
    var pids=[pid_t](repeating:0,count:4096)
    let count=Int(proc_listallpids(&pids,Int32(pids.count*MemoryLayout<pid_t>.size)))
    guard count>0 else{return [root]}
    var children=[pid_t:[pid_t]]()
    for pid in pids.prefix(min(count,pids.count)) where pid>0 {
      var info=proc_bsdshortinfo()
      if proc_pidinfo(pid,PROC_PIDT_SHORTBSDINFO,0,&info,Int32(MemoryLayout<proc_bsdshortinfo>.size))>0 {
        children[pid_t(info.pbsi_ppid),default:[]].append(pid)
      }
    }
    var result=[root],queue=[root]
    while let pid=queue.popLast() {
      for child in children[pid] ?? []{result.append(child);queue.append(child)}
    }
    return result
  }
}

/// Retained by the session view, independently of the reader. The WSD
/// receiver serializes accepted frames. The main thread reports drawables.
final class LinuxAppleFrameWriter {
  private let writer: UnsafeMutablePointer<ReadyTelemetryShared>
  private var lastShown: UInt64 = 0
  init?(path: String) {
    guard let writer = ready_telemetry_writer_open(path) else { return nil }
    self.writer = writer
    var info = ReadyTelemetryStreamInfo()
    info.transport = READY_STREAM_APPLE.rawValue
    ready_telemetry_publish_stream_info(writer, &info)
  }
  func accept(_ timestamp: UInt64) { ready_telemetry_record_frame(writer, timestamp) }
  func display(_ timestamp: UInt64) {
    guard timestamp == 0 || timestamp > lastShown else { return }
    if timestamp > 0 { lastShown = timestamp }
    var frame = ReadyTelemetryStreamFrame()
    frame.shown_ns = timestamp
    ready_telemetry_metal_result(writer, &frame)
  }
  deinit { ready_telemetry_writer_close(writer) }
}
