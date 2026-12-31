// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import CoreGraphics
import Foundation
import Metal
import QuartzCore
import simd

/// Shared by the library's neutral mood and setup's chrome reflections.
/// The external shader receives the same stops in build_color_backdrop.py.
enum ReadyBackdropPalette {
  static let violet = SIMD3<Float>(0.679, 0.552, 1)
  static let shade = SIMD3<Float>(0, 0.099, 0)
  static let orchid = SIMD3<Float>(0.625, 0.252, 0.757)
}

/// One clock for the palette and the logo. The drift has its own clock,
/// and selecting another color never resets it.
struct ThemeTransition {
  static let duration = 0.36
  private var from = SIMD4<Float>.zero
  private var to = SIMD4<Float>.zero
  private var start: CFTimeInterval = -.infinity

  mutating func move(to theme: ReadyTheme, at now: CFTimeInterval, animated: Bool) {
    let rgb = theme.rgb
    let next = SIMD4(Float(theme.hueShift),rgb.x,rgb.y,rgb.z)
    from = animated ? value(at:now) : next
    // Color Bends converts one unit of the hue uniform to 0.75 radians.
    // Unwrap across the seam so nearby colors never take the long way.
    let delta = (next.x-from.x)*0.75
    from.x = next.x - atan2(sin(delta),cos(delta))/0.75
    to = next
    start = animated ? now : -.infinity
  }

  func moving(at now: CFTimeInterval) -> Bool { now-start < Self.duration }

  func value(at now: CFTimeInterval) -> SIMD4<Float> {
    guard moving(at:now) else { return to }
    let fraction = Float(max(0,(now-start)/Self.duration))
    return from + (to-from) * (0.5 - 0.5*cos(.pi*fraction))
  }
}

@MainActor private final class ThemeFrameTarget: NSObject {
  weak var backdrop: CanvasColorBackdrop?
  @objc func step(_ link: CADisplayLink) { backdrop?.themeFrame() }
}

/// The shell gives this view its own small drawable. Avoid redrawing the
/// AppKit chrome or its Metal textures just to advance the background clock.
@MainActor final class CanvasColorBackdrop {
  private let device: MTLDevice
  private let work = DispatchQueue(label: "app.ready.color-background", qos: .userInitiated)
  private var layer: CAMetalLayer?
  private var renderer: CanvasBackdropRenderer?
  private var timer: Timer?
  private var followsDisplay = false

  /// Setup already has a display link. Draw on the same cadence.
  func displayFrame() {
    guard followsDisplay, frozenPhase == nil, !unavailable else { return }
    tick()
  }

  private var building = false
  private var unavailable = false
  private var rendering = false
  private var needsFrozenFrame = false
  private var drawableRequest: CanvasBackdropDrawable?
  private var epoch = UUID()
  private var lastSize = CGSize.zero
  private let frozenPhase: Float?
  private var clock = BackdropClock()
  private var motion = BackdropMotion()
  private var transition = ThemeTransition()
  private weak var host: NSView?
  private var themeLink: CADisplayLink?
  var theme: ReadyTheme? {
    didSet {
      guard theme != oldValue else { return }
      let animate = oldValue != nil && frozenPhase == nil && clock.running && layer?.isHidden == false
      if let theme { transition.move(to:theme,at:CACurrentMediaTime(),animated:animate) }
      if !animate || theme == nil {
        needsFrozenFrame = true
        tick()
      } else if !followsDisplay {
        startThemeFrames()
      }
    }
  }

