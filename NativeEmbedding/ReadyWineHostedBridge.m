// SPDX-License-Identifier: GPL-3.0-only
// Wine-owned windows/layers remain intact. Loaded explicitly by the gated Wine
// driver: no DYLD constructor, native NSWindow substitution, frame copy or
// permanent frame interception. Uses Ready's authenticated remote-layer V6.
#import <Cocoa/Cocoa.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#import <IOSurface/IOSurface.h>
#import <objc/runtime.h>
#import <servers/bootstrap.h>
#import <pthread.h>
#import <stdatomic.h>
#import <math.h>
#import <unistd.h>
#import <time.h>
#import "ReadyHostedGameProtocol.h"
#import "ReadyMetrics.h"
#import "ReadyTelemetry.h"
#include "ReadyMetrics.inc"
#import "../Recipes/WineHosting/ready_wine_hosted.h"

static struct rwh_driver_callbacks callbacks;
static void *driverUser;
static mach_port_t peer,receivePort;
static uint8_t capability[RHG_NONCE_BYTES];
static pthread_mutex_t rpcLock=PTHREAD_MUTEX_INITIALIZER;
static uint64_t requestSequence;
static uint64_t inputSequence;
static double appliedWidth,appliedHeight,appliedScale;
static _Atomic bool initialized,stopped,firstSent;
static RHGReply metadata;
static uint64_t selectedHWND,primaryHWND;
static uint32_t selectedContext;
static NSMutableDictionary<NSNumber *,NSValue *> *windows;
static __weak CAMetalLayer *selectedLayer;
static Method observedMethod;
static IMP originalNext;
static _Atomic unsigned observedDrawables,presentedCallbacks;
/* Every presented callback while the first frame is awaited, by outcome, and
 * drawables taken from a layer other than the admitted one (diagnostics). */
static _Atomic unsigned zeroPresentations,positivePresentations,retiredPresentations,otherLayerDrawables;
static BOOL observerRestored,observationPending;
// A WSI may acquire a drawable that it does not present. Never let that one
// callback block observation of the rest of the native pool. Weak references
// bound startup bookkeeping without retaining any drawable or its texture.
enum { RWH_STARTUP_CANDIDATES=3 };
static __weak id<CAMetalDrawable> pendingObservations[RWH_STARTUP_CANDIDATES];
static uint64_t pendingRegistrations[RWH_STARTUP_CANDIDATES],nextRegistration;
static void clearPendingObservations(void) {
    for(unsigned i=0;i<RWH_STARTUP_CANDIDATES;i++){pendingObservations[i]=nil;pendingRegistrations[i]=0;}
    observationPending=NO;
}
static void updateObservationPending(void) {
    observationPending=NO;
    for(unsigned i=0;i<RWH_STARTUP_CANDIDATES;i++)if(pendingObservations[i]){observationPending=YES;break;}
}
static uint64_t observerEpoch;
static BOOL armObserver(CAMetalLayer *layer);
/* A title on the Mac's own GPU presents these drawables itself, so its frames are counted here, for the overlay
 * and for a display that never reports a presentation time. With an external GPU its presenter counts them. */
