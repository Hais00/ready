// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import Metal
@preconcurrency import ScreenCaptureKit
import XCTest
@testable import ReadyLauncher

/// Opt-in measurement of the composed pixels of a synthetic setup window only.
/// Retain three fingerprints per frame, never the pictures.
@available(macOS 14.4, *)
private final class SetupOutput: NSObject, SCStreamOutput, @unchecked Sendable {
  struct Sample {
    let time: Double
    let background, mark, title: UInt64
  }
  let queue = DispatchQueue(label:"ready.test.setup.output",qos:.userInitiated)
  private var frames = [Sample]()
  func samples() -> [Sample] { queue.sync { frames } }

  func stream(_ stream: SCStream, didOutputSampleBuffer sample: CMSampleBuffer, of type: SCStreamOutputType) {
    guard type == .screen, sample.isValid, let image = sample.imageBuffer,
          CVPixelBufferGetWidth(image) == 1240, CVPixelBufferGetHeight(image) == 760,
          CVPixelBufferLockBaseAddress(image,.readOnly) == kCVReturnSuccess else { return }
    defer { CVPixelBufferUnlockBaseAddress(image,.readOnly) }
    guard let base = CVPixelBufferGetBaseAddress(image) else { return }
    let pixels = base.assumingMemoryBound(to:UInt32.self)
    let pitch = CVPixelBufferGetBytesPerRow(image)/4
    var back: UInt64 = 0, mark: UInt64 = 0, title: UInt64 = 0
    for y in stride(from:0,to:760,by:6) {
      for x in stride(from:0,to:1240,by:8) where x < 100 || x > 1140 || y < 72 {
        back = back &* 31 &+ UInt64(pixels[y*pitch+x])
      }
    }
    for y in stride(from:240,to:420,by:4) {
      for x in stride(from:320,to:920,by:4) {
        let p = pixels[y*pitch+x]
        if p & 255 > 155 { mark = mark &* 31 &+ UInt64(p) &+ UInt64(x) }
      }
    }
    // Only the moving white text passes this cutoff, never the dimmed backdrop.
    for y in stride(from:95,to:215,by:3) {
      for x in stride(from:100,to:1140,by:3) {
        let p = pixels[y*pitch+x]
        if p & 255 > 145 && (p >> 8) & 255 > 145 && (p >> 16) & 255 > 145 {
          title = title &* 31 &+ UInt64(y*pitch+x)
        }
      }
    }
    frames.append(.init(time:sample.presentationTimeStamp.seconds,background:back,mark:mark,title:title))
  }
}

@MainActor final class SetupOutputTests: XCTestCase {
  /// Only sample the unoccupied edges of our own synthetic window.
  func testSettingsAndAccountPixelsMatchAtFixedPhase() async throws {
    let env = ProcessInfo.processInfo.environment
    guard #available(macOS 14.4,*), env["READY_MEASURE_OUTPUT"] == "1",
          env["READY_COLOR_BACKDROP_PHASE"] != nil, env["READY_SETUP_ASSETS"] != nil else {
      throw XCTSkip("Opt-in comparison of a frozen backdrop")
    }
    _ = NSApplication.shared
    let device = try XCTUnwrap(MTLCreateSystemDefaultDevice())
    let frame = CGRect(x:0,y:0,width:1240,height:760)
    let canvas = MetalCanvas(frame:frame,device:device,artworkCache:ArtworkCache(directory:nil,networkEnabled:false))
    let window = ReadyWindow(contentRect:frame,styleMask:.borderless,backing:.buffered,defer:false)
    window.isReleasedWhenClosed = false
    window.ignoresMouseEvents = true
    window.hasShadow = false
    window.contentView = canvas
    window.center()
    window.orderFrontRegardless()
    defer { canvas.releaseGraphics(); window.contentView = nil; window.close() }
    canvas.theme = .blue
    canvas.section = .settings
    canvas.refresh()
    canvas.renderDisplayTick()
    try await Task.sleep(for:.milliseconds(850))
    let own = try await SCShareableContent.currentProcess
    let target = try XCTUnwrap(own.windows.first { $0.windowID == CGWindowID(window.windowNumber) })
    let filter = SCContentFilter(desktopIndependentWindow:target)
    let config = SCStreamConfiguration()
    config.width = 1240
    config.height = 760
    config.ignoreShadowsSingleWindow = true
    config.showsCursor = false
    config.includeChildWindows = false
    config.pixelFormat = kCVPixelFormatType_32BGRA
    func edges() async throws -> [UInt8] {
      let image = try await SCScreenshotManager.captureImage(contentFilter:filter,configuration:config)
      let bytes = try XCTUnwrap(image.dataProvider?.data) as Data
      XCTAssertEqual(image.bitsPerPixel,32)
      var out = [UInt8]()
      for y in stride(from:140,to:700,by:4) {
        for x in [20,32,49,60,1175,1190,1200,1218] {
          let start = y*image.bytesPerRow + x*4
          out += bytes[start..<(start+3)]
        }
      }
      return out
    }
    let before = try await edges()
    let account = ReadySetupView(canvas:canvas,initial:.init(step:.signIn))
    canvas.addSubview(account)
    account.begin()
    try await Task.sleep(for:.milliseconds(600))
    let during = try await edges()
    account.stop()
    try await Task.sleep(for:.milliseconds(450))
    let after = try await edges()
    canvas.section = .library
    canvas.refresh()
    canvas.renderDisplayTick()
    try await Task.sleep(for:.milliseconds(650))
    let library = try await edges()
    for sample in [before,after,library] {
      let delta = zip(sample,during).map { abs(Int($0)-Int($1)) }
      let maxDelta = try XCTUnwrap(delta.max())
      print("READY_SHADER samples=\(delta.count) maxDelta=\(maxDelta)")
      XCTAssertLessThanOrEqual(maxDelta,2)
      XCTAssertGreaterThan(Set(sample).count,32)
    }
  }