  private func startThemeFrames() {
    guard themeLink == nil, let host else { return }
    timer?.invalidate()
    timer = nil
    let target = ThemeFrameTarget()
    target.backdrop = self
    let link = host.displayLink(target:target,selector:#selector(ThemeFrameTarget.step(_:)))
    if let hz = host.window?.screen?.maximumFramesPerSecond, hz > 0 {
      let rate = Float(hz)
      link.preferredFrameRateRange = CAFrameRateRange(minimum:rate,maximum:rate,preferred:rate)
    }
    themeLink = link
    link.add(to:.main,forMode:.common)
  }

  fileprivate func themeFrame() {
    guard !rendering else { return }
    let finished = !transition.moving(at:CACurrentMediaTime())
    tick()
    if finished {
      themeLink?.invalidate()
      themeLink = nil
      if !followsDisplay && layer?.isHidden == false { schedule() }
    }
  }

  func logoTint(at time: CFTimeInterval) -> SIMD3<Float> {
    let color = transition.value(at:time)
    return SIMD3(color.y,color.z,color.w)
  }

  /// The selected item's shifts of the preset. A change eases into the new
  /// ones without disturbing the slow drift.
  var mood: [Double] {
    get { motion.target }
    set {
      guard newValue.count == 4, newValue != motion.target else { return }
      motion.move(to: newValue, at: CACurrentMediaTime(), animated: frozenPhase == nil && clock.running)
      if frozenPhase != nil { needsFrozenFrame = true } else if timer != nil { schedule() }
    }
  }

  init(device: MTLDevice, host: NSView? = nil) {
    self.device = device
    self.host = host
    let values = ProcessInfo.processInfo.environment
    if let raw = values["READY_COLOR_BACKDROP_PHASE"], let phase = Float(raw), phase.isFinite {
      frozenPhase = max(0, phase)
    } else {
      frozenPhase = values["READY_COLOR_BACKDROP_MOTION"] == "0" || NSWorkspace.shared.accessibilityDisplayShouldReduceMotion ? 0 : nil
    }
  }

  static func previewImage(device: MTLDevice, size: CGSize, phase: Float, mood: [Double] = [0, 0, 0, 0],
                           resourceDirectory: URL? = Bundle.main.resourceURL?.appendingPathComponent("ReadyExternalDisplay")) -> CGImage? {
    guard size.width > 0, size.height > 0, size.width <= 4096, size.height <= 4096,
          phase.isFinite,
          let renderer = try? CanvasBackdropRenderer(device: device, resourceDirectory: resourceDirectory) else { return nil }
    return renderer.snapshot(device: device, width: Int(size.width), height: Int(size.height), time: max(0, phase),
                             mood: SIMD4(mood.map(Float.init)))
  }

  /// The clock swings within the part of the shader's cycle where bands fill
  /// at least half of the picture. It starts, at rest, on the pastel-violet
  /// composition of the supplied still. Same as drift in the Vulkan shader.
  nonisolated static func drift(_ time: Float) -> Float { 17.75 + 6.64 * cos(0.1507 * time) }

  /// A parent replacement or an occlusion stops animation. When the same
  /// backdrop is visible again its animation goes on from where it was.
  func update(in parent: CALayer?, bounds: CGRect, scale: CGFloat, visible: Bool, followsDisplay: Bool = false) {
    self.followsDisplay = followsDisplay
    if !visible || followsDisplay || parent == nil || bounds.isEmpty {
      themeLink?.invalidate()
      themeLink = nil
    }
    guard visible, let parent, bounds.width > 0, bounds.height > 0 else {
      timer?.invalidate()
      timer = nil
      layer?.isHidden = true
      drawableRequest?.cancel()
      return
    }
    let extent = CGSize(width: bounds.width * max(1, scale), height: bounds.height * max(1, scale))
    let ratio = min(1, 960 / extent.width, 540 / extent.height)
    let size = CGSize(width: max(1, (extent.width * ratio).rounded()),
                      height: max(1, (extent.height * ratio).rounded()))
    let surface: CAMetalLayer
    if let layer {
      surface = layer
    } else {
      surface = CAMetalLayer()
      surface.name = "Ready.colorBackdrop"
      surface.zPosition = 1
      surface.device = device
      surface.pixelFormat = .bgra8Unorm
      surface.colorspace = CGColorSpace(name: CGColorSpace.sRGB)
      surface.isOpaque = true
      surface.framebufferOnly = true
      surface.maximumDrawableCount = 2
      surface.presentsWithTransaction = false
      surface.displaySyncEnabled = true
      layer = surface
    }
    let needsFrame = lastSize != size || surface.superlayer !== parent || surface.isHidden
    CATransaction.begin()
    CATransaction.setDisableActions(true)
    if surface.superlayer !== parent {
      surface.removeFromSuperlayer()
      parent.addSublayer(surface)
    }
    surface.frame = bounds
    if lastSize != size {
      surface.drawableSize = size
      lastSize = size
    }
    surface.isHidden = false
    CATransaction.commit()
    prepare()
    if frozenPhase != nil {
      needsFrozenFrame = needsFrozenFrame || needsFrame
      if needsFrozenFrame { tick() }
    } else if followsDisplay {
      timer?.invalidate()
      timer = nil
      if needsFrame { tick() }
    } else if timer == nil, themeLink == nil, !unavailable {
      if transition.moving(at:CACurrentMediaTime()), host != nil { startThemeFrames() }
      else { schedule() }
      tick()
    }
  }

  /// The slow drift needs few frames, a change of mood needs all of them.
  private func schedule() {
    timer?.invalidate()
    let quick = motion.moving(at: CACurrentMediaTime())
    let timer = Timer(timeInterval: quick ? 1 / 60 : 1 / 24, repeats: true) { [weak self] _ in
      MainActor.assumeIsolated {
        guard let self else { return }
        self.tick()
        if quick, !self.motion.moving(at: CACurrentMediaTime()) { self.schedule() }
      }
    }
    timer.tolerance = quick ? 0 : 0.003
    RunLoop.main.add(timer, forMode: .common)
    self.timer = timer
  }

  deinit {
    themeLink?.invalidate()
    timer?.invalidate()
  }

  func stop() {
    themeLink?.invalidate()
    themeLink = nil
    timer?.invalidate()
    timer = nil
    drawableRequest?.cancel()
    drawableRequest = nil
    epoch = UUID()
    rendering = false
    needsFrozenFrame = false
    lastSize = .zero
    layer?.isHidden = true
    layer?.removeFromSuperlayer()
    layer = nil
  }

  private func prepare() {
    guard renderer == nil, !building, !unavailable else { return }
    building = true
    let device = self.device
    work.async { [weak self] in
      var directory = Bundle.main.resourceURL?.appendingPathComponent("ReadyExternalDisplay")
      #if DEBUG
      if let assets = ProcessInfo.processInfo.environment["READY_SETUP_ASSETS"] {
        directory = URL(fileURLWithPath:assets)
      }
      #endif
      let backend = try? CanvasBackdropRenderer(device: device, resourceDirectory: directory)
      DispatchQueue.main.async { [weak self] in
        guard let self else { return }
        self.renderer = backend
        self.building = false
        self.unavailable = backend == nil
        if backend != nil {
          self.tick()
        } else {
          self.timer?.invalidate()
          self.timer = nil
        }
      }
    }
  }

  func shaderMood(at time: CFTimeInterval) -> SIMD4<Float> {
    guard let theme else { return motion.value(at:time) }
    guard transition.moving(at:time) else { return theme.shaderMood }
    return SIMD4(transition.value(at:time).x,0,0,0)
  }

  private func tick() {
    guard !rendering, let renderer, let layer, !layer.isHidden else { return }
    let now = CACurrentMediaTime()
    let mood = shaderMood(at:now)
    let phase = frozenPhase ?? Float(clock.advance(to: now))
    let epoch = self.epoch
    rendering = true
    needsFrozenFrame = false
    let request = CanvasBackdropDrawable(layer)
    drawableRequest = request
    work.async { [weak self] in
      let done: @Sendable () -> Void = { [weak self] in
        DispatchQueue.main.async { [weak self] in
          guard let self, self.epoch == epoch else { return }
          self.drawableRequest = nil
          self.rendering = false
          if self.needsFrozenFrame { self.tick() }
        }
      }
      // AppKit sets visibility and releases the surface on the main queue.
      // The drawable and command buffer remain owned until completion.
      renderer.draw(request, time: phase, mood: mood, done: done)
    }
  }
}

/// How far the slow drift has come. The picture goes on from where it was:
/// after a busy main thread the time that was lost would be seen as a jump
/// of the whole background. Same as in ReadyLibraryClientScene.cpp.
struct BackdropClock {
  static let longestStep = 0.06
  private var phase = 0.0
  private var last: CFTimeInterval?
  var running: Bool { last != nil }