static ReadyTelemetryShared *frameCounters;
static void openFrameCounters(void) {
    const char *apple=getenv("READY_APPLE_VULKAN");
    if(frameCounters||!apple||strcmp(apple,"1"))return;
    frameCounters=ready_telemetry_writer_open(getenv(READY_TELEMETRY_ENVIRONMENT));
    if(frameCounters)ready_telemetry_publish_stream_info(frameCounters,&(ReadyTelemetryStreamInfo){.transport=READY_STREAM_APPLE});
}
static void countDrawable(id<CAMetalDrawable> drawable) {
    ReadyTelemetryShared *counters=frameCounters;
    if(!counters||!drawable)return;
    ready_telemetry_record_frame(counters,clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
    [drawable addPresentedHandler:^(id<MTLDrawable> shown){
        const double at=shown.presentedTime;
        ready_telemetry_metal_result(counters,&(ReadyTelemetryStreamFrame){.shown_ns=isfinite(at)&&at>0?(uint64_t)(at*1e9):0});
    }];
}

static void diagnostic(const char *reason) {
    // No capability, path, input contents or account metadata is logged.
    fprintf(stderr,"{\"type\":\"wine-hosted-bridge\",\"reason\":\"%s\",\"uptime_ns\":%llu,\"observedDrawables\":%u,\"presentedCallbacks\":%u,"
        "\"zeroPresentations\":%u,\"positivePresentations\":%u,\"retiredPresentations\":%u,\"otherLayerDrawables\":%u}\n",reason,
        (unsigned long long)clock_gettime_nsec_np(CLOCK_UPTIME_RAW),atomic_load(&observedDrawables),atomic_load(&presentedCallbacks),
        atomic_load(&zeroPresentations),atomic_load(&positivePresentations),atomic_load(&retiredPresentations),atomic_load(&otherLayerDrawables));
}
static void restoreObserver(void);
static _Atomic(uintptr_t) fastNativeNext,fastNativeClass;
static void quiesceBridge(const char *reason) {
    if(atomic_exchange(&stopped,true))return;
    diagnostic(reason);
    dispatch_async(dispatch_get_main_queue(),^{restoreObserver();});
}
static void stopBridge(const char *reason) {
    quiesceBridge(reason);
    _exit(78); // Same fail-closed producer behavior as the native hosting shim.
}
static BOOL validPixelFormat(uint32_t format) {
    return format==MTLPixelFormatBGRA8Unorm||format==MTLPixelFormatBGRA8Unorm_sRGB||
        format==MTLPixelFormatRGBA8Unorm||format==MTLPixelFormatRGBA8Unorm_sRGB||
        format==MTLPixelFormatRGB10A2Unorm||format==MTLPixelFormatRGBA16Float;
}
static BOOL validMetadata(RHGReply reply) {
    return reply.window && reply.width && reply.height && reply.width<=8192 && reply.height<=8192 &&
        (uint64_t)reply.width*reply.height<=33554432 && reply.deviceRegistryID &&
        isfinite(reply.logicalWidth)&&reply.logicalWidth>0&&reply.logicalWidth<=16384 &&
        isfinite(reply.logicalHeight)&&reply.logicalHeight>0&&reply.logicalHeight<=16384 &&
        isfinite(reply.backingScale)&&reply.backingScale>0&&reply.backingScale<=8 &&
        isfinite(reply.pointerX)&&reply.pointerX>=0&&reply.pointerX<=1 &&
        isfinite(reply.pointerY)&&reply.pointerY>=0&&reply.pointerY<=1 &&
        reply.pointerCaptured<=1&&reply.pointerAssociated<=1&&reply.pointerHideCount<=1024&&reply.pointerHiddenUntilMove<=1 &&
        reply.framesInFlight==0;
}
static BOOL exchange(uint32_t operation,RHGRequest fields,RHGReply *output) {
    if(atomic_load(&stopped))return NO;
    pthread_mutex_lock(&rpcLock);
    if(atomic_load(&stopped)||requestSequence==UINT64_MAX){pthread_mutex_unlock(&rpcLock);return NO;}
    RHGRequest request=fields;
    request.h=(mach_msg_header_t){.msgh_bits=MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,MACH_MSG_TYPE_MAKE_SEND_ONCE),
        .msgh_size=sizeof request,.msgh_remote_port=peer,.msgh_local_port=receivePort};
    request.magic=RHG_MAGIC;request.version=RHG_VERSION;request.op=operation;request.requestID=++requestSequence;
    memcpy(request.nonce,capability,sizeof capability);
    kern_return_t result=mach_msg(&request.h,MACH_SEND_MSG|MACH_SEND_TIMEOUT,sizeof request,0,MACH_PORT_NULL,3000,MACH_PORT_NULL);
    RHGReplyReceive incoming={0};
    if(!result)result=mach_msg(&incoming.message.h,MACH_RCV_MSG|MACH_RCV_TIMEOUT,0,sizeof incoming,receivePort,3000,MACH_PORT_NULL);
    RHGReply reply=incoming.message;
    BOOL valid=!result&&!(reply.h.msgh_bits&MACH_MSGH_BITS_COMPLEX)&&reply.h.msgh_size==sizeof reply &&
        reply.magic==RHG_MAGIC&&reply.version==RHG_VERSION&&reply.op==operation&&reply.requestID==request.requestID &&
        (reply.status==RHG_OK||(operation>=RHG_POINTER_ASSOCIATE&&operation<=RHG_POINTER_CURSOR))&&reply.eventCount<=RHG_MAX_EVENTS&&validMetadata(reply);
    if(valid&&metadata.window&&(reply.window!=metadata.window||reply.deviceRegistryID!=metadata.deviceRegistryID))valid=NO;
    if(valid){metadata=reply;if(output)*output=reply;}
    else if(!result)mach_msg_destroy(&incoming.message.h);
    pthread_mutex_unlock(&rpcLock);
    if(!valid)stopBridge(result?"host-transport-failed":"host-rejected-or-invalid-reply");
    return valid;
}

/* RHG_POLL on its own reply port, without rpcLock while it waits: with RHG_POLL_MAY_WAIT the host
 * may hold the reply a few ms, and Wine's synchronous pointer/cursor requests (made from the game's
 * threads, often every frame) must not queue behind it (14.5 fps and 78 ms input age when they did).
 * Validation and the metadata update are the same as exchange(). Poll thread only. */
