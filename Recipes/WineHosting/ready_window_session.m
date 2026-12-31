/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* Included after Wine's input/geometry callbacks. Metal exports its drawable
 * pool and GDI exports the real Wine window surface. */
extern uint32_t CGSMainConnectionID(void);
@protocol RWHBitmapContext <NSObject>
-(uint32_t)contextId;
-(CALayer *)layer;
-(void)setLayer:(CALayer *)layer;
@end
static id<RWHBitmapContext> rwh_detached_context(CALayer *layer)
{
    Class contextClass = NSClassFromString(@"CAContext");
    SEL factory = sel_registerName("contextWithCGSConnection:options:");
    if (![contextClass respondsToSelector:factory]) return nil;
    id<RWHBitmapContext> context = ((id(*)(id,SEL,uint32_t,NSDictionary *))objc_msgSend)(
        contextClass, factory, CGSMainConnectionID(), @{});
    [context setLayer:layer];
    return [context contextId] ? context : nil;
}

@interface RWHSessionWindow:NSObject
@property(nonatomic,assign)WineWindow*window;
@property(nonatomic)uint64_t hwnd,generation,owner;
@property(nonatomic)uint32_t flags,kind,context;
@property(nonatomic)BOOL painted,presented,standalone,authenticatedFocus,initialLayoutPassed,initialLayoutQueued;
@property(nonatomic)BOOL bitmapAttempted;
@property(nonatomic)uint64_t initialLayoutEpoch;
@property(nonatomic,assign)CAMetalLayer*metal;
@property(nonatomic,retain)id<RWHBitmapContext> bitmapContext;
@property(nonatomic)struct rwh_session_window published;
@property(nonatomic,copy)NSString*publishedTitle;
@property(nonatomic,retain)NSData*geometryDiagnostic;
@property(nonatomic,retain)NSData*treeDiagnostic;
@end
@implementation RWHSessionWindow
-(void)dealloc{[_bitmapContext setLayer:nil];[_bitmapContext release];[_publishedTitle release];[_geometryDiagnostic release];[_treeDiagnostic release];[super dealloc];}
@end
static NSMutableDictionary*rwh_session_windows;
static uint64_t rwh_session_generation;
static int rwh_session_cursor(uint64_t hwnd,const struct rwh_cursor_image*image)
{return rwh_session_api&&rwh_session_api->size>=offsetof(struct rwh_window_session_v1,cursor_image)+sizeof(rwh_session_api->cursor_image)&&rwh_session_api->cursor_image?rwh_session_api->cursor_image(hwnd,image):0;}
static int rwh_session_pointer(uint64_t hwnd,const struct rwh_pointer_request*q,struct rwh_pointer_reply*r)
{return rwh_session_api&&rwh_session_api->pointer_policy?rwh_session_api->pointer_policy(hwnd,q,r):0;}
static void rwh_session_select(uint64_t hwnd)
{
    WineWindow*window=rwh_find(hwnd);if(!window)return;
    if(rwh_primary!=window){[window retain];[rwh_primary release];rwh_primary=window;rwh_primary_hwnd=hwnd;}
}
static int rwh_session_input(uint64_t hwnd,const struct rwh_input*input,void*user)
{
    RWHSessionWindow*r=rwh_session_windows[rwh_key((void*)(uintptr_t)hwnd)];
    if(input&&input->type==RWH_FOCUS)r.authenticatedFocus=YES;
    rwh_session_select(hwnd);return rwh_input(hwnd,input,user);
}
static int rwh_session_geometry(uint64_t hwnd,const struct rwh_geometry*g,void*user)
{
    rwh_session_select(hwnd);int result=rwh_geometry(hwnd,g,user);
    RWHSessionWindow*r=rwh_session_windows[rwh_key((void*)(uintptr_t)hwnd)];
    if(result&&r.standalone&&r.metal){[CATransaction begin];[CATransaction setDisableActions:YES];r.metal.anchorPoint=CGPointZero;r.metal.position=CGPointZero;r.metal.bounds=CGRectMake(0,0,g->width,g->height);[CATransaction commit];[CATransaction flush];}
    return result;
}
static void rwh_session_connect(uint64_t hwnd)
{
    if(rwh_session_api)return;
    const struct rwh_window_session_v1*api=rwh_session_table();
    if(!api||api->size<offsetof(struct rwh_window_session_v1,window_title)||api->version!=RWH_WINDOW_SESSION_ABI)_exit(78);
    /* Session, input-only release, shader-readable live overlay. */
    const char*externalOutput=getenv("READY_APPLE_EXTERNAL_OUTPUT");
    uint32_t sessionFeatures=7u;
    if(externalOutput&&!strcmp(externalOutput,"1"))sessionFeatures|=8u;
    struct rwh_process_info p={sizeof(p),READY_WINE_HOSTED_ABI,rwh_windows_pid,getpid(),hwnd,rwh_pe,0,sessionFeatures};
    while(p.pe_image_chars<32767&&rwh_pe[p.pe_image_chars])p.pe_image_chars++;
    struct rwh_driver_callbacks c={sizeof(c),READY_WINE_HOSTED_ABI,rwh_session_input,rwh_session_geometry};
    if(!api->initialize(&p,&c,NULL)){fprintf(stderr,"ready-hosted: window session admission failed\n");_exit(78);}
    rwh_session_api=api;rwh_session_select(hwnd);
#ifdef RWH_INPUT_MODULE
    rwh_input_bridge_ready();
#endif
}
static RWHSessionWindow*rwh_session_record(WineWindow*window)
{
    RWHSessionWindow*r=rwh_session_windows[rwh_key(window.hwnd)];return r.window==window?r:nil;
}
static BOOL rwh_session_can_focus(WineWindow*window)
{
    RWHSessionWindow*r=rwh_session_record(window);if(!r)return NO;
    /* A fresh visible window may need logical Win32 focus before it creates
     * a graphics surface. Native AppKit windows still never become visible.
     * After Ready has addressed this window, only its authenticated target
     * may regain focus (including overlay/focus-loss gates). */
    if(!r.authenticatedFocus){BOOL allowed=(r.flags&RWH_WINDOW_VISIBLE)&&!(r.flags&RWH_WINDOW_TOOL)&&!window.disabled&&!window.noForeground;
        if(allowed)rwh_session_select(r.hwnd); /* Bootstrap pointer coordinates belong to the logical window, not an earlier IME/helper. */
        return allowed;
    }
    return window==rwh_primary&&rwh_focused;
}
/* Only geometry and fixed class names: never descriptions, titles, paths or
 * application data. Bounded ancestors distinguish a window context's root
 * from the Metal leaf; a drawable-sized leaf alone cannot prove coverage. */
