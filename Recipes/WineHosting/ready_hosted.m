/* SPDX-License-Identifier: LGPL-2.1-or-later
 * Included by the copied Wine cocoa_window.m. Windowed Vulkan prototype.
 * Real WineWindow and WineEventQueue are retained; no window surrogate.
 */
#include "ready_wine_hosted.h"
#include <unistd.h>
#include <libproc.h>
#include <sys/stat.h>
#include <limits.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <math.h>
@interface WineWindow (ReadyHostedPrivate)
- (void *)hwnd;
- (void)setFrameAndWineFrame:(NSRect)frame;
- (void)postWindowFrameChanged:(NSRect)frame fullscreen:(BOOL)full resizing:(BOOL)resizing skipSizeMove:(BOOL)skip;
- (BOOL)disabled;
@end
static void rwh_main(dispatch_block_t block) { if (pthread_main_np()) block(); else OnMainThread(block); }
static BOOL rwh_enabled, rwh_managed,rwh_external_frame_output;
static id rwh_activity;
static uint32_t rwh_windows_pid;
static uint16_t rwh_pe[32768];
static NSMutableDictionary *rwh_windows;
static NSMutableSet *rwh_visible;
static WineWindow *rwh_primary;
static uint64_t rwh_primary_hwnd;
static const struct rwh_bridge_v1 *rwh_bridge;
static void *rwh_bridge_handle;
#ifdef RWH_WINDOW_SESSION
static BOOL rwh_window_session;
static const struct rwh_window_session_v1*rwh_session_api;
static void rwh_session_register(WineWindow*,void*);
static void rwh_session_visibility(WineWindow*,BOOL);
static void rwh_session_surface(void*,CAMetalLayer*,uint32_t,BOOL);
static void rwh_session_bitmap(WineWindow*,CGImageRef);
static void rwh_session_closed(WineWindow*);
static void rwh_session_context_lost(uint64_t,uint32_t);
static int rwh_session_cursor(uint64_t,const struct rwh_cursor_image*);
static int rwh_session_pointer(uint64_t,const struct rwh_pointer_request*,struct rwh_pointer_reply*);
static BOOL rwh_session_can_focus(WineWindow*);
static const struct rwh_window_session_v1*rwh_session_table(void){
 const char*path=getenv("READY_WINE_HOSTED_BRIDGE");if(!path||path[0]!='/')return NULL;
 if(!rwh_bridge_handle)rwh_bridge_handle=dlopen(path,RTLD_NOW|RTLD_LOCAL);
 rwh_window_session_entry entry=rwh_bridge_handle?(rwh_window_session_entry)dlsym(rwh_bridge_handle,RWH_WINDOW_SESSION_ENTRY):NULL;
 const struct rwh_window_session_v1*api=entry?entry():NULL;
 return api&&api->size>=offsetof(struct rwh_window_session_v1,window_title)&&api->version==RWH_WINDOW_SESSION_ABI?api:NULL;
}
#endif
static void rwh_prepare_metal_layer(CAMetalLayer *layer)
{
    if (!rwh_enabled || !layer) return;
#ifdef RWH_WINDOW_SESSION
    if(rwh_window_session){const struct rwh_window_session_v1*api=rwh_session_table();if(!api||!api->prepare_layer(layer))_exit(78);return;}
#endif
    const char *path=getenv("READY_WINE_HOSTED_BRIDGE");
    if (!path || path[0]!='/') _exit(78);
    if (!rwh_bridge_handle) rwh_bridge_handle=dlopen(path,RTLD_NOW|RTLD_LOCAL);
    rwh_bridge_entry entry=rwh_bridge_handle?(rwh_bridge_entry)dlsym(rwh_bridge_handle,READY_WINE_HOSTED_ENTRY):NULL;
    const struct rwh_bridge_v1 *api=entry?entry():NULL;
    if (!api || api->version!=READY_WINE_HOSTED_ABI || api->size<sizeof(*api) || !api->prepare_layer || !api->prepare_layer(layer)) _exit(78);
}
static BOOL rwh_focused;
#include "ready_hosted_geometry.m"
static BOOL rwh_can_focus(WineWindow *window)
{
    /* Before admission Wine may establish its logical initial focus. Once the
     * bridge exists, only Ready's authenticated focus messages may regain it. */
#ifdef RWH_WINDOW_SESSION
    if(rwh_window_session)return rwh_enabled && rwh_session_can_focus(window);
#endif
    return rwh_enabled && (!rwh_bridge || (window==rwh_primary && rwh_focused));
}