static mach_port_t pollReceivePort;
static uint64_t pollSequence;
static BOOL pollExchange(RHGRequest fields,RHGReply *output) {
    if(atomic_load(&stopped))return NO;
    if(!pollReceivePort&&mach_port_allocate(mach_task_self(),MACH_PORT_RIGHT_RECEIVE,&pollReceivePort)){pollReceivePort=MACH_PORT_NULL;stopBridge("poll-port-failed");return NO;}
    RHGRequest request=fields;
    request.h=(mach_msg_header_t){.msgh_bits=MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,MACH_MSG_TYPE_MAKE_SEND_ONCE),
        .msgh_size=sizeof request,.msgh_remote_port=peer,.msgh_local_port=pollReceivePort};
    request.magic=RHG_MAGIC;request.version=RHG_VERSION;request.op=RHG_POLL;request.requestID=++pollSequence;
    memcpy(request.nonce,capability,sizeof capability);
    kern_return_t result=mach_msg(&request.h,MACH_SEND_MSG|MACH_SEND_TIMEOUT,sizeof request,0,MACH_PORT_NULL,3000,MACH_PORT_NULL);
    RHGReplyReceive incoming={0};
    if(!result)result=mach_msg(&incoming.message.h,MACH_RCV_MSG|MACH_RCV_TIMEOUT,0,sizeof incoming,pollReceivePort,3000,MACH_PORT_NULL);
    RHGReply reply=incoming.message;
    BOOL valid=!result&&!(reply.h.msgh_bits&MACH_MSGH_BITS_COMPLEX)&&reply.h.msgh_size==sizeof reply&&
        reply.magic==RHG_MAGIC&&reply.version==RHG_VERSION&&reply.op==RHG_POLL&&reply.requestID==request.requestID&&
        reply.status==RHG_OK&&reply.eventCount<=RHG_MAX_EVENTS&&validMetadata(reply);
    pthread_mutex_lock(&rpcLock);
    if(valid&&metadata.window&&(reply.window!=metadata.window||reply.deviceRegistryID!=metadata.deviceRegistryID))valid=NO;
    if(valid)metadata=reply;
    pthread_mutex_unlock(&rpcLock);
    if(valid){if(output)*output=reply;}
    else if(!result)mach_msg_destroy(&incoming.message.h);
    if(!valid)stopBridge(result?"host-transport-failed":"host-rejected-or-invalid-reply");
    return valid;
}
static void applyGeometry(uint64_t hwnd,RHGReply reply) {
    if(!hwnd||atomic_load(&stopped))return;
    struct rwh_geometry geometry={.size=sizeof geometry,.version=READY_WINE_HOSTED_ABI,
        .x=0,.y=0,.width=reply.logicalWidth,.height=reply.logicalHeight,.contents_scale=reply.backingScale};
    if(!callbacks.apply_geometry(hwnd,&geometry,driverUser))stopBridge("driver-rejected-geometry");
    else {appliedWidth=reply.logicalWidth;appliedHeight=reply.logicalHeight;appliedScale=reply.backingScale;}
}
static BOOL validInput(RHGInput input) {
    if(input.type<RHG_KEY_DOWN||input.type>RHG_FOCUS||input.keyCode>65535||input.button>31||input.charactersLength>sizeof input.characters)return NO;
    return isfinite(input.timestamp)&&isfinite(input.x)&&isfinite(input.y)&&isfinite(input.deltaX)&&isfinite(input.deltaY)&&
        isfinite(input.scrollingDeltaX)&&isfinite(input.scrollingDeltaY)&&input.x>=0&&input.x<=1&&input.y>=0&&input.y<=1;
}
static void deliver(RHGInput input,uint64_t hwnd,BOOL associated) {
    if(!hwnd||atomic_load(&stopped))return;
    // Overlay controls belong to Ready. They are never guest keyboard events.
    // V1 deliberately advertises no GPU blur support; the host must disable it.
    if(input.type==RHG_OVERLAY_STATE||input.type==RHG_OVERLAY_ANIMATE)return;
    if(!validInput(input)){stopBridge("invalid-host-input");return;}
    struct rwh_input event={.size=sizeof event,.version=READY_WINE_HOSTED_ABI,.type=input.type,
        .flags=associated?0:RWH_INPUT_RELATIVE,.sequence=++inputSequence,.modifiers=input.modifiers,.key_code=input.keyCode,.button=input.button,
        .repeat=input.repeat,.characters_length=input.charactersLength,.timestamp=input.timestamp,
        .x=input.x,.y=input.y,.delta_x=input.deltaX,.delta_y=input.deltaY,
        .scroll_x=input.scrollingDeltaX,.scroll_y=input.scrollingDeltaY};
    memcpy(event.characters,input.characters,sizeof event.characters);
    event.scroll_precise=input.scrollPrecise;event.scroll_inverted=input.scrollInverted;
    event.scroll_phase=input.scrollPhase;event.scroll_momentum_phase=input.scrollMomentumPhase;
    event.scroll_cg_phase=input.scrollCGPhase;event.scroll_cg_momentum_phase=input.scrollCGMomentumPhase;
    event.scroll_line_x=input.scrollLineX;event.scroll_line_y=input.scrollLineY;
    event.scroll_point_x=input.scrollPointX;event.scroll_point_y=input.scrollPointY;
    event.scroll_fixed_x=input.scrollFixedX;event.scroll_fixed_y=input.scrollFixedY;
    if(!callbacks.deliver_input(hwnd,&event,driverUser)){stopBridge("driver-rejected-input");return;}
    // The restore ACK is sent only after the driver's focus callback has run.
    if(input.type==RHG_FOCUS&&input.keyCode==1&&input.button==1&&input.modifiers)
        (void)exchange(RHG_POINTER_RESTORE,(RHGRequest){.frameID=input.modifiers},NULL);
}