  func testSettingsThemeChangesKeepDrawingAtDisplayCadence() async throws {
    let env = ProcessInfo.processInfo.environment
    guard #available(macOS 14.4,*), env["READY_MEASURE_OUTPUT"] == "1",
          env["READY_COLOR_BACKDROP_PHASE"] == nil, env["READY_SETUP_ASSETS"] != nil,
          !NSWorkspace.shared.accessibilityDisplayShouldReduceMotion else { throw XCTSkip("Opt-in display test") }
    _ = NSApplication.shared
    let frame = CGRect(x:0,y:0,width:1240,height:760)
    let device = try XCTUnwrap(MTLCreateSystemDefaultDevice())
    let canvas = MetalCanvas(frame:frame,device:device,artworkCache:ArtworkCache(directory:nil,networkEnabled:false))
    let window = ReadyWindow(contentRect:frame,styleMask:.borderless,backing:.buffered,defer:false)
    window.isReleasedWhenClosed = false
    window.ignoresMouseEvents = true
    window.hasShadow = false
    window.contentView = canvas
    window.center()
    window.orderFrontRegardless()
    defer { canvas.releaseGraphics(); window.contentView = nil; window.close() }
    canvas.theme = .blue
    canvas.section = .settings
    canvas.refresh()
    canvas.renderDisplayTick()
    try await Task.sleep(for:.milliseconds(800))
    let own = try await SCShareableContent.currentProcess
    let target = try XCTUnwrap(own.windows.first { $0.windowID == CGWindowID(window.windowNumber) })
    let config = SCStreamConfiguration()
    config.width = 1240
    config.height = 760
    config.ignoreShadowsSingleWindow = true
    config.showsCursor = false
    config.capturesAudio = false
    config.includeChildWindows = false
    config.pixelFormat = kCVPixelFormatType_32BGRA
    config.minimumFrameInterval = .zero
    let stream = SCStream(filter:SCContentFilter(desktopIndependentWindow:target),configuration:config,delegate:nil)
    let output = SetupOutput()
    try stream.addStreamOutput(output,type:.screen,sampleHandlerQueue:output.queue)
    try await stream.startCapture()
    try await Task.sleep(for:.milliseconds(350))
    let start = CACurrentMediaTime()
    for color in [ReadyTheme.mint,.orange,.sky,.blue,.rose,.gold,.violet,.mint] {
      canvas.theme = color
      try await Task.sleep(for:.milliseconds(145))
    }
    try await Task.sleep(for:.milliseconds(180))
    let end = CACurrentMediaTime()
    try await Task.sleep(for:.milliseconds(150))
    try await stream.stopCapture()
    let samples = output.samples().filter { $0.time >= start && $0.time < end }
    let frames = Set(samples.map(\.background)).count
    let hz = try XCTUnwrap(window.screen).maximumFramesPerSecond
    let fps = Double(frames)/(end-start)
    print("READY_THEME panel=\(hz) distinct=\(frames) seconds=\(end-start) fps=\(fps)")
    XCTAssertGreaterThan(fps,Double(min(60,hz))*0.75)
    XCTAssertEqual(canvas.colorBackdrop.shaderMood(at:CACurrentMediaTime()),ReadyTheme.mint.shaderMood)
  }