static NSDictionary*rwh_layer_geometry(CALayer*l)
{
    if(!l)return @{};CGRect b=l.bounds,c=l.contentsRect;CGPoint p=l.position,a=l.anchorPoint;CATransform3D t=l.transform,s=l.sublayerTransform;
    return @{@"class":NSStringFromClass(l.class),@"bounds":@[@(b.origin.x),@(b.origin.y),@(b.size.width),@(b.size.height)],@"position":@[@(p.x),@(p.y)],@"anchor":@[@(a.x),@(a.y)],@"scale":@(l.contentsScale),@"flipped":@(l.geometryFlipped),@"masks":@(l.masksToBounds),@"hidden":@(l.hidden),@"contentsRect":@[@(c.origin.x),@(c.origin.y),@(c.size.width),@(c.size.height)],@"gravity":l.contentsGravity?:@"",@"transform":@[@(t.m11),@(t.m12),@(t.m13),@(t.m14),@(t.m21),@(t.m22),@(t.m23),@(t.m24),@(t.m31),@(t.m32),@(t.m33),@(t.m34),@(t.m41),@(t.m42),@(t.m43),@(t.m44)],@"sublayerTransform":@[@(s.m11),@(s.m12),@(s.m13),@(s.m14),@(s.m21),@(s.m22),@(s.m23),@(s.m24),@(s.m31),@(s.m32),@(s.m33),@(s.m34),@(s.m41),@(s.m42),@(s.m43),@(s.m44)]};
}
static void rwh_session_publish(RWHSessionWindow*r)
{
    if(!r||!rwh_session_api)return;
    WineWindow*w=r.window;NSRect full=w.wine_fractionalFrame,client=[w contentRectForFrameRect:full];
    NSRect windows=client;[[WineApplicationController sharedController]flipRect:&windows];
    struct rwh_session_window s={0};s.size=sizeof s;s.version=RWH_WINDOW_SESSION_ABI;s.hwnd=r.hwnd;s.generation=r.generation;s.owner=r.owner;
    s.kind=r.kind?:RWH_WINDOW_BITMAP;s.context_id=r.context;s.flags=r.flags|(w.disabled?RWH_WINDOW_DISABLED:0);
    s.x=windows.origin.x;s.y=windows.origin.y;s.width=fmax(1,client.size.width);s.height=fmax(1,client.size.height);
    s.source_width=fmax(s.width,full.size.width);s.source_height=fmax(s.height,full.size.height);
    s.content_x=fmax(0,client.origin.x-full.origin.x);s.content_y=fmax(0,full.size.height-(client.origin.y-full.origin.y+client.size.height));
    CGFloat scale=w.backingScaleFactor;s.pixel_width=ceil(s.source_width*scale);s.pixel_height=ceil(s.source_height*scale);
    if(r.kind==RWH_WINDOW_METAL&&r.metal){s.metal_layer=r.metal;s.device_registry_id=r.metal.device.registryID;s.pixel_format=r.metal.pixelFormat;s.pixel_width=r.metal.drawableSize.width;s.pixel_height=r.metal.drawableSize.height;}
    if(r.kind==RWH_WINDOW_METAL&&r.metal){
        const char*treeDiagnostic=getenv("RWH_GEOMETRY_DIAGNOSTICS");
        if(treeDiagnostic&&!strcmp(treeDiagnostic,"1")){
        NSMutableArray*chain=[NSMutableArray array];CALayer*ancestor=r.metal;
        for(unsigned i=0;ancestor&&i<12;i++,ancestor=ancestor.superlayer)[chain addObject:rwh_layer_geometry(ancestor)];
        id ctx=((id(*)(id,SEL))objc_msgSend)(r.metal,sel_registerName("context"));CALayer*contextRoot=[ctx respondsToSelector:@selector(layer)]?[ctx layer]:nil;
        NSDictionary*tree=@{@"type":@"wine-render-tree",@"window":@(r.hwnd),@"chain":chain,@"contextRoot":rwh_layer_geometry(contextRoot)};
        NSData*treeData=[NSJSONSerialization dataWithJSONObject:tree options:NSJSONWritingSortedKeys error:NULL];
        if(treeData&&![treeData isEqualToData:r.treeDiagnostic]){r.treeDiagnostic=treeData;fwrite(treeData.bytes,1,treeData.length,stderr);fputc('\n',stderr);}
        }
        NSView*v=[r.metal.delegate isKindOfClass:NSView.class]?(NSView*)r.metal.delegate:nil;NSView*p=v.superview;
        NSRect vf=v.frame,vb=v.bounds,pf=p.frame,pb=p.bounds,root=w.contentView.bounds;CGRect lb=r.metal.bounds,raw=rwi_rect_for_hwnd(r.hwnd);CGPoint lp=r.metal.position;
        double values[]={s.width,s.height,vf.origin.x,vf.origin.y,vf.size.width,vf.size.height,vb.size.width,vb.size.height,pf.origin.x,pf.origin.y,pf.size.width,pf.size.height,pb.size.width,pb.size.height,root.size.width,root.size.height,lb.origin.x,lb.origin.y,lb.size.width,lb.size.height,lp.x,lp.y,r.metal.drawableSize.width,r.metal.drawableSize.height,r.metal.contentsScale,raw.origin.x,raw.origin.y,raw.size.width,raw.size.height,rwi_clip.origin.x,rwi_clip.origin.y,rwi_clip.size.width,rwi_clip.size.height,rwi_clipped};
        NSData*signature=[NSData dataWithBytes:values length:sizeof values];
        if(![signature isEqualToData:r.geometryDiagnostic]){
            r.geometryDiagnostic=signature;NSMutableArray*a=[NSMutableArray array];for(unsigned i=0;i<sizeof values/sizeof values[0];i++)[a addObject:@(values[i])];
            NSData*json=[NSJSONSerialization dataWithJSONObject:@{@"type":@"wine-render-geometry",@"window":@(r.hwnd),@"values":a} options:0 error:NULL];if(json){fwrite(json.bytes,1,json.length,stderr);fputc('\n',stderr);}
        }
    }
    struct rwh_session_window previous=r.published;
    if(memcmp(&s,&previous,sizeof s)){
        if(!rwh_session_api->window_update(&s)){fprintf(stderr,"ready-hosted: window metadata rejected\n");_exit(78);}r.published=s;
        if(previous.generation!=s.generation&&r.hwnd==rwh_primary_hwnd)rwh_input_bridge_ready();
    }
    if(rwh_session_api->size>=offsetof(struct rwh_window_session_v1,window_title)+sizeof(rwh_session_api->window_title)&&rwh_session_api->window_title&&![r.publishedTitle isEqualToString:w.title?:@""]){
        r.publishedTitle=w.title?:@"";rwh_session_api->window_title(r.hwnd,r.generation,r.publishedTitle.UTF8String);
    }
    if(r.kind==RWH_WINDOW_BITMAP&&r.painted&&r.context&&(r.flags&RWH_WINDOW_VISIBLE)&&!r.presented){
        if((r.flags&RWH_WINDOW_TOOL)||r.initialLayoutPassed){
            rwh_session_api->window_presented(r.hwnd,r.generation,r.context);r.presented=YES;
        }else if(!r.initialLayoutQueued){
            macdrv_event*event=macdrv_create_event(READY_HOSTED_UI_PREPARE,w);
            event->ready_hosted_ui.generation=r.generation;event->ready_hosted_ui.epoch=r.initialLayoutEpoch;
            r.initialLayoutQueued=YES;[w.queue postEvent:event];macdrv_release_event(event);
        }
    }
}
static void rwh_session_register(WineWindow*window,void*hwnd)
{
    if(!rwh_session_windows)rwh_session_windows=[NSMutableDictionary new];
    if(rwh_session_windows.count>=64||rwh_session_generation==UINT64_MAX)_exit(78);
    RWHSessionWindow*r=[[[RWHSessionWindow alloc]init]autorelease];r.window=window;r.hwnd=(uint64_t)(uintptr_t)hwnd;r.generation=++rwh_session_generation;r.kind=RWH_WINDOW_BITMAP;
    rwh_session_windows[rwh_key(hwnd)]=r;rwh_session_connect(r.hwnd);rwh_session_publish(r);
}
static void rwh_session_visibility(WineWindow*window,BOOL visible)
{
    /* Cocoa orderBelow/orderWindow requests also occur for Win32-hidden child
     * controls. Only the audited Win32 metadata owns visibility in this mode. */
    (void)window;(void)visible;
}
void ready_wine_hosted_session_metadata(WineWindow*window,uint64_t owner,uint32_t flags,uint32_t publish)
{
    if(!rwh_window_session)return;
    OnMainThread(^{RWHSessionWindow*r=rwh_session_record(window);if(!r)return;
        if((r.flags&RWH_WINDOW_VISIBLE)&&!(flags&RWH_WINDOW_VISIBLE)&&!r.initialLayoutPassed){r.initialLayoutEpoch++;r.initialLayoutQueued=NO;}
        r.owner=owner;r.flags=flags;
        if(flags&RWH_WINDOW_VISIBLE)[rwh_visible addObject:rwh_key(window.hwnd)];else[rwh_visible removeObject:rwh_key(window.hwnd)];
        if(publish)rwh_session_publish(r);});
}
void ready_wine_hosted_session_geometry(WineWindow*window)
{
    if(!rwh_window_session)return;OnMainThread(^{rwh_session_publish(rwh_session_record(window));});
}
uint32_t ready_wine_hosted_ui_valid(WineWindow*window,uint64_t generation,uint64_t epoch)
{
    __block uint32_t valid=0;OnMainThread(^{RWHSessionWindow*r=rwh_session_record(window);
        valid=r&&r.generation==generation&&r.initialLayoutEpoch==epoch&&r.kind==RWH_WINDOW_BITMAP&&(r.flags&RWH_WINDOW_VISIBLE)&&!(r.flags&RWH_WINDOW_TOOL)&&!r.initialLayoutPassed;});return valid;
}
void ready_wine_hosted_ui_complete(WineWindow*window,uint64_t generation,uint64_t epoch)
{
    OnMainThread(^{RWHSessionWindow*r=rwh_session_record(window);if(!r||r.generation!=generation||r.initialLayoutEpoch!=epoch)return;
        r.initialLayoutQueued=NO;
        if(r.kind==RWH_WINDOW_BITMAP&&(r.flags&RWH_WINDOW_VISIBLE)&&!(r.flags&RWH_WINDOW_TOOL)){r.initialLayoutPassed=YES;rwh_session_publish(r);}
    });
}
static uint32_t rwh_session_export_bitmap(RWHSessionWindow *record, CALayer *source, CGImageRef bitmap)
{
    id pixels = source.contents ?: (id)bitmap;
    if (!record.bitmapContext)
    {
        CALayer *root = [CALayer layer];
        root.geometryFlipped = YES;
        root.masksToBounds = YES;
        [root addSublayer:[CALayer layer]];
        record.bitmapContext = rwh_detached_context(root);
        if (!record.bitmapContext) return 0;
    }

    CALayer *root = [record.bitmapContext layer];
    CALayer *image = root.sublayers.firstObject;
    NSRect frame = record.window.wine_fractionalFrame;
    NSRect client = [record.window contentRectForFrameRect:frame];
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    root.bounds = CGRectMake(0, 0, MAX(client.size.width, frame.size.width),
                                  MAX(client.size.height, frame.size.height));
    image.frame = CGRectMake(MAX(0, NSMinX(client) - NSMinX(frame)),
                             MAX(0, NSMaxY(frame) - NSMaxY(client)),
                             client.size.width, client.size.height);
    image.contentsScale = source.contentsScale;
    image.contents = pixels;
    [CATransaction commit];
    [CATransaction flush];
    return [record.bitmapContext contextId];
}

