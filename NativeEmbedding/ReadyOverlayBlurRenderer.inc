/* SPDX-License-Identifier: GPL-3.0-only */
/* Shared native/Wine low-resolution GPU backdrop filter. */
@interface RHGOverlayBlurAcknowledgement:NSObject {
@public _Atomic bool sent,armed;
}
@property uint64_t epoch;
@end
@implementation RHGOverlayBlurAcknowledgement @end

static NSLock *rhgOverlayPipelineCacheLock;
static NSMutableDictionary<NSString*,id<MTLRenderPipelineState>> *rhgOverlayPipelines;
static unsigned rhgOverlayPipelineCompilations;
static id<MTLRenderPipelineState> rhgCachedOverlayPipeline(id<MTLDevice> device,MTLPixelFormat format){
    static dispatch_once_t once;dispatch_once(&once,^{rhgOverlayPipelineCacheLock=[NSLock new];rhgOverlayPipelines=[NSMutableDictionary new];});
    NSString *key=[NSString stringWithFormat:@"%llu:%lu",(unsigned long long)device.registryID,(unsigned long)format];
    [rhgOverlayPipelineCacheLock lock];id<MTLRenderPipelineState> cached=rhgOverlayPipelines[key];
    if(cached){[rhgOverlayPipelineCacheLock unlock];return cached;}
        NSString *source=@"#include <metal_stdlib>\nusing namespace metal;\n"
        "struct O{float4 p [[position]];float2 uv;};\n"
        "vertex O rhg_blur_vertex(uint i [[vertex_id]]){float2 p[3]={float2(-1,-1),float2(3,-1),float2(-1,3)};O o;o.p=float4(p[i],0,1);o.uv=float2((p[i].x+1)*.5,1-(p[i].y+1)*.5);return o;}\n"
        "fragment float4 rhg_blur_fragment(O v [[stage_in]],texture2d<float> t [[texture(0)]],constant float &a [[buffer(0)]]){constexpr sampler s(filter::linear,address::clamp_to_edge);float3 c=t.sample(s,v.uv).rgb;return float4(c*.5*a,a);}";
        NSError *error=nil;id<MTLLibrary> library=[device newLibraryWithSource:source options:nil error:&error];
        MTLRenderPipelineDescriptor *descriptor=[MTLRenderPipelineDescriptor new];
        descriptor.label=@"Ready opt-in hosted backdrop blur";descriptor.vertexFunction=[library newFunctionWithName:@"rhg_blur_vertex"];
        descriptor.fragmentFunction=[library newFunctionWithName:@"rhg_blur_fragment"];descriptor.colorAttachments[0].pixelFormat=format;
        descriptor.colorAttachments[0].blendingEnabled=YES;
        descriptor.colorAttachments[0].sourceRGBBlendFactor=MTLBlendFactorOne;descriptor.colorAttachments[0].destinationRGBBlendFactor=MTLBlendFactorOneMinusSourceAlpha;
        descriptor.colorAttachments[0].sourceAlphaBlendFactor=MTLBlendFactorOne;descriptor.colorAttachments[0].destinationAlphaBlendFactor=MTLBlendFactorOneMinusSourceAlpha;
        id<MTLRenderPipelineState> pipeline=library?[device newRenderPipelineStateWithDescriptor:descriptor error:&error]:nil;
    if(pipeline){rhgOverlayPipelines[key]=pipeline;rhgOverlayPipelineCompilations++;}
    [rhgOverlayPipelineCacheLock unlock];return pipeline;
}
@interface RHGOverlayBlurRenderer:NSObject {
@public RHGOverlayTransition transition;
@public RHGOverlayTransition priorTransition;
}
@property(atomic)uint64_t overlayEpoch,minimumCommandEpoch;
@property(atomic)BOOL fadingOut;
@property(atomic,strong)RHGOverlayBlurAcknowledgement *acknowledgement;
@property(nonatomic,strong)id<MTLDevice> device;
@property(nonatomic,strong)MPSImageBilinearScale *scale;
@property(nonatomic,strong)MPSImageGaussianBlur *blur;
@property(nonatomic,strong)id<MTLRenderPipelineState> pipeline;
@property(nonatomic,strong)id<MTLTexture> reduced;
@property(nonatomic,strong)id<MTLTexture> blurred;
@property(nonatomic)MTLSize reducedSize;
@property(nonatomic)MTLPixelFormat format;
@property(nonatomic,strong)NSLock *lock;
-(instancetype)initWithDevice:(id<MTLDevice>)device format:(MTLPixelFormat)format;
-(BOOL)encodeOn:(id<MTLCommandBuffer>)command drawable:(id<CAMetalDrawable>)drawable;
-(void)retargetVisible:(BOOL)visible epoch:(uint64_t)epoch time:(double)time;
-(double)opacityAt:(double)time;
-(void)adoptEpoch:(uint64_t)epoch opening:(BOOL)opening;
-(void)setTimeline:(RHGOverlayTransition)timeline epoch:(uint64_t)epoch;
-(double)transitionEndTime;
@end
@implementation RHGOverlayBlurRenderer
-(instancetype)initWithDevice:(id<MTLDevice>)device format:(MTLPixelFormat)format {
    if((self=[super init])){
        _device=device;_format=format;_lock=[NSLock new];
        _scale=[[MPSImageBilinearScale alloc]initWithDevice:device];
        _blur=[[MPSImageGaussianBlur alloc]initWithDevice:device sigma:8.0];
        _blur.edgeMode=MPSImageEdgeModeClamp;
        _pipeline=rhgCachedOverlayPipeline(device,format);
        if(!_scale||!_blur||!_pipeline)return nil;
    }return self;
}
-(void)retargetVisible:(BOOL)visible epoch:(uint64_t)epoch time:(double)time {
    [_lock lock];RHGOverlayTransitionRetarget(&transition,visible?1:0,time,0.20);
    self.overlayEpoch=epoch;if(!self.minimumCommandEpoch)self.minimumCommandEpoch=epoch;self.fadingOut=!visible;
    if(visible){RHGOverlayBlurAcknowledgement *ack=[RHGOverlayBlurAcknowledgement new];ack.epoch=epoch;self.acknowledgement=ack;}[_lock unlock];
}
-(double)opacityAt:(double)time{[_lock lock];double value=RHGOverlayTransitionTrackValue(transition,priorTransition,time);[_lock unlock];return value;}
-(void)adoptEpoch:(uint64_t)epoch opening:(BOOL)opening{
    [_lock lock];self.overlayEpoch=epoch;if(!self.minimumCommandEpoch)self.minimumCommandEpoch=epoch;self.fadingOut=!opening;
    if(opening){RHGOverlayBlurAcknowledgement *ack=[RHGOverlayBlurAcknowledgement new];ack.epoch=epoch;self.acknowledgement=ack;}[_lock unlock];
}
-(void)setTimeline:(RHGOverlayTransition)timeline epoch:(uint64_t)epoch{
    [_lock lock];if(CACurrentMediaTime()>=transition.began)priorTransition=transition;transition=timeline;self.overlayEpoch=epoch;if(!self.minimumCommandEpoch)self.minimumCommandEpoch=epoch;self.fadingOut=timeline.to==0;
    if(timeline.to>0&&self.acknowledgement.epoch!=epoch){RHGOverlayBlurAcknowledgement *ack=[RHGOverlayBlurAcknowledgement new];ack.epoch=epoch;self.acknowledgement=ack;}[_lock unlock];
}
-(double)transitionEndTime{[_lock lock];double end=transition.began+transition.duration;[_lock unlock];return end;}
-(BOOL)ensureTexturesFor:(id<MTLTexture>)source {
    CGFloat scale=MIN(1.0,MIN(640.0/source.width,640.0/source.height));
    MTLSize size=MTLSizeMake(MAX(1,(NSUInteger)ceil(source.width*scale)),MAX(1,(NSUInteger)ceil(source.height*scale)),1);
    if(_reduced&&_reducedSize.width==size.width&&_reducedSize.height==size.height&&_reduced.pixelFormat==source.pixelFormat)return YES;
    MTLTextureDescriptor *descriptor=[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:source.pixelFormat width:size.width height:size.height mipmapped:NO];
    descriptor.usage=MTLTextureUsageShaderRead|MTLTextureUsageShaderWrite;descriptor.storageMode=MTLStorageModePrivate;
    id<MTLTexture> reduced=[_device newTextureWithDescriptor:descriptor];id<MTLTexture> blurred=[_device newTextureWithDescriptor:descriptor];
    if(!reduced||!blurred)return NO;reduced.label=@"Ready blur reduced source";blurred.label=@"Ready blur result";
    _reduced=reduced;_blurred=blurred;_reducedSize=size;return YES;
}
-(BOOL)encodeOn:(id<MTLCommandBuffer>)command drawable:(id<CAMetalDrawable>)drawable {
    id<MTLTexture> source=drawable.texture;
    if(!source||!(source.usage&MTLTextureUsageShaderRead)||drawable.layer.framebufferOnly)return NO;
    [_lock lock];BOOL success=NO;
    float opacity=(float)RHGOverlayTransitionTrackValue(transition,priorTransition,CACurrentMediaTime());
    if(opacity<=0.00001){[_lock unlock];return YES;}
    if([self ensureTexturesFor:source]){
        MPSScaleTransform transform={.scaleX=(double)_reducedSize.width/source.width,.scaleY=(double)_reducedSize.height/source.height,.translateX=0,.translateY=0};
        _scale.scaleTransform=&transform;
        [_scale encodeToCommandBuffer:command sourceTexture:source destinationTexture:_reduced];
        _scale.scaleTransform=NULL;
        [_blur encodeToCommandBuffer:command sourceTexture:_reduced destinationTexture:_blurred];
        MTLRenderPassDescriptor *pass=[MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture=source;pass.colorAttachments[0].loadAction=MTLLoadActionLoad;
        pass.colorAttachments[0].storeAction=MTLStoreActionStore;
        id<MTLRenderCommandEncoder> encoder=[command renderCommandEncoderWithDescriptor:pass];
        if(encoder){encoder.label=@"Ready overlay-only GPU backdrop blur";[encoder setRenderPipelineState:_pipeline];
            [encoder setFragmentTexture:_blurred atIndex:0];[encoder setFragmentBytes:&opacity length:sizeof(opacity) atIndex:0];[encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [encoder endEncoding];RHGOverlayBlurRenderer *keep=self;id<MTLTexture> keepImage=_blurred;
            [command addCompletedHandler:^(id<MTLCommandBuffer> completed){(void)keep;(void)keepImage;(void)completed;}];success=YES;}
    }
    [_lock unlock];return success;
}
@end