  mutating func advance(to now: CFTimeInterval) -> Double {
    if let last { phase += min(Self.longestStep, max(0, now - last)) }
    last = now
    return phase
  }
}

/// Eased position between two moods. Only colors and the bands' width and
/// softness take part: the composition keeps its place.
struct BackdropMotion {
  static let duration = 1.1
  private(set) var target = [0.0, 0, 0, 0]
  private var source = SIMD4<Float>()
  private var began: CFTimeInterval = 0

  mutating func move(to next: [Double], at now: CFTimeInterval, animated: Bool) {
    source = animated ? value(at: now) : SIMD4(next.map(Float.init))
    target = next
    began = animated ? now : -Self.duration
  }
  func moving(at now: CFTimeInterval) -> Bool { now - began < Self.duration }
  func value(at now: CFTimeInterval) -> SIMD4<Float> {
    let t = min(1, max(0, (now - began) / Self.duration)), eased = 1 - pow(1 - t, 3)
    let end = SIMD4(target.map(Float.init))
    return source + (end - source) * Float(eased)
  }
}

/// nextDrawable can run off the main queue. Keep window and layer mutations
/// on the main queue, and propagate cancellation separately.
final class CanvasBackdropDrawable: @unchecked Sendable {
  private let layer: CAMetalLayer
  private let lock = NSLock()
  private var active = true