  func testComposedSetup() async throws {
    let env = ProcessInfo.processInfo.environment
    guard #available(macOS 14.4,*), env["READY_MEASURE_OUTPUT"] == "1",
          env["READY_SETUP_ASSETS"] != nil, env["READY_SETUP_PAINT"] != nil,
          !NSWorkspace.shared.accessibilityDisplayShouldReduceMotion else { throw XCTSkip("Opt-in display test") }
    _ = NSApplication.shared
    let device = try XCTUnwrap(MTLCreateSystemDefaultDevice())
    let frame = CGRect(x:0,y:0,width:1240,height:760)
    let canvas = MetalCanvas(frame:frame,device:device,artworkCache:ArtworkCache(directory:nil,networkEnabled:false))
    canvas.setupActive = true
    let window = ReadyWindow(contentRect:frame,styleMask:.borderless,backing:.buffered,defer:false)
    window.isReleasedWhenClosed = false
    window.ignoresMouseEvents = true
    window.hasShadow = false
    window.contentView = canvas
    window.center()
    let welcome = ReadySetupScreen(step:.welcome,exit:true)
    let view = ReadySetupView(canvas:canvas,initial:welcome)
    canvas.addSubview(view)
    window.orderFrontRegardless()
    view.begin()
    defer { view.stop(); canvas.releaseGraphics(); window.contentView = nil; window.close() }
    try await Task.sleep(for:.milliseconds(500))
    let own = try await SCShareableContent.currentProcess
    let target = try XCTUnwrap(own.windows.first { $0.windowID == CGWindowID(window.windowNumber) })
    let config = SCStreamConfiguration()
    config.width = 1240
    config.height = 760
    config.ignoreShadowsSingleWindow = true
    config.showsCursor = false
    config.capturesAudio = false
    config.includeChildWindows = false
    config.pixelFormat = kCVPixelFormatType_32BGRA
    config.minimumFrameInterval = .zero
    config.queueDepth = 5
    let stream = SCStream(filter:SCContentFilter(desktopIndependentWindow:target),configuration:config,delegate:nil)
    let output = SetupOutput()
    try stream.addStreamOutput(output,type:.screen,sampleHandlerQueue:output.queue)
    try await stream.startCapture()
    try await Task.sleep(for:.milliseconds(800))
    let start = CACurrentMediaTime()
    try await Task.sleep(for:.seconds(2))
    let stop = CACurrentMediaTime()
    let helper = ReadySetupScreen(step:.helper,title:"Servizio di sistema",note:"Helper attivo",rows:[
      .init(title:"Helper di Ready",symbol:"gearshape.2",value:"Attivo",action:.retry,done:true,enabled:false)])
    let permissions = ReadySetupScreen(step:.permissions,title:"Permessi di macOS",note:"Autorizza tutti i permessi",
      rows:ReadyPermission.startup.map { .init(title:$0.title,symbol:$0.setupSymbol,value:"Autorizzato",action:.permission($0),done:true,enabled:false) })
    view.show(helper)
    try await Task.sleep(for:.milliseconds(500))
    var slides = [Double]()
    for i in 0..<8 {
      slides.append(CACurrentMediaTime())
      view.show(i.isMultiple(of:2) ? permissions : helper,backwards:!i.isMultiple(of:2))
      try await Task.sleep(for:.milliseconds(490))
    }
    try await stream.stopCapture()
    let samples = output.samples()
    let idle = samples.filter { $0.time >= start && $0.time < stop }
    let hz = try XCTUnwrap(window.screen).maximumFramesPerSecond
    let back = Set(idle.map(\.background)).count
    let gold = Set(idle.map(\.mark)).count
    let counts = slides.map { t in
      Set(samples.filter { $0.time >= t && $0.time < t+ReadySetupView.slideDuration }.map(\.title)).count
    }
    print("SETUP_OUTPUT hz=\(hz) idle=\(idle.count) seconds=\(stop-start) backdrop=\(back) gold=\(gold) titleChanges=\(counts) total=\(samples.count)")
    // Allow headroom for capture overhead and for the nearly still tail.
    // The test must distinguish a 30 Hz regression on a 60 Hz display.
    let reference = Double(min(60,hz))
    let titles = Double(counts.reduce(0,+)) / (Double(counts.count)*ReadySetupView.slideDuration)
    XCTAssertGreaterThan(Double(back)/(stop-start),reference*0.75)
    XCTAssertGreaterThan(Double(gold)/(stop-start),reference*0.75)
    XCTAssertGreaterThan(titles,reference*0.75)
    XCTAssertTrue(counts.allSatisfy { $0 > 2 })
  }
}