/* READY_INPUT_LATENCY=<seconds>: age of host input events (now - the event's timestamp, both
 * mach host time) when the poll reply reaches this process and when the event is handed to
 * Wine's driver on the main thread; medians/p90 per interval on stderr. */
#define INPUT_STATS 2048
static pthread_mutex_t inputStatsLock=PTHREAD_MUTEX_INITIALIZER;
static float inputAgeBridge[INPUT_STATS],inputAgeWine[INPUT_STATS];
static unsigned inputBridgeCount,inputWineCount;
static double inputStatsStart;
static double inputLatencyInterval(void){static double v=-1;if(v<0){const char*e=getenv("READY_INPUT_LATENCY");v=e?atof(e):0;}return v;}
static int floatCompare(const void*a,const void*b){float x=*(const float*)a,y=*(const float*)b;return x<y?-1:x>y;}
static void inputStatsRecord(BOOL wine,double timestamp){
    if(inputLatencyInterval()<=0||!(timestamp>0))return;
    const double now=CACurrentMediaTime();
    pthread_mutex_lock(&inputStatsLock);
    if(!inputStatsStart)inputStatsStart=now;
    if(wine){if(inputWineCount<INPUT_STATS)inputAgeWine[inputWineCount++]=(float)((now-timestamp)*1e3);}
    else if(inputBridgeCount<INPUT_STATS)inputAgeBridge[inputBridgeCount++]=(float)((now-timestamp)*1e3);
    if(wine&&now-inputStatsStart>=inputLatencyInterval()){
        qsort(inputAgeBridge,inputBridgeCount,sizeof(float),floatCompare);qsort(inputAgeWine,inputWineCount,sizeof(float),floatCompare);
        fprintf(stderr,"READY_INPUT events=%u age_at_bridge_ms=%.2f/%.2f age_at_wine_ms=%.2f/%.2f (median/p90) push=%d\n",inputWineCount,
                inputBridgeCount?inputAgeBridge[inputBridgeCount/2]:0,inputBridgeCount?inputAgeBridge[inputBridgeCount*9/10]:0,
                inputAgeWine[inputWineCount/2],inputAgeWine[inputWineCount*9/10],!(getenv("READY_INPUT_PUSH")&&!strcmp(getenv("READY_INPUT_PUSH"),"0")));
        inputBridgeCount=inputWineCount=0;inputStatsStart=now;
    }
    pthread_mutex_unlock(&inputStatsLock);
}
static int hexDigit(char c){return c>='0'&&c<='9'?c-'0':c>='a'&&c<='f'?c-'a'+10:-1;}
static int initializeBridge(const struct rwh_process_info *process,const struct rwh_driver_callbacks *driver,void *user) {
    if(!process||!driver||process->size!=sizeof *process||process->version!=READY_WINE_HOSTED_ABI||
       driver->size!=sizeof *driver||driver->version!=READY_WINE_HOSTED_ABI||!driver->deliver_input||!driver->apply_geometry||
       process->native_pid!=(uint32_t)getpid()||!process->primary_hwnd||!process->windows_pid||!process->pe_image||!process->pe_image_chars||process->pe_image_chars>32767)return 0;
    const char *enabled=getenv("READY_WINE_HOSTED"),*target=getenv("READY_WINE_HOSTED_PE"),
        *transport=getenv("READY_HOSTED_GAME_TRANSPORT"),*service=getenv("READY_HOSTED_GAME_SERVICE"),*nonce=getenv("READY_HOSTED_GAME_NONCE");
    if(!enabled||strcmp(enabled,"1")||!target||!transport||strcmp(transport,"remote-layer")||!service||
       strncmp(service,RHG_SERVICE_PREFIX,strlen(RHG_SERVICE_PREFIX))||strnlen(service,257)>256||!nonce||strlen(nonce)!=RHG_NONCE_BYTES*2)return 0;
    NSString *image=[[NSString alloc]initWithCharacters:process->pe_image length:process->pe_image_chars];
    NSString *expected=[[NSString alloc]initWithUTF8String:target];
    for(uint32_t i=0;i<process->pe_image_chars;i++)if(!process->pe_image[i])return 0;
    if(!image||!expected||
       [image compare:expected options:NSCaseInsensitiveSearch|NSLiteralSearch]!=NSOrderedSame)return 0;
    bool was=false;if(!atomic_compare_exchange_strong(&initialized,&was,true))return 0;
    ReadyMetricsInit();
    for(unsigned i=0;i<RHG_NONCE_BYTES;i++){int a=hexDigit(nonce[i*2]),b=hexDigit(nonce[i*2+1]);if(a<0||b<0){stopBridge("invalid-capability");return 0;}capability[i]=(uint8_t)((a<<4)|b);}
    callbacks=*driver;driverUser=user;primaryHWND=process->primary_hwnd;windows=[NSMutableDictionary new];
    if(bootstrap_look_up(bootstrap_port,service,&peer)||mach_port_allocate(mach_task_self(),MACH_PORT_RIGHT_RECEIVE,&receivePort)){
        stopBridge("host-lookup-failed");return 0;
    }
    RHGReply hello={0};if(!exchange(RHG_HELLO,(RHGRequest){.reserved=RHG_TRANSPORT_REMOTE_LAYER},&hello))return 0;
    diagnostic("authenticated-remote-layer");
    /* Input: long-poll (RHG_POLL_MAY_WAIT) unless READY_INPUT_PUSH=0. Ready holds an empty poll
     * until input arrives or a few ms pass, so an event reaches Wine as it happens instead of up
     * to 8 ms later; a host that answers at once (no long-poll) gets the old 8 ms pacing. */
    const char *pushSetting=getenv("READY_INPUT_PUSH");
    const BOOL push=!(pushSetting&&!strcmp(pushSetting,"0"));
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE,0),^{
        while(!atomic_load(&stopped)){@autoreleasepool{
            const double asked=CACurrentMediaTime();
            RHGReply reply={0};if(!pollExchange((RHGRequest){.reserved=push?RHG_POLL_MAY_WAIT:0},&reply))break;
            const double answered=CACurrentMediaTime();
            for(unsigned i=0;i<reply.eventCount;i++)inputStatsRecord(NO,reply.events[i].timestamp);
            dispatch_async(dispatch_get_main_queue(),^{
                if(atomic_load(&stopped)||!selectedHWND)return;
                if(reply.logicalWidth!=appliedWidth||reply.logicalHeight!=appliedHeight||reply.backingScale!=appliedScale)applyGeometry(selectedHWND,reply);
                for(unsigned i=0;i<reply.eventCount&&!atomic_load(&stopped);i++){
                    inputStatsRecord(YES,reply.events[i].timestamp);
                    deliver(reply.events[i],selectedHWND,reply.pointerAssociated!=0);
                }
            });
            if(reply.eventCount==RHG_MAX_EVENTS)usleep(1000);
            else if(!push||(!reply.eventCount&&answered-asked<0.002))usleep(8000);
        }}
    });
    return 1;
}
static int windowCreated(const struct rwh_window_info *window) {
    if(!atomic_load(&initialized)||atomic_load(&stopped)||!window||window->size!=sizeof *window||window->version!=READY_WINE_HOSTED_ABI||!window->hwnd||!window->wine_window)return 0;
    if(!NSThread.isMainThread||windows.count>=32||windows[@(window->hwnd)])return 0;
    windows[@(window->hwnd)]=[NSValue valueWithPointer:window->wine_window];return 1;
}
static void windowDestroyed(uint64_t hwnd) {
    if(!NSThread.isMainThread)return;
    [windows removeObjectForKey:@(hwnd)];if(hwnd==selectedHWND)quiesceBridge("selected-window-destroyed");
}
static id observedNextDrawable(CAMetalLayer *layer,SEL selector);
static void restoreObserver(void) {
    @synchronized([CAMetalLayer class]){
        if(observedMethod&&originalNext&&method_getImplementation(observedMethod)==(IMP)observedNextDrawable)method_setImplementation(observedMethod,originalNext);
        observerRestored=YES;
    }
}
static BOOL armObserver(CAMetalLayer *layer) {
    @synchronized([CAMetalLayer class]){
        restoreObserver();
        Class type=object_getClass(layer);Method inherited=class_getInstanceMethod(type,@selector(nextDrawable));
        if(!inherited)return NO;
        IMP native=method_getImplementation(inherited);
        if(!native||native==(IMP)observedNextDrawable)return NO;
        (void)class_addMethod(type,@selector(nextDrawable),native,method_getTypeEncoding(inherited));
        observedMethod=class_getInstanceMethod(type,@selector(nextDrawable));originalNext=native;
        atomic_store(&fastNativeNext,(uintptr_t)native);atomic_store(&fastNativeClass,(uintptr_t)type);
        observerRestored=NO;method_setImplementation(observedMethod,(IMP)observedNextDrawable);return YES;
    }
}
static void notifyFirstPresentation(RHGRequest first) {
#ifdef RWH_TEST_FIRST_FRAME_NOTIFY
    RWH_TEST_FIRST_FRAME_NOTIFY(first); // Owned observer test only, never a runtime override.
#else
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE,0),^{RHGReply reply={0};
        if(!exchange(RHG_REMOTE_FIRST_FRAME,first,&reply)||reply.surfaceID!=first.surfaceID)stopBridge("first-frame-rejected");else diagnostic("first-positive-native-presentation");});