void ready_wine_hosted_configure(unsigned int enabled, unsigned int pid, const unsigned short *pe
#ifdef RWH_WINDOW_SESSION
 ,const unsigned short*job_name
#endif
 )
{
    const char *requested=getenv("READY_WINE_HOSTED"), *service=getenv("READY_HOSTED_GAME_SERVICE"),
        *nonce=getenv("READY_HOSTED_GAME_NONCE"), *transport=getenv("READY_HOSTED_GAME_TRANSPORT"),
        *prefix=getenv("WINEPREFIX");
    char canonical[PATH_MAX]; struct stat status;
    BOOL valid_nonce=nonce && strnlen(nonce,65)==64;
    if (valid_nonce) for (unsigned i=0;i<64;i++) if (!((nonce[i]>='0'&&nonce[i]<='9')||(nonce[i]>='a'&&nonce[i]<='f')||(nonce[i]>='A'&&nonce[i]<='F'))) { valid_nonce=NO; break; }
    rwh_managed=requested && !strcmp(requested,"1") && service &&
        !strncmp(service,"local.ready.hostedgame.",23) && strnlen(service,257)>23 && strnlen(service,257)<=256 && valid_nonce &&
        transport && !strcmp(transport,"remote-layer") && prefix && prefix[0]=='/' &&
        realpath(prefix,canonical) && !stat(canonical,&status) && S_ISDIR(status.st_mode) &&
        status.st_uid==geteuid() && !(status.st_mode&0022);
    if (requested && !strcmp(requested,"1") && !rwh_managed) { fprintf(stderr,"ready-hosted: invalid managed session scope\n"); _exit(78); }
    rwh_enabled = enabled == 1 && rwh_managed;
#ifdef RWH_WINDOW_SESSION
    const char*session=getenv("READY_WINE_HOSTED_WINDOWS");
    rwh_window_session=session&&!strcmp(session,"1")&&rwh_managed&&enabled==2;
    if(rwh_window_session)rwh_enabled=YES;
    extern void ready_wine_hosted_set_job_name(const unsigned short*);
    ready_wine_hosted_set_job_name(job_name);
#endif
    const char*external=getenv("READY_APPLE_EXTERNAL_OUTPUT");BOOL external_requested=external&&!strcmp(external,"1"),external_session=NO;
#ifdef RWH_WINDOW_SESSION
    external_session=rwh_window_session;
#endif
    rwh_external_frame_output=external_requested&&rwh_enabled&&external_session;
    if(external_requested&&!rwh_external_frame_output){fprintf(stderr,"ready-hosted: external frame output requires authenticated window-session mode\n");_exit(78);}
    Dl_info info={0}; dladdr((void *)ready_wine_hosted_configure,&info);
    fprintf(stderr,"ready-hosted: adapter=%s gate=%u nativePID=%d windowsPID=%u managed=%u\n",info.dli_fname ? info.dli_fname : "unknown",enabled,getpid(),pid,(unsigned)rwh_managed);
    char native_path[PROC_PIDPATHINFO_MAXSIZE]={0}; proc_pidpath(getpid(),native_path,sizeof(native_path));
    fprintf(stderr,"ready-hosted: executable=%s\n",native_path);
    rwh_windows_pid = pid;
    if (rwh_enabled) memcpy(rwh_pe, pe, sizeof(rwh_pe));
}
bool ready_wine_hosted_enabled(void) { return rwh_enabled; }
bool ready_wine_hosted_managed(void) { return rwh_managed; }
bool ready_wine_hosted_external_frame_output(void) { return rwh_external_frame_output; }
bool ready_wine_hosted_window_session(void) {
#ifdef RWH_WINDOW_SESSION
 return rwh_window_session;
#else
 return false;
#endif
}
void ready_wine_hosted_keep_awake(void)
{
    /* Normal Wine does this while becoming foreground. Hosting deliberately
     * avoids that transition, but must preserve the same App Nap policy. */
    if (rwh_enabled && !enable_app_nap && !rwh_activity)
        rwh_activity=[[[NSProcessInfo processInfo] beginActivityWithOptions:NSActivityUserInitiatedAllowingIdleSystemSleep reason:@"Rendering hosted Windows program"] retain];
}
static NSValue *rwh_key(void *hwnd) { return [NSValue valueWithPointer:hwnd]; }
static WineWindow *rwh_find(uint64_t hwnd)
{
    return (WineWindow *)[[rwh_windows objectForKey:rwh_key((void *)(uintptr_t)hwnd)] pointerValue];
}
static void rwh_register(WineWindow *window, void *hwnd)
{
    if (!rwh_managed) return;
    if (!rwh_windows) { rwh_windows = [NSMutableDictionary new]; rwh_visible = [NSMutableSet new]; }
    [rwh_windows setObject:[NSValue valueWithPointer:window] forKey:rwh_key(hwnd)];
#ifdef RWH_WINDOW_SESSION
    if(rwh_window_session)rwh_session_register(window,hwnd);
#endif
}
static void rwh_visibility(WineWindow *window, void *hwnd, BOOL visible)
{
#ifdef RWH_WINDOW_SESSION
    if(rwh_window_session){rwh_session_visibility(window,visible);return;}
#endif
    if (visible) [rwh_visible addObject:rwh_key(hwnd)];
    else [rwh_visible removeObject:rwh_key(hwnd)];
    if (rwh_bridge && (uint64_t)(uintptr_t)hwnd == rwh_primary_hwnd)
        rwh_bridge->window_visibility(rwh_primary_hwnd, visible);
}
static int rwh_input(uint64_t hwnd, const struct rwh_input *input, void *user)
{
    if (!input || input->size < sizeof(*input) || input->version != READY_WINE_HOSTED_ABI || hwnd != rwh_primary_hwnd) return 0;
    struct rwh_input value = *input;
    rwh_main(^{
        WineWindow *window = rwh_find(hwnd);
        if (!window || window != rwh_primary) return;
        WineApplicationController *controller = [WineApplicationController sharedController];
        NSRect content = [window contentRectForFrameRect:window.wine_fractionalFrame];
        [controller flipRect:&content];
        CGRect rect = cgrect_win_from_mac(NSRectToCGRect(content));
        int x = rect.origin.x + value.x * rect.size.width;
        int y = rect.origin.y + value.y * rect.size.height;
        unsigned long ticks = [controller ticksForEventTime:value.timestamp];
        macdrv_event *event = NULL;
        switch (value.type)
        {
        case RWH_KEY_DOWN: case RWH_KEY_UP:
            event = macdrv_create_event(value.type == RWH_KEY_DOWN ? KEY_PRESS : KEY_RELEASE, window);
            event->key.keycode = value.key_code; event->key.modifiers = value.modifiers; event->key.time_ms = ticks;
            break;
        case RWH_MOUSE_MOVE:
            event = macdrv_create_event((value.flags & RWH_INPUT_RELATIVE) ? MOUSE_MOVED_RELATIVE : MOUSE_MOVED_ABSOLUTE, window);
            event->mouse_moved.x = (value.flags & RWH_INPUT_RELATIVE) ? llround(value.delta_x * (retina_on ? 2 : 1)) : x;
            event->mouse_moved.y = (value.flags & RWH_INPUT_RELATIVE) ? llround(value.delta_y * (retina_on ? 2 : 1)) : y;
            event->mouse_moved.drag = !!(value.flags & RWH_INPUT_DRAG); event->mouse_moved.time_ms = ticks;
            break;
        case RWH_MOUSE_DOWN: case RWH_MOUSE_UP:
            event = macdrv_create_event(MOUSE_BUTTON, window);
            event->mouse_button.button = value.button; event->mouse_button.pressed = value.type == RWH_MOUSE_DOWN;
            event->mouse_button.x=x; event->mouse_button.y=y; event->mouse_button.time_ms=ticks;
            break;
        case RWH_SCROLL:
            event = macdrv_create_event(MOUSE_SCROLL, window);
            event->mouse_scroll.x=x; event->mouse_scroll.y=y; event->mouse_scroll.time_ms=ticks;
            event->mouse_scroll.x_scroll=llround(-6 * (value.scroll_precise ? value.scroll_point_x : 10 * value.scroll_x));
            event->mouse_scroll.y_scroll=llround(6 * (value.scroll_precise ? value.scroll_point_y : 10 * value.scroll_y));
            break;
        case RWH_FOCUS:
            rwh_focused=value.key_code != 0;
            if (rwh_focused) [controller windowGotFocus:window];
            else event=macdrv_create_event(WINDOW_LOST_FOCUS, window);
            break;
        default: break;
        }
        if (event) { [window.queue postEvent:event]; macdrv_release_event(event); }
    });
    return 1;
}
static int rwh_geometry(uint64_t hwnd, const struct rwh_geometry *geometry, void *user)
{
    if (!geometry || geometry->size < sizeof(*geometry) || hwnd != rwh_primary_hwnd ||
        !isfinite(geometry->width) || !isfinite(geometry->height) || geometry->width < 1 || geometry->height < 1) return 0;
    struct rwh_geometry value=*geometry;
    fprintf(stderr,"{\"type\":\"wine-host-geometry-callback\",\"window\":%llu,\"width\":%.17g,\"height\":%.17g}\n",(unsigned long long)hwnd,value.width,value.height);
    rwh_main(^{
        WineWindow *window=rwh_find(hwnd);
        if (!window || window != rwh_primary) return;
        NSRect frame=[window contentRectForFrameRect:window.wine_fractionalFrame];
        frame.size=NSMakeSize(value.width,value.height);
        [window setFrameAndWineFrame:[window frameRectForContentRect:frame]];
        [window postWindowFrameChanged:window.wine_fractionalFrame fullscreen:NO resizing:NO skipSizeMove:NO];
        rwh_standalone_geometry_apply(CGSizeMake(value.width,value.height));
    });
    return 1;
}
static void rwh_export_attempt(void *hwnd, CAMetalLayer *layer, uint32_t context, unsigned int attempt, BOOL standalone)
{
    if (!rwh_enabled || !context || !layer) return;
    rwh_main(^{
        if (!layer.device || layer.drawableSize.width < 1 || layer.drawableSize.height < 1)
        {
            if (attempt < 100) dispatch_after(dispatch_time(DISPATCH_TIME_NOW,10*NSEC_PER_MSEC),dispatch_get_main_queue(),^{ rwh_export_attempt(hwnd,layer,context,attempt+1,standalone); });
            else { fprintf(stderr,"ready-hosted: unconfigured layer timeout\n"); _exit(78); }
            return;
        }
        WineWindow *window=rwh_find((uint64_t)(uintptr_t)hwnd);
        if (!window) { fprintf(stderr,"ready-hosted: reject foreign renderer HWND\n"); return; }
#ifdef RWH_WINDOW_SESSION
        if(rwh_window_session){rwh_session_surface(hwnd,layer,context,standalone);return;}
#endif
        if (rwh_primary_hwnd && rwh_primary_hwnd != (uint64_t)(uintptr_t)hwnd) { fprintf(stderr,"ready-hosted: reject second renderer HWND\n"); return; }
        if (standalone) rwh_standalone_geometry_register(layer);
        if (!rwh_bridge)
        {
            const char *path=getenv("READY_WINE_HOSTED_BRIDGE");
            if (!path || path[0]!='/') _exit(78);
            if (!rwh_bridge_handle) rwh_bridge_handle=dlopen(path,RTLD_NOW|RTLD_LOCAL);
            rwh_bridge_entry entry=rwh_bridge_handle ? (rwh_bridge_entry)dlsym(rwh_bridge_handle,READY_WINE_HOSTED_ENTRY) : NULL;
            const struct rwh_bridge_v1 *api=entry ? entry() : NULL;
            if (!api || api->version!=READY_WINE_HOSTED_ABI || api->size<sizeof(*api)) { fprintf(stderr,"ready-hosted: bridge ABI rejected\n"); _exit(78); }
            struct rwh_process_info process={sizeof(process),READY_WINE_HOSTED_ABI,rwh_windows_pid,getpid(),(uint64_t)(uintptr_t)hwnd,rwh_pe,0,0};
            while (process.pe_image_chars<32767 && rwh_pe[process.pe_image_chars]) process.pe_image_chars++;
            struct rwh_driver_callbacks callbacks={sizeof(callbacks),READY_WINE_HOSTED_ABI,rwh_input,rwh_geometry};
            rwh_primary_hwnd=process.primary_hwnd; rwh_primary=[window retain];
            if (!api->initialize(&process,&callbacks,NULL)) { fprintf(stderr,"ready-hosted: bridge initialize rejected\n"); rwh_primary_hwnd=0; [rwh_primary release]; rwh_primary=nil; _exit(78); }
            rwh_bridge=api;
            NSRect frame=[window contentRectForFrameRect:window.wine_fractionalFrame];
            struct rwh_window_info info={sizeof(info),READY_WINE_HOSTED_ABI,rwh_primary_hwnd,window,frame.origin.x,frame.origin.y,frame.size.width,frame.size.height};
            if (!api->window_created(&info)) _exit(78);
        }
        struct rwh_surface_info surface={0};
        surface.size=sizeof(surface); surface.version=READY_WINE_HOSTED_ABI; surface.hwnd=rwh_primary_hwnd;
        surface.context_id=context; surface.pixel_format=layer.pixelFormat; surface.metal_layer=layer;
        surface.device_registry_id=[layer.device registryID];
        surface.pixel_width=layer.drawableSize.width; surface.pixel_height=layer.drawableSize.height;
        surface.display_sync_enabled=layer.displaySyncEnabled; surface.logical_width=layer.bounds.size.width;
        surface.logical_height=layer.bounds.size.height; surface.contents_scale=layer.contentsScale;
        if (!rwh_bridge->context_created(&surface)) { fprintf(stderr,"ready-hosted: context rejected\n"); _exit(78); }
    });
}

