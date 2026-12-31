// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import CoreText
import MetalKit
import QuartzCore

/// The Gold preset uses the same precomputed Geist depth map for all
/// colors. A color change only updates the fragment's tint uniform.
final class ReadyMetallicType: @unchecked Sendable {
  static let scale = 0.7
  static let mouseTilt = 0.5

  private static let vertex = """
  #include <metal_stdlib>
  using namespace metal;
  struct Letter { float4 position [[position]]; float2 uv [[user(locn0)]]; };
  vertex Letter readyGlyph(uint i [[vertex_id]]) {
    float2 uv = float2((i << 1) & 2u, i & 2u);
    return { float4(uv.x*2-1, 1-uv.y*2, 0, 1), uv };
  }
  """

  static var directory: URL? {
    #if DEBUG
    if let path = ProcessInfo.processInfo.environment["READY_SETUP_PAINT"] {
      return URL(fileURLWithPath:path)
    }
    #endif
    return Bundle.main.resourceURL?.appendingPathComponent("SetupPaint")
  }

  private let pipeline: MTLRenderPipelineState
  private let queue: MTLCommandQueue
  private let mask: MTLTexture
  private let sampler: MTLSamplerState
  // Only the offscreen snapshot path uses CPU memory. Display frames
  // have a bounded asynchronous queue and go straight to Core Animation.
  private let work = DispatchQueue(label:"app.ready.setup.gold",qos:.userInteractive)
  private let capacity = DispatchSemaphore(value:2)
  @MainActor private var target: MTLTexture?
  @MainActor private var raster: CanvasRaster?

  init?(device: MTLDevice) {
    guard let directory = Self.directory, let queue = device.makeCommandQueue(),
          let source = try? String(contentsOf:directory.appendingPathComponent("Gold.metal"),encoding:.utf8),
          let library = try? device.makeLibrary(source:Self.vertex + "\n" + source,options:nil),
          let mask = try? MTKTextureLoader(device:device).newTexture(URL:directory.appendingPathComponent("ready.png"),
            options:[.SRGB:false,.generateMipmaps:true,.origin:MTKTextureLoader.Origin.topLeft.rawValue])
    else { return nil }
    let descriptor = MTLRenderPipelineDescriptor()
    descriptor.vertexFunction = library.makeFunction(name:"readyGlyph")
    descriptor.fragmentFunction = library.makeFunction(name:"main0")
    descriptor.colorAttachments[0].pixelFormat = .bgra8Unorm
    let sampling = MTLSamplerDescriptor()
    sampling.minFilter = .linear
    sampling.magFilter = .linear
    sampling.mipFilter = .linear
    guard let sampler = device.makeSamplerState(descriptor:sampling),
          let pipeline = try? device.makeRenderPipelineState(descriptor:descriptor) else { return nil }
    self.pipeline = pipeline
    self.sampler = sampler
    self.queue = queue
    self.mask = mask
  }

  var aspect: CGFloat { CGFloat(mask.width)/CGFloat(mask.height) }

  private func parameters(width:CGFloat, density:CGFloat, time:Double, reveal:Double,
                          tilt:CGPoint, rgb:SIMD3<Float>) -> [Float] {
    return [rgb.x,rgb.y,rgb.z,1,Float(width*density),Float(width*0.5*density),
            Float(time),Float(reveal),Float(tilt.x*Self.mouseTilt),Float(tilt.y*Self.mouseTilt),0,0]
  }

  @MainActor func present(on layer:CAMetalLayer, width:CGFloat, density:CGFloat, time:Double,
                          reveal:Double, tilt:CGPoint, tint:SIMD3<Float>) {
    guard capacity.wait(timeout:.now()) == .success else { return }
    let values = parameters(width:width,density:density,time:time,reveal:reveal,tilt:tilt,rgb:tint)
    let request = CanvasBackdropDrawable(layer)
    work.async { [self] in
      autoreleasepool {
        guard let drawable = request.nextDrawable(), let command = encode(drawable.texture,values) else {
          capacity.signal()
          return
        }
        command.present(drawable)
        command.addCompletedHandler { [capacity] _ in capacity.signal() }
        command.commit()
      }
    }
  }

  /// Deterministic offscreen previews only.
  @MainActor func image(width: CGFloat, density: CGFloat, time: Double, reveal: Double, tilt: CGPoint,
             color: ReadyTheme) -> CGImage? {
    let w = Int((width*Self.scale*density).rounded())
    let h = Int((Double(w)*Double(mask.height)/Double(mask.width)).rounded())
    if target?.width != w || target?.height != h {
      guard w > 0, h > 0 else { return nil }
      let desc = MTLTextureDescriptor.texture2DDescriptor(pixelFormat:.bgra8Unorm,width:w,height:h,mipmapped:false)
      desc.usage = .renderTarget
      desc.storageMode = .shared
      target = queue.device.makeTexture(descriptor:desc)
      raster = CanvasRaster(width:w,height:h)
    }
    let values = parameters(width:width,density:density,time:time,reveal:reveal,tilt:tilt,rgb:color.rgb)
    guard let target, let raster, let command = encode(target,values) else { return nil }
    command.commit()
    command.waitUntilCompleted()
    guard command.status == .completed else { return nil }
    target.getBytes(raster.data,bytesPerRow:raster.bytesPerRow,from:MTLRegionMake2D(0,0,w,h),mipmapLevel:0)
    return raster.context.makeImage()
  }

  private func encode(_ target:MTLTexture, _ values:[Float]) -> MTLCommandBuffer? {
    guard let command = queue.makeCommandBuffer() else { return nil }
    let pass = MTLRenderPassDescriptor()
    pass.colorAttachments[0].texture = target
    pass.colorAttachments[0].loadAction = .dontCare
    pass.colorAttachments[0].storeAction = .store
    guard let encoder = command.makeRenderCommandEncoder(descriptor:pass) else { return nil }
    encoder.setRenderPipelineState(pipeline)
    values.withUnsafeBytes { encoder.setFragmentBytes($0.baseAddress!,length:$0.count,index:0) }
    encoder.setFragmentTexture(mask,index:0)
    encoder.setFragmentSamplerState(sampler,index:0)
    encoder.drawPrimitives(type:.triangle,vertexStart:0,vertexCount:3)
    encoder.endEncoding()
    return command
  }

  @MainActor static func drawFallback(center: CGPoint, width: CGFloat, color: ReadyTheme) {
    let size = width*0.225
    let url = Bundle.main.url(forResource:"Geist-ExtraBold",withExtension:"ttf",subdirectory:"Fonts")
    let face = url.flatMap { CGDataProvider(url:$0 as CFURL) }.flatMap { CGFont($0) }
    let font = face.map { CTFontCreateWithGraphicsFont($0,size,nil,nil) } ?? (NSFont.systemFont(ofSize:size,weight:.heavy) as CTFont)
    let label = NSAttributedString(string:"ready",attributes:[.font:font,.foregroundColor:color.swatch])
    label.draw(at:CGPoint(x:center.x-label.size().width/2,y:center.y-label.size().height/2))
  }
}