  init(_ layer: CAMetalLayer) { self.layer = layer }

  func cancel() {
    lock.lock()
    active = false
    lock.unlock()
  }

  private var valid: Bool {
    lock.lock()
    defer { lock.unlock() }
    return active
  }

  func nextDrawable() -> CAMetalDrawable? {
    guard valid, let drawable = layer.nextDrawable(), valid else { return nil }
    return drawable
  }
}

private final class CanvasBackdropRenderer: @unchecked Sendable {
  private let queue: MTLCommandQueue
  private let pipeline: MTLRenderPipelineState
  private let custom: Bool

  init(device: MTLDevice, resourceDirectory: URL? = Bundle.main.resourceURL?.appendingPathComponent("ReadyExternalDisplay")) throws {
    guard let queue = device.makeCommandQueue() else { throw Failure.unavailable }
    self.queue = queue
    let sourceURL = resourceDirectory?.appendingPathComponent("ColorBends.metal")
    if let sourceURL, let code = try? String(contentsOf: sourceURL, encoding: .utf8),
       let pipeline = try? Self.make(device, source: code, custom: true) {
      self.pipeline = pipeline
      custom = true
    } else {
      pipeline = try Self.make(device, source: Self.fallback, custom: false)
      custom = false
    }
  }

  private static func make(_ device: MTLDevice, source: String, custom: Bool) throws -> MTLRenderPipelineState {
    let options = MTLCompileOptions()
    let library = try device.makeLibrary(source: source, options: options)
    let descriptor = MTLRenderPipelineDescriptor()
    descriptor.label = "Ready background"
    descriptor.vertexFunction = library.makeFunction(name: custom ? "colorBendsVertex" : "readyBackdropVertex")
    descriptor.fragmentFunction = library.makeFunction(name: custom ? "colorBendsFragment" : "readyBackdropFragment")
    guard descriptor.vertexFunction != nil, descriptor.fragmentFunction != nil else { throw Failure.unavailable }
    let target = descriptor.colorAttachments[0]!
    target.pixelFormat = .bgra8Unorm
    if custom {
      target.isBlendingEnabled = true
      target.sourceRGBBlendFactor = .one
      target.destinationRGBBlendFactor = .oneMinusSourceAlpha
      target.sourceAlphaBlendFactor = .one
      target.destinationAlphaBlendFactor = .oneMinusSourceAlpha
    }
    return try device.makeRenderPipelineState(descriptor: descriptor)
  }

  func draw(_ request: CanvasBackdropDrawable, time: Float, mood: SIMD4<Float>, done: @escaping @Sendable () -> Void) {
    autoreleasepool {
      guard let drawable = request.nextDrawable(), let command = queue.makeCommandBuffer() else {
        done()
        return
      }
      guard encode(command, texture: drawable.texture, time: time, mood: mood) else { done(); return }
      command.present(drawable)
      command.addCompletedHandler { _ in done() }
      command.commit()
    }
  }