#endif
}
static id observedNextDrawable(CAMetalLayer *layer,SEL selector) {
    if((atomic_load(&firstSent)||atomic_load(&stopped))&&(uintptr_t)object_getClass(layer)==atomic_load(&fastNativeClass)) {
        IMP native=(IMP)atomic_load(&fastNativeNext);
        if(native){
            id<CAMetalDrawable> drawable=((id(*)(id,SEL))native)(layer,selector);
            if(layer==selectedLayer)countDrawable(drawable);
            return drawable;
        }
    }
    IMP native;
    @synchronized([CAMetalLayer class]){
        // A call already dispatched through an old hook can arrive after layer
        // replacement. Resolve its own restored class rather than using another
        // dynamic class's nextDrawable implementation.
        native=class_getMethodImplementation(object_getClass(layer),selector);
        if(native==(IMP)observedNextDrawable)native=originalNext;
    }
    id<CAMetalDrawable> drawable=((id(*)(id,SEL))native)(layer,selector);
    if(layer==selectedLayer)countDrawable(drawable);
    uint64_t epoch,registration;uint32_t context;unsigned slot=RWH_STARTUP_CANDIDATES;
    @synchronized([CAMetalLayer class]){
        if(atomic_load(&initialized)&&selectedContext&&layer!=selectedLayer&&drawable&&!atomic_load(&firstSent)&&!atomic_load(&stopped)) {
            // A drawable the first-frame gate cannot see (a replaced or second layer).
            unsigned other=atomic_fetch_add(&otherLayerDrawables,1)+1;
            if(other==1||other==60||other==600)diagnostic("drawable-from-unadmitted-layer");
        }
        if(!atomic_load(&initialized)||!selectedContext||layer!=selectedLayer||!drawable||atomic_load(&firstSent)||atomic_load(&stopped))return drawable;
        for(unsigned i=0;i<RWH_STARTUP_CANDIDATES;i++){
            id<CAMetalDrawable> current=pendingObservations[i];
            if(current==drawable)return drawable;
            if(!current&&slot==RWH_STARTUP_CANDIDATES)slot=i;
        }
        if(slot==RWH_STARTUP_CANDIDATES)return drawable;
        if(nextRegistration==UINT64_MAX){stopBridge("observer-registration-exhausted");return drawable;}
        registration=++nextRegistration;pendingRegistrations[slot]=registration;
        pendingObservations[slot]=drawable;observationPending=YES;epoch=observerEpoch;context=selectedContext;
    }
    unsigned count=atomic_fetch_add(&observedDrawables,1);
    if(count==0)diagnostic("first-original-drawable-observed");
    // At most one callback per candidate, at most the three native pool slots.
    // Zero/non-finite callbacks and discarded weak candidates free their slot;
    // only a genuine positive presentation from this generation can admit.
    id<MTLTexture> texture=drawable.texture;
    if(!texture||!texture.width||!texture.height||texture.width>8192||texture.height>8192||!texture.device.registryID){stopBridge("invalid-native-drawable");return drawable;}
    RHGRequest first={.surfaceID=context,.width=(uint32_t)texture.width,.height=(uint32_t)texture.height,
        .pixelFormat=(uint32_t)texture.pixelFormat,.deviceRegistryID=texture.device.registryID,
        .remoteTextureFlags=layer.framebufferOnly?RHG_REMOTE_TEXTURE_FRAMEBUFFER_ONLY:(texture.usage&MTLTextureUsageShaderRead?RHG_REMOTE_TEXTURE_SHADER_READABLE:0)};
    __weak CAMetalLayer *borrowedLayer=layer;
    [drawable addPresentedHandler:^(id<MTLDrawable> presented){
        BOOL positive=isfinite(presented.presentedTime)&&presented.presentedTime>0,accepted=NO;
        if(positive) ReadyMetricsRecordPresented(presented.presentedTime, 0);
        if(!atomic_load(&firstSent)) {
            // 1, 2, 4 ... 512 callbacks of each outcome: whether presentation
            // times stay zero (the frame never reached the display) or not.
            unsigned n=atomic_fetch_add(positive?&positivePresentations:&zeroPresentations,1)+1;
            if(!(n&(n-1))&&n<=512)diagnostic(positive?"presented-callbacks-positive":"presented-callbacks-zero");
        }
        @synchronized([CAMetalLayer class]){
            CAMetalLayer *current=borrowedLayer;
            // A retired callback cannot clear the current layer's pending bit,
            // admit its frame, retain its layer, or rearm its restored hook.
            if(epoch!=observerEpoch||!current||current!=selectedLayer||atomic_load(&firstSent)||atomic_load(&stopped)){
                if(!atomic_load(&firstSent)&&!atomic_load(&stopped)){
                    unsigned n=atomic_fetch_add(&retiredPresentations,1)+1;
                    if(!(n&(n-1))&&n<=64)diagnostic("presented-callback-retired");
                }
                return;
            }
            // A Metal implementation may supply its own drawable facade to
            // the handler. Correlate registration, not Objective-C identity.
            // A callback from a recycled weak slot must not clear its successor.
            if(pendingRegistrations[slot]==registration){pendingObservations[slot]=nil;pendingRegistrations[slot]=0;updateObservationPending();}
            if(atomic_fetch_add(&presentedCallbacks,1)==0)diagnostic(positive?"first-native-presented-callback-positive":"first-native-presented-callback-zero");
            if(positive&&!atomic_exchange(&firstSent,true)){clearPendingObservations();if(!frameCounters)restoreObserver();accepted=YES;}
        }
        if(accepted)notifyFirstPresentation(first);
    }];
    return drawable;
}
static int contextCreated(const struct rwh_surface_info *surface) {
    if(!NSThread.isMainThread||atomic_load(&stopped)||!surface||surface->size!=sizeof *surface||surface->version!=READY_WINE_HOSTED_ABI||
       surface->hwnd!=primaryHWND||!surface->context_id||!surface->metal_layer||!surface->device_registry_id||!validPixelFormat(surface->pixel_format)||!surface->pixel_width||!surface->pixel_height||
       surface->pixel_width>8192||surface->pixel_height>8192||(uint64_t)surface->pixel_width*surface->pixel_height>33554432||!windows[@(surface->hwnd)])return 0;
    CAMetalLayer *layer=(__bridge CAMetalLayer*)surface->metal_layer;
    if(![layer isKindOfClass:CAMetalLayer.class]||layer.device.registryID!=surface->device_registry_id)return 0;
    if(selectedContext){
        if(selectedHWND!=surface->hwnd||selectedContext!=surface->context_id)return 0;
        pthread_mutex_lock(&rpcLock);uint64_t admittedDevice=metadata.deviceRegistryID;pthread_mutex_unlock(&rpcLock);
        if(surface->device_registry_id!=admittedDevice)return 0;
        if(selectedLayer==layer)return 1;
        // Replacement within the same admitted AppKit context retires only the
        // old observation generation. Borrow the new layer weakly; no second
        // context, framebuffer copy or old drawable-pool retention is added.
        @synchronized([CAMetalLayer class]){
            if(observerEpoch==UINT64_MAX){stopBridge("observer-epoch-exhausted");return 0;}
            observerEpoch++;clearPendingObservations();selectedLayer=layer;
            if((frameCounters||!atomic_load(&firstSent))&&!armObserver(layer)){stopBridge("native-drawable-method-unavailable");return 0;}
        }
        diagnostic("original-context-replaced-metal-layer");return 1;
    }
    @synchronized([CAMetalLayer class]){selectedHWND=surface->hwnd;selectedContext=surface->context_id;selectedLayer=layer;observerEpoch++;clearPendingObservations();}
    pthread_mutex_lock(&rpcLock);RHGReply current=metadata;pthread_mutex_unlock(&rpcLock);
    applyGeometry(selectedHWND,current);if(atomic_load(&stopped))return 0;
    RHGReply attached={0};if(!exchange(RHG_REMOTE_ATTACH,(RHGRequest){.surfaceID=selectedContext,.width=surface->pixel_width,
        .height=surface->pixel_height,.pixelFormat=surface->pixel_format,.deviceRegistryID=surface->device_registry_id},&attached)||attached.surfaceID!=selectedContext)return 0;
    // Restore the one startup hook after genuine positive presentation. Root's
    // controller owns the visible-time startup deadline; no producer timer.
    openFrameCounters();
    if(!armObserver(layer)){stopBridge("native-drawable-method-unavailable");return 0;}
    diagnostic("original-wine-context-attached");return 1;
}
static void contextDestroyed(uint64_t hwnd,uint32_t context) {
    if(hwnd==selectedHWND&&context==selectedContext)quiesceBridge("selected-context-destroyed");
}
static void windowVisibility(uint64_t hwnd,uint32_t visible) {(void)hwnd;(void)visible;}
static int pointerPolicy(uint64_t hwnd,const struct rwh_pointer_request *request,struct rwh_pointer_reply *output) {
    if(!atomic_load(&initialized)||atomic_load(&stopped)||hwnd!=primaryHWND||!request||!output||
       request->size!=sizeof *request||request->version!=READY_WINE_HOSTED_ABI||
       request->kind<RWH_POINTER_ASSOCIATE||request->kind>RWH_POINTER_CURSOR)return 0;
    uint32_t operation=request->kind==RWH_POINTER_ASSOCIATE?RHG_POINTER_ASSOCIATE:request->kind==RWH_POINTER_WARP?RHG_POINTER_WARP:RHG_POINTER_CURSOR;
    if((request->kind==RWH_POINTER_ASSOCIATE&&request->action>1)||
       (request->kind==RWH_POINTER_CURSOR&&(request->action<RWH_CURSOR_HIDE||request->action>RWH_CURSOR_CANCEL_UNTIL_MOVE))||
       (request->kind==RWH_POINTER_WARP&&(!isfinite(request->x)||!isfinite(request->y)||request->x<0||request->x>1||request->y<0||request->y>1)))return 0;
    RHGReply reply={0};if(!exchange(operation,(RHGRequest){.pointerAction=request->action,.pointerX=request->x,.pointerY=request->y},&reply))return 0;
    *output=(struct rwh_pointer_reply){.size=sizeof *output,.version=READY_WINE_HOSTED_ABI,.error=reply.pointerError,
        .captured=reply.pointerCaptured,.associated=reply.pointerAssociated,.hide_count=reply.pointerHideCount,
        .hidden_until_move=reply.pointerHiddenUntilMove,.x=reply.pointerX,.y=reply.pointerY};return 1;
}
static int prepareLayer(void *pointer) {
    CAMetalLayer *layer=(__bridge CAMetalLayer *)pointer;
    if(!NSThread.isMainThread||![layer isKindOfClass:CAMetalLayer.class])return 0;
    const char *api=getenv("READY_WINE_GRAPHICS_API");
    if((api&&strcmp(api,"apple-d3d"))||(!api&&(getenv("VK_DRIVER_FILES")||getenv("VK_ICD_FILENAMES"))))return 1;
    // D3DMetal can cache nextDrawable immediately after Wine returns this layer,
    // before assigning its device. Prime the method now; no frame can be
    // admitted until initialize/contextCreated establish the trusted context.
    if(atomic_load(&firstSent)||atomic_load(&stopped))return 1;
    @synchronized([CAMetalLayer class]){
        if(selectedContext)return 1;
        selectedLayer=layer;observerEpoch++;clearPendingObservations();
    }
    return armObserver(layer);
}