static void rwh_export(void *hwnd, CAMetalLayer *layer, uint32_t context)
{
    dispatch_async(dispatch_get_main_queue(),^{ rwh_export_attempt(hwnd,layer,context,0,YES); });
}

/* Export the original AppKit context; never detach/reparent any backing layer. */
static void rwh_export_existing_view(NSView *view, CAMetalLayer *layer, unsigned int attempt)
{
    NSWindow *window=view.window;
    id context=((id(*)(id,SEL))objc_msgSend)(layer,sel_registerName("context"));
    uint32_t context_id=context ? ((uint32_t(*)(id,SEL))objc_msgSend)(context,sel_registerName("contextId")) : 0;
    if (!window || !context_id)
    {
        [window displayIfNeeded]; [CATransaction flush];
        if (attempt<100) dispatch_after(dispatch_time(DISPATCH_TIME_NOW,10*NSEC_PER_MSEC),dispatch_get_main_queue(),^{rwh_export_existing_view(view,layer,attempt+1);});
        else { fprintf(stderr,"ready-hosted: original AppKit context unavailable window=%s\n",object_getClassName(window)); _exit(78); }
        return;
    }
    if (![window isKindOfClass:[WineWindow class]]) _exit(78);
    fprintf(stderr,"ready-hosted: DXMT existing AppKit context=%u class=%s delegate=%s superlayer=%s\n",context_id,object_getClassName(window),object_getClassName(layer.delegate),object_getClassName(layer.superlayer));
    /* AppKit owns this view-backed layer geometry; never apply standalone bounds. */
    rwh_export_attempt(((WineWindow *)window).hwnd,layer,context_id,0,NO);
}
#ifdef RWH_WINDOW_SESSION
#include "ready_window_session.m"
#endif