static char rwh_dxmt_context_key;

static CAMetalLayer *rwh_dxmt_hosted_layer(NSView *view, CAMetalLayer *backing)
{
    id<RWHBitmapContext> context = objc_getAssociatedObject(view, &rwh_dxmt_context_key);
    if (context) return (CAMetalLayer *)[context layer];
    WineWindow *window = (WineWindow *)view.window;
    if (![window isKindOfClass:[WineWindow class]] || !backing.device) _exit(78);

    // Let DXMT render into the same kind of detached drawable pool as Vulkan.
    // The Wine view still tracks the HWND geometry and input.
    CAMetalLayer *layer = [CAMetalLayer layer];
    layer.device = backing.device;
    layer.pixelFormat = backing.pixelFormat;
    layer.framebufferOnly = backing.framebufferOnly;
    layer.contentsScale = backing.contentsScale;
    layer.geometryFlipped = backing.geometryFlipped;
    layer.bounds = CGRectMake(0, 0, backing.bounds.size.width, backing.bounds.size.height);
    layer.anchorPoint = CGPointZero;
    layer.drawableSize = backing.drawableSize;
    context = rwh_detached_context(layer);
    if (!context) { fprintf(stderr, "ready-hosted: DXMT detached context unavailable\n"); _exit(78); }
    objc_setAssociatedObject(view, &rwh_dxmt_context_key, context, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    rwh_prepare_metal_layer(layer);
    rwh_export(window.hwnd, layer, [context contextId]);
    return layer;
}

static void rwh_dxmt_release_layer(NSView *view)
{
    id<RWHBitmapContext> context = objc_getAssociatedObject(view, &rwh_dxmt_context_key);
    if (!context) return;
    WineWindow *window = (WineWindow *)view.window;
    if ([window isKindOfClass:[WineWindow class]])
        rwh_session_context_lost((uint64_t)(uintptr_t)window.hwnd, [context contextId]);
    [context setLayer:nil];
    objc_setAssociatedObject(view, &rwh_dxmt_context_key, nil, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}

static void rwh_session_bitmap(WineWindow *window, CGImageRef bitmap)
{
    RWHSessionWindow*r=rwh_session_record(window);if(!r||r.kind==RWH_WINDOW_METAL)return;
    [window.contentView displayIfNeeded];[window displayIfNeeded];[CATransaction flush];
    CALayer*layer=window.contentView.layer;id ctx=((id(*)(id,SEL))objc_msgSend)(layer,sel_registerName("context"));
    uint32_t cid=ctx&&!r.bitmapContext?((uint32_t(*)(id,SEL))objc_msgSend)(ctx,sel_registerName("contextId")):0;
    if (!cid)
    {
        // AppKit doesn't assign a backing context to every hidden Wine window.
        // Refresh its WineContentView layer before exporting a detached surface.
        [window.contentView updateLayer];
        cid = rwh_session_export_bitmap(r, layer, bitmap);
    }
    const char *diagnostics = getenv("RWH_GEOMETRY_DIAGNOSTICS");
    if (diagnostics && !strcmp(diagnostics, "1") && (!r.bitmapAttempted || r.context != cid))
        fprintf(stderr, "{\"type\":\"wine-bitmap-context\",\"window\":%llu,\"context\":%u,\"detached\":%s}\n",
                (unsigned long long)r.hwnd, cid, r.bitmapContext ? "true" : "false");
    r.bitmapAttempted = YES;
    if (!cid) return;
    if(r.context!=cid){r.context=cid;r.presented=NO;}r.painted=YES;rwh_session_publish(r);
}
static void rwh_session_surface(void*hwnd,CAMetalLayer*layer,uint32_t context,BOOL standalone)
{
    WineWindow*w=rwh_find((uint64_t)(uintptr_t)hwnd);RWHSessionWindow*r=rwh_session_record(w);if(!r)return;
    [r.bitmapContext setLayer:nil];r.bitmapContext=nil;
    r.kind=RWH_WINDOW_METAL;r.context=context;r.metal=layer;r.standalone=standalone;rwh_session_publish(r);
}
static void rwh_session_closed(WineWindow*window)
{
    RWHSessionWindow*r=rwh_session_record(window);if(!r)return;
    rwh_session_api->window_closed(r.hwnd,r.generation);[rwh_session_windows removeObjectForKey:rwh_key(window.hwnd)];
    [rwh_visible removeObject:rwh_key(window.hwnd)];[rwh_windows removeObjectForKey:rwh_key(window.hwnd)];
    if(rwh_primary==window){[rwh_primary release];rwh_primary=nil;rwh_primary_hwnd=0;rwh_focused=NO;}
}
static void rwh_session_context_lost(uint64_t hwnd,uint32_t context)
{
    rwh_main(^{RWHSessionWindow*r=rwh_session_windows[rwh_key((void*)(uintptr_t)hwnd)];if(!r||r.context!=context)return;
    rwh_session_api->window_closed(r.hwnd,r.generation);r.context=0;r.kind=RWH_WINDOW_BITMAP;r.metal=nil;r.presented=NO;r.painted=NO;r.published=(struct rwh_session_window){0};rwh_session_publish(r);});
}