/* Engine surface presentation (RHG_ENGINE_SURFACE_PRESENT), called by Ready's Vulkan
 * presentation layer in this process once Ready has admitted the first frame: the frame goes
 * to Ready as an IOSurface and Ready presents it in a layer of its own window. A separate reply
 * port keeps a late reply away from the input/geometry exchange. Returns 1 when presented,
 * 0 when Ready is busy or refused it, -1 when the transport failed. */
__attribute__((visibility("default"))) int ReadyWineHostedSurfaceReady(void){
    return atomic_load(&initialized)&&atomic_load(&firstSent)&&!atomic_load(&stopped)&&peer!=MACH_PORT_NULL;
}
__attribute__((visibility("default"))) int ReadyWineHostedSurfacePresent(IOSurfaceRef surface,uint64_t frameID,uint32_t flags,
                                                                          uint64_t *shownFrame,uint64_t *shownNanoseconds){
    static mach_port_t replyPort;static pthread_mutex_t surfaceLock=PTHREAD_MUTEX_INITIALIZER;static uint64_t surfaceSequence;
    if(!ReadyWineHostedSurfaceReady()||!surface)return -1;
    pthread_mutex_lock(&surfaceLock);
    if(!replyPort&&mach_port_allocate(mach_task_self(),MACH_PORT_RIGHT_RECEIVE,&replyPort)){replyPort=MACH_PORT_NULL;pthread_mutex_unlock(&surfaceLock);return -1;}
    mach_port_t right=IOSurfaceCreateMachPort(surface);
    if(!right){pthread_mutex_unlock(&surfaceLock);return -1;}
    RHGSurfacePresentRequest request={0};
    request.h=(mach_msg_header_t){.msgh_bits=MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,MACH_MSG_TYPE_MAKE_SEND_ONCE)|MACH_MSGH_BITS_COMPLEX,
        .msgh_size=sizeof request,.msgh_remote_port=peer,.msgh_local_port=replyPort};
    request.body.msgh_descriptor_count=1;
    request.port.name=right;request.port.disposition=MACH_MSG_TYPE_MOVE_SEND;request.port.type=MACH_MSG_PORT_DESCRIPTOR;
    request.magic=RHG_MAGIC;request.version=RHG_VERSION;request.op=RHG_ENGINE_SURFACE_PRESENT;request.flags=flags;
    request.requestID=++surfaceSequence;memcpy(request.nonce,capability,sizeof capability);
    request.frameID=frameID;request.width=(uint32_t)IOSurfaceGetWidth(surface);request.height=(uint32_t)IOSurfaceGetHeight(surface);
    request.pixelFormat=MTLPixelFormatBGRA8Unorm;
    kern_return_t result=mach_msg(&request.h,MACH_SEND_MSG|MACH_SEND_TIMEOUT,sizeof request,0,MACH_PORT_NULL,1000,MACH_PORT_NULL);
    if(result){mach_port_deallocate(mach_task_self(),right);pthread_mutex_unlock(&surfaceLock);return -1;}
    int status=-1;
    for(;;){
        RHGReplyReceive incoming={0};
        result=mach_msg(&incoming.message.h,MACH_RCV_MSG|MACH_RCV_TIMEOUT,0,sizeof incoming,replyPort,2000,MACH_PORT_NULL);
        if(result)break;
        RHGReply reply=incoming.message;
        BOOL shaped=!(reply.h.msgh_bits&MACH_MSGH_BITS_COMPLEX)&&reply.h.msgh_size==sizeof reply&&reply.magic==RHG_MAGIC&&
            reply.version==RHG_VERSION&&reply.op==RHG_ENGINE_SURFACE_PRESENT;
        if(!shaped){mach_msg_destroy(&incoming.message.h);break;}
        if(reply.requestID<request.requestID)continue; /* a late reply to an earlier frame */
        if(reply.requestID!=request.requestID)break;
        if(shownFrame)*shownFrame=reply.frameID;
        if(shownNanoseconds)*shownNanoseconds=reply.configurationGeneration;
        status=reply.status==RHG_OK?1:0;
        break;
    }
    pthread_mutex_unlock(&surfaceLock);
    return status;
}
static const struct rwh_bridge_v1 bridge={sizeof bridge,READY_WINE_HOSTED_ABI,initializeBridge,windowCreated,windowDestroyed,contextCreated,contextDestroyed,windowVisibility,NULL,pointerPolicy,prepareLayer};
__attribute__((visibility("default"))) const struct rwh_bridge_v1 *ReadyWineHostedGetBridgeV1(void){return &bridge;}