  private func encode(_ command: MTLCommandBuffer, texture: MTLTexture, time: Float, mood: SIMD4<Float>) -> Bool {
    let pass = MTLRenderPassDescriptor()
    let target = pass.colorAttachments[0]!
    target.texture = texture
    target.loadAction = custom ? .clear : .dontCare
    target.clearColor = MTLClearColor(red: 11 / 255, green: 11 / 255, blue: 12 / 255, alpha: 1)
    target.storeAction = .store
    guard let encoder = command.makeRenderCommandEncoder(descriptor: pass) else { return false }
    encoder.setRenderPipelineState(pipeline)
    let width = Float(texture.width), height = Float(texture.height)
    if custom {
      let uniforms = Self.customUniforms(width: width, height: height, time: time, mood: mood)
      uniforms.withUnsafeBytes { bytes in
        if let address = bytes.baseAddress { encoder.setFragmentBytes(address, length: bytes.count, index: 0) }
      }
    } else {
      var uniforms = SIMD4<Float>(width, height, time, 0)
      encoder.setFragmentBytes(&uniforms, length: MemoryLayout<SIMD4<Float>>.size, index: 0)
      var mood = mood
      encoder.setFragmentBytes(&mood, length: MemoryLayout<SIMD4<Float>>.size, index: 1)
    }
    encoder.drawPrimitives(type: .triangle, vertexStart: 0, vertexCount: 3)
    encoder.endEncoding()
    return true
  }

  func snapshot(device: MTLDevice, width: Int, height: Int, time: Float, mood: SIMD4<Float>) -> CGImage? {
    guard width > 0, height > 0 else { return nil }
    let spec = MTLTextureDescriptor.texture2DDescriptor(pixelFormat: .bgra8Unorm, width: width,
                                                        height: height, mipmapped: false)
    spec.usage = .renderTarget
    spec.storageMode = .shared
    guard let texture = device.makeTexture(descriptor: spec), let command = queue.makeCommandBuffer(),
          encode(command, texture: texture, time: time, mood: mood) else { return nil }
    command.commit()
    command.waitUntilCompleted()
    guard command.status == .completed else { return nil }
    var output = Data(count: width * height * 4)
    output.withUnsafeMutableBytes { bytes in
      if let address = bytes.baseAddress {
        texture.getBytes(address, bytesPerRow: width * 4, from: MTLRegionMake2D(0, 0, width, height), mipmapLevel: 0)
      }
    }
    guard let source = CGDataProvider(data: output as CFData), let space = CGColorSpace(name: CGColorSpace.sRGB) else { return nil }
    let info = CGBitmapInfo.byteOrder32Little.rawValue | CGImageAlphaInfo.premultipliedFirst.rawValue
    return CGImage(width: width, height: height, bitsPerComponent: 8, bitsPerPixel: 32, bytesPerRow: width * 4,
                   space: space, bitmapInfo: CGBitmapInfo(rawValue: info), provider: source, decode: nil,
                   shouldInterpolate: true, intent: .defaultIntent)
  }

  /// Binary layout of the supported external shader, with its fixed desktop
  /// preview preset. A deterministic phase can be supplied for parity tests.
  private static func customUniforms(width: Float, height: Float, time: Float, mood: SIMD4<Float>) -> [UInt32] {
    // Keep the preset in sync with build_color_backdrop.py. Turned by a
    // quarter from the supplied still. Noise stays below one 8-bit step: no
    // visible grain, but smooth dark gradients.
    // The shader adds a constant to its coordinates before it multiplies
    // them by the frequency. Another frequency or scale therefore moves the
    // whole picture, often to an empty, black part: both stay fixed.
    let angle: Float = 0.648 + .pi / 2
    let values: [Float] = [
      width, height, 0, 0, cos(angle), sin(angle),
      CanvasColorBackdrop.drift(time), 0.2, 1.014, 0.836, 1.07 + 0.05 * mood.w,
      0.856, 0.5, 0.004, 3, 5.0 + 0.4 * mood.y,
    ]
    var words = values.map(\.bitPattern)
    words += [1, 3, 0, 0]
    let turn = 0.75 * mood.x
    for (color, angle) in [(ReadyBackdropPalette.violet, turn), (ReadyBackdropPalette.shade, turn),
                           (ReadyBackdropPalette.orchid, turn + 0.5 * mood.z)] {
      let turned = hue(color, angle)
      words += [turned.x, turned.y, turned.z, 0].map(\.bitPattern)
    }
    words += Array(repeating: 0, count: 20)
    return words
  }

  /// Rotate around the gray axis. Same formula as moodHue in both shaders.
  private static func hue(_ color: SIMD3<Float>, _ angle: Float) -> SIMD3<Float> {
    let axis = SIMD3<Float>(repeating: 0.57735027)
    let cross = SIMD3(axis.y * color.z - axis.z * color.y, axis.z * color.x - axis.x * color.z, axis.x * color.y - axis.y * color.x)
    let turned = color * cos(angle) + cross * sin(angle) + axis * (axis * color).sum() * (1 - cos(angle))
    return simd_clamp(turned, SIMD3(repeating: 0), SIMD3(repeating: 1))
  }

  private enum Failure: Error { case unavailable }

  // This fallback is mirrored in ready-color-backdrop.frag. The default
  // passes screen coordinates rather than reading a CPU image.
  private static let fallback = #"""
#include <metal_stdlib>
using namespace metal;

struct BackdropVertex { float4 position [[position]]; };

vertex BackdropVertex readyBackdropVertex(uint id [[vertex_id]]) {
    float2 corner = float2((id << 1) & 2u, id & 2u);
    return { float4(corner * 2.0 - 1.0, 0.0, 1.0) };
}
float glow(float distance, float width)
{
    float radius = distance / width;
    return exp(-radius * radius);
}

float3 ribbon(float distance, float width)
{
    return glow(distance, width * 0.64f) * float3(1.18f, 1.10f, 1.20f)
         + glow(distance + width * 0.44f, width * 0.67f) * float3(0.56f, 0.09f, 0.66f)
         + glow(distance - width * 0.88f, width * 0.96f) * float3(0.025f, 0.22f, 0.59f)
         + glow(distance - width * 0.92f, width * 2.35f) * float3(0.12f, 0.025f, 0.27f);
}

float3 backdrop(float2 uv, float phase)
{
    float sway = sin(phase * 0.18f);
    float breathe = sin(phase * 0.26f);
    float2 p = uv + float2(0.022f * sway, 0.027f * breathe);
    float2 q = p + float2(0.058f, -0.642f);
    float2 arc = float2(0.953f * q.x + 0.304f * q.y, -0.304f * q.x + 0.953f * q.y);
    float distance = length(arc / float2(0.235f, 0.375f)) - 1.0f;
    float3 left = ribbon(distance, 0.279f) * (0.63f + 0.43f * glow(p.y - 0.63f, 0.44f));

    float topDistance = p.x - (0.57f + (0.2f - p.y) * 0.51f + 0.8f * (p.y - 0.15f) * (p.y - 0.15f));
    float3 top = ribbon(topDistance, 0.04f) * (1.13f * glow(p.y + 0.005f, 0.192f));
    float lowDistance = p.x - (0.512f + (0.83f - p.y) * 0.59f + 0.47f * (p.y - 0.95f) * (p.y - 0.95f));
    float3 low = ribbon(lowDistance, 0.049f) * (0.99f * glow(p.y - 1.11f, 0.36f));

    float slopeDistance = p.y - (0.425f - 0.67f * (p.x - 0.72f) + 0.045f * sin(p.x * 5.0f));
    float3 crest = glow(slopeDistance - 0.015f, 0.028f) * glow(p.x - 1.0f, 0.38f) * float3(0.073f, 0.207f, 0.375f)
               + glow(slopeDistance + 0.016f, 0.02f) * glow(p.x - 0.87f, 0.26f) * float3(0.178f, 0.026f, 0.106f);
    float3 wash = glow(p.y - 0.05f, 0.37f) * glow(p.x - 0.05f, 0.3f) * float3(0.085f, 0.025f, 0.19f)
              + glow(p.x - 0.625f, 0.203f) * glow(p.y - 0.936f, 0.32f) * float3(0.24f, 0.099f, 0.46f);
    return float3(0.012f, 0.007f, 0.024f) + left + top + low + crest + wash;
}

float3 moodHue(float3 color, float angle)
{
    const float3 axis = float3(0.57735027f);
    return color * cos(angle) + cross(axis, color) * sin(angle) + axis * dot(axis, color) * (1.0f - cos(angle));
}

fragment float4 readyBackdropFragment(BackdropVertex in [[stage_in]], constant float4& u [[buffer(0)]],
                                      constant float4& mood [[buffer(1)]]) {
    const float2 place = in.position.xy / u.xy;
    const float2 uv = float2(place.y, 1.0f - place.x); // a quarter turn
    const float2 pixel = floor(in.position.xy);
    const float dither = fract(dot(pixel, float2(0.75487766f, 0.56984029f))) - 0.5f;
    const float3 color = saturate(moodHue(backdrop(uv, u.z), 0.75f * mood.x) * (1.0f + 0.12f * mood.y) + dither / 255.0f);
    return float4(color, 1.0f);
}
"""#
}
