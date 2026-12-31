#include "ready_hosted_mouse_motion.h"
/* SPDX-License-Identifier: LGPL-2.1-or-later
 * Included by ready_hosted.m after rwh_main/rwh_find and its state declarations.
 * Wine still owns the real NSWindow, modifier bookkeeping and event queue.
 * All mutable state below belongs to Wine's Cocoa main thread. No system-wide
 * event, physical cursor warp/association, event tap or window hit test is used.
 */
#include <stdatomic.h>
#include <os/lock.h>
#ifdef RWH_WINDOW_SESSION
#define RWI_BRIDGE_CONNECTED (rwh_bridge||(rwh_window_session&&rwh_session_api))
#else
#define RWI_BRIDGE_CONNECTED rwh_bridge
#endif
@interface WineWindow (ReadyHostedInputPrivate)
- (void)postKeyEvent:(NSEvent *)event;
- (void)flagsChanged:(NSEvent *)event;
@end
@interface WineApplicationController (ReadyHostedInputCapture)
@property(retain,nonatomic) WineWindow *mouseCaptureWindow;
@end
static NSCursor*rwi_cursor_source;
static NSData*rwi_cursor_bytes;
static struct rwh_cursor_image rwi_cursor_image;
static BOOL rwi_cursor_pending;
static int rwi_send_cursor(void){
#ifdef RWH_WINDOW_SESSION
 if(rwi_cursor_pending&&rwh_window_session&&rwh_session_api&&rwh_primary_hwnd){
  rwi_cursor_image.rgba=rwi_cursor_bytes.bytes;
  if(rwh_session_cursor(rwh_primary_hwnd,&rwi_cursor_image))rwi_cursor_pending=NO;
 }
#endif
 return !rwi_cursor_pending;
}
static BOOL rwi_input_allowed=YES;
static uint64_t rwi_policy_hwnd;
static BOOL rwi_visible=YES,rwi_host_hidden,rwi_association_known,rwi_associated=YES;
static BOOL rwi_clipped,rwi_position_known,rwi_pending_warp,rwi_restore_barrier;
static CGRect rwi_clip;
static CGPoint rwi_pending_point;
static double rwi_x=.5,rwi_y=.5,rwi_dx,rwi_dy,rwi_scroll_x,rwi_scroll_y,rwi_scroll_time;
static uint64_t rwi_sequence,rwi_modifiers;
static uint32_t rwi_buttons;
static BOOL rwi_keys[256];
static _Atomic bool rwi_focus;
/* Authoritative raw-monitor-DPI client rectangles are published on Wine's GUI
 * thread only at creation/geometry changes. Cocoa never takes win_data_mutex
 * or reenters Win32 while the Windows caller may be waiting on its main loop. */
static os_unfair_lock rwi_rect_lock=OS_UNFAIR_LOCK_INIT;
static struct{uint64_t hwnd;CGRect rect;}rwi_rects[32];
static uint32_t rwi_rect_next;
void ready_wine_hosted_input_update_rect(uint64_t hwnd,CGRect rect)
{
    if(!hwnd||!isfinite(rect.origin.x)||!isfinite(rect.origin.y)||!isfinite(rect.size.width)||!isfinite(rect.size.height))return;
    os_unfair_lock_lock(&rwi_rect_lock);unsigned slot=0;
    for(;slot<32;slot++)if(rwi_rects[slot].hwnd==hwnd)break;
    if(slot==32)slot=rwi_rect_next++%32;
    rwi_rects[slot].hwnd=hwnd;rwi_rects[slot].rect=rect;os_unfair_lock_unlock(&rwi_rect_lock);
}

static CGRect rwi_rect_for_hwnd(uint64_t hwnd)
{
    CGRect known=CGRectZero;os_unfair_lock_lock(&rwi_rect_lock);
    for(unsigned i=0;i<32;i++)if(rwi_rects[i].hwnd==hwnd){known=rwi_rects[i].rect;break;}
    os_unfair_lock_unlock(&rwi_rect_lock);return known;
}
static CGRect rwi_window_rect(void)
{
    if(!rwh_primary)return CGRectZero;
    CGRect known=rwi_rect_for_hwnd(rwh_primary_hwnd);
    if(known.size.width>=1&&known.size.height>=1)return known;
    NSRect rect=[rwh_primary contentRectForFrameRect:rwh_primary.wine_fractionalFrame];
    [[WineApplicationController sharedController]flipRect:&rect];
    return cgrect_win_from_mac(NSRectToCGRect(rect));
}
static BOOL rwi_rect_valid(CGRect rect)
{
    return isfinite(rect.origin.x)&&isfinite(rect.origin.y)&&isfinite(rect.size.width)&&isfinite(rect.size.height)&&rect.size.width>=1&&rect.size.height>=1;
}
static double rwi_limit(double value,double low,double high){return fmin(high,fmax(low,value));}
static CGPoint rwi_limit_point(CGPoint point,CGRect rect)
{
    return CGPointMake(rwi_limit(point.x,CGRectGetMinX(rect),CGRectGetMaxX(rect)-1),
                       rwi_limit(point.y,CGRectGetMinY(rect),CGRectGetMaxY(rect)-1));
}
static CGPoint rwi_position(void)
{
    CGRect rect=rwi_window_rect();
    if(!rwi_rect_valid(rect))return rwi_pending_warp?rwi_pending_point:CGPointZero;
    CGPoint point=CGPointMake(rect.origin.x+rwi_x*rect.size.width,rect.origin.y+rwi_y*rect.size.height);
    point=rwi_limit_point(point,rect);if(rwi_clipped)point=rwi_limit_point(point,rwi_clip);return point;
}
static void rwi_adopt_point(CGPoint point)
{
    CGRect rect=rwi_window_rect();if(!rwi_rect_valid(rect))return;
    point=rwi_limit_point(point,rect);if(rwi_clipped)point=rwi_limit_point(point,rwi_clip);
    rwi_x=rwi_limit((point.x-rect.origin.x)/rect.size.width,0,1);
    rwi_y=rwi_limit((point.y-rect.origin.y)/rect.size.height,0,1);rwi_position_known=YES;
}
static int rwi_policy(uint32_t kind,uint32_t action,double x,double y,struct rwh_pointer_reply *reply)
{
    if(!RWI_BRIDGE_CONNECTED||!rwh_primary_hwnd)return 0;
    struct rwh_pointer_request request={sizeof(request),READY_WINE_HOSTED_ABI,kind,action,x,y};
    struct rwh_pointer_reply value={0};
    int accepted=0;
#ifdef RWH_WINDOW_SESSION
    if(rwh_window_session)accepted=rwh_session_pointer(rwh_primary_hwnd,&request,&value);else
#endif
    if(rwh_bridge&&rwh_bridge->pointer_policy)accepted=rwh_bridge->pointer_policy(rwh_primary_hwnd,&request,&value);
    if(!accepted||value.size!=sizeof(value)||value.version!=READY_WINE_HOSTED_ABI||value.error)return 0;
    if(reply)*reply=value;return 1;
}
static int rwi_send_position(void)
{
    if(!RWI_BRIDGE_CONNECTED)return 1;
    return rwi_policy(RWH_POINTER_WARP,0,rwi_x,rwi_y,NULL);
}
static int rwi_apply_policy(void)
{
    if(!RWI_BRIDGE_CONNECTED)return 1; // Record game intent before primary surface admission.
    if(rwi_policy_hwnd!=rwh_primary_hwnd){rwi_policy_hwnd=rwh_primary_hwnd;rwi_association_known=NO;rwi_cursor_pending=rwi_cursor_bytes!=nil;}
    (void)rwi_send_cursor();
    BOOL associated=!rwi_clipped;
    if(!rwi_association_known||associated!=rwi_associated)
    {
        struct rwh_pointer_reply reply;
        if(!rwi_policy(RWH_POINTER_ASSOCIATE,associated,0,0,&reply))return 0;
        rwi_association_known=YES;rwi_associated=associated;rwi_host_hidden=reply.hide_count>0;
        if(!rwi_position_known){rwi_x=reply.x;rwi_y=reply.y;rwi_position_known=YES;}
    }
    if(rwi_visible==rwi_host_hidden)
    {
        if(!rwi_policy(RWH_POINTER_CURSOR,rwi_visible?RWH_CURSOR_SHOW:RWH_CURSOR_HIDE,0,0,NULL))return 0;
        rwi_host_hidden=!rwi_visible;
    }
    if(rwi_pending_warp)
    {
        rwi_adopt_point(rwi_pending_point);
        if(!rwi_send_position())return 0;rwi_pending_warp=NO;
    }
    return 1;
}
static void rwh_input_bridge_ready(void)
{
    rwi_association_known=NO;rwi_cursor_pending=rwi_cursor_bytes!=nil;
    (void)rwi_apply_policy(); // Focus can legitimately be elsewhere during loading; retry on gain.
}
bool ready_wine_hosted_input_enabled(void){return rwh_managed;}
int ready_wine_hosted_input_get_cursor(CGPoint *point)
{
    if(!point)return 0;
    rwh_main(^{*point=rwi_position();});return 1;
}
int ready_wine_hosted_input_set_cursor(CGPoint point)
{
    if(!isfinite(point.x)||!isfinite(point.y))return 0;
    __block int result=1;
    rwh_main(^{
        if(!RWI_BRIDGE_CONNECTED){rwi_pending_point=point;rwi_pending_warp=YES;return;}
        // Wine updates its server cursor BEFORE calling this driver. Return2
        // asks the PE-facing driver boundary to restore that cached point too.
        if(!rwh_focused||!rwi_input_allowed){result=2;return;}
        CGRect rect=rwi_window_rect();if(!rwi_rect_valid(rect)){result=0;return;}
        BOOL center=fabs(point.x-CGRectGetMidX(rect))<=1&&fabs(point.y-CGRectGetMidY(rect))<=1;
        // Win32 WM_SETFOCUS can recenter after its queued Cocoa focus event.
        // Preserve the pre-overlay position until real motion, not the zero-
        // delta host synchronization packet. Non-center explicit warps remain.
        if(rwi_restore_barrier&&center){result=2;return;}
        rwi_restore_barrier=NO;rwi_adopt_point(point);rwi_dx=rwi_dy=0;
        result=rwi_send_position();CGPoint actual=rwi_position();
        if(result)[rwh_primary.queue resetMouseEventPositions:cgpoint_mac_from_win(actual)];
        if(result&&(fabs(actual.x-point.x)>.001||fabs(actual.y-point.y)>.001))result=2;
    });return result;
}
void ready_wine_hosted_input_cursor_shape(NSCursor*cursor)
{
    rwh_main(^{
        if(cursor==rwi_cursor_source)return;
        [rwi_cursor_source release];rwi_cursor_source=[cursor retain];
        if(!cursor)return;
        NSSize size=cursor.image.size;NSPoint hot=cursor.hotSpot;NSRect rect=NSMakeRect(0,0,size.width,size.height);
        if(!isfinite(size.width)||!isfinite(size.height)||size.width<=0||size.height<=0||size.width>256||size.height>256||!isfinite(hot.x)||!isfinite(hot.y)||hot.x<0||hot.y<0||hot.x>=size.width||hot.y>=size.height)return;
        CGImageRef image=[cursor.image CGImageForProposedRect:&rect context:nil hints:nil];if(!image)return;
        size_t width=CGImageGetWidth(image),height=CGImageGetHeight(image);if(!width||!height||width>256||height>256)return;
        NSMutableData*bytes=[NSMutableData dataWithLength:width*height*4];CGColorSpaceRef color=CGColorSpaceCreateDeviceRGB();
        CGContextRef context=CGBitmapContextCreate(bytes.mutableBytes,width,height,8,width*4,color,kCGImageAlphaPremultipliedLast|kCGBitmapByteOrder32Big);CGColorSpaceRelease(color);if(!context)return;
        CGContextDrawImage(context,CGRectMake(0,0,width,height),image);CGContextRelease(context);
        [rwi_cursor_bytes release];rwi_cursor_bytes=[bytes copy];
        rwi_cursor_image=(struct rwh_cursor_image){sizeof(rwi_cursor_image),READY_WINE_HOSTED_ABI,(uint32_t)width,(uint32_t)height,size.width,size.height,hot.x,hot.y,NULL};
        rwi_cursor_pending=YES;(void)rwi_send_cursor();
    });
}
void ready_wine_hosted_input_cursor_visible(int visible)
{
    rwh_main(^{rwi_visible=visible!=0;(void)rwi_apply_policy();});
}
static BOOL rwi_covers_desktop(CGRect rect)
{
    if(CGRectIsInfinite(rect))return YES;
    WineApplicationController *controller=[WineApplicationController sharedController];
    for(NSScreen *screen in NSScreen.screens)
    {
        NSRect frame=screen.frame;[controller flipRect:&frame];
        if(!CGRectContainsRect(rect,cgrect_win_from_mac(NSRectToCGRect(frame))))return NO;
    }
    return NSScreen.screens.count>0;
}
int ready_wine_hosted_input_clip(CGRect rect)
{
    if(!CGRectIsInfinite(rect)&&!rwi_rect_valid(rect))return 0;
    __block int result=1;
    rwh_main(^{
        rwi_clipped=!rwi_covers_desktop(rect);rwi_clip=rect;rwi_dx=rwi_dy=0;
        if(rwi_position_known)rwi_adopt_point(rwi_position());
        result=rwi_apply_policy();
        if(result&&rwh_bridge&&rwi_position_known)result=rwi_send_position();
    });return result;
}
int ready_wine_hosted_input_is_clipping(void)
{
    __block int result=0;rwh_main(^{result=rwi_clipped;});return result;
}
static NSEvent *rwi_key_event(const struct rwh_input *input,NSEventType type,uint64_t modifiers)
{
    NSString *characters=[[[NSString alloc]initWithBytes:input->characters length:input->characters_length encoding:NSUTF8StringEncoding]autorelease];
    return [NSEvent keyEventWithType:type location:NSZeroPoint modifierFlags:modifiers timestamp:input->timestamp
        windowNumber:rwh_primary.windowNumber context:nil characters:characters?:@"" charactersIgnoringModifiers:characters?:@""
        isARepeat:input->repeat!=0 keyCode:(unsigned short)input->key_code];
}
static void rwi_post(WineWindow *window,macdrv_event *event)
{
    if(event){[window.queue postEvent:event];macdrv_release_event(event);}
}
static void rwi_release_held(WineWindow *window,const struct rwh_input *input)
{
    struct rwh_input release=*input;release.characters_length=0;release.repeat=0;
    // Caps Lock is a latched desktop state, not a held modifier.
    uint64_t retained=rwi_modifiers&NSEventModifierFlagCapsLock;
    [window flagsChanged:rwi_key_event(&release,NSEventTypeFlagsChanged,retained)];
    for(unsigned key=0;key<256;key++)if(rwi_keys[key])
    {
        release.key_code=key;[window postKeyEvent:rwi_key_event(&release,NSEventTypeKeyUp,retained)];rwi_keys[key]=NO;
    }
    CGPoint point=rwi_position();unsigned long ticks=[[WineApplicationController sharedController]ticksForEventTime:input->timestamp];
    for(unsigned button=0;button<32;button++)if(rwi_buttons&(1u<<button))
    {
        macdrv_event *event=macdrv_create_event(MOUSE_BUTTON,window);event->mouse_button.button=button;event->mouse_button.pressed=FALSE;
        event->mouse_button.x=point.x;event->mouse_button.y=point.y;event->mouse_button.time_ms=ticks;rwi_post(window,event);
    }
    WineApplicationController *controller=[WineApplicationController sharedController];
    if(controller.mouseCaptureWindow==window)
    {
        rwi_post(window,macdrv_create_event(RELEASE_CAPTURE,window));controller.mouseCaptureWindow=nil;
    }
    rwi_buttons=0;rwi_modifiers=retained;rwi_dx=rwi_dy=rwi_scroll_x=rwi_scroll_y=0;
}
static BOOL rwi_valid_input(const struct rwh_input *input)
{
    return input&&input->size==sizeof(*input)&&input->version==READY_WINE_HOSTED_ABI&&input->sequence&&
        input->type>=RWH_KEY_DOWN&&input->type<=RWH_FOCUS&&input->key_code<256&&input->button<32&&input->characters_length<=sizeof(input->characters)&&
        isfinite(input->timestamp)&&isfinite(input->x)&&isfinite(input->y)&&input->x>=0&&input->x<=1&&input->y>=0&&input->y<=1&&
        isfinite(input->delta_x)&&isfinite(input->delta_y)&&fabs(input->delta_x)<1e6&&fabs(input->delta_y)<1e6&&
        isfinite(input->scroll_x)&&isfinite(input->scroll_y)&&fabs(input->scroll_x)<1e6&&fabs(input->scroll_y)<1e6;
}
static int rwh_deliver_input(uint64_t hwnd,const struct rwh_input *input,void *user)
{
    (void)user;if(hwnd!=rwh_primary_hwnd||!rwi_valid_input(input))return 0;
    struct rwh_input value=*input;__block int result=1;
    rwh_main(^{
        WineWindow *window=rwh_find(hwnd);if(!window||window!=rwh_primary||value.sequence<=rwi_sequence){result=0;return;}
        rwi_sequence=value.sequence;
        WineApplicationController *controller=[WineApplicationController sharedController];
        if(value.type==RWH_FOCUS)
        {
            if(value.key_code==2){rwi_release_held(window,&value);if(value.flags&RWH_INPUT_HOLD)rwi_input_allowed=NO;return;}
            if(value.key_code==3){rwi_input_allowed=YES;if(value.button==1)rwi_restore_barrier=YES;(void)rwi_apply_policy();return;}
            if(!value.key_code)
            {
                rwi_release_held(window,&value);rwi_input_allowed=NO;rwh_focused=NO;atomic_store(&rwi_focus,false);
                rwi_post(window,macdrv_create_event(WINDOW_LOST_FOCUS,window));
            }
            else
            {
                rwh_focused=YES;rwi_input_allowed=!(value.flags&RWH_INPUT_HOLD);atomic_store(&rwi_focus,true);rwi_restore_barrier=value.button==1;
                [controller windowGotFocus:window];
                (void)rwi_apply_policy(); // A racing focus loss retains intent without killing the game.
            }
            return;
        }
        if(!rwh_focused||!rwi_input_allowed)return;
        if(value.type==RWH_KEY_DOWN||value.type==RWH_KEY_UP)
        {
            rwi_modifiers=value.modifiers;rwi_keys[value.key_code]=value.type==RWH_KEY_DOWN;
            [window postKeyEvent:rwi_key_event(&value,value.type==RWH_KEY_DOWN?NSEventTypeKeyDown:NSEventTypeKeyUp,value.modifiers)];return;
        }
        if(value.type==RWH_FLAGS)
        {
            rwi_modifiers=value.modifiers;[window flagsChanged:rwi_key_event(&value,NSEventTypeFlagsChanged,value.modifiers)];return;
        }
        BOOL positionSync=value.type==RWH_MOUSE_MOVE&&fabs(value.delta_x)+fabs(value.delta_y)<.000001;
        if(!positionSync&&value.modifiers!=rwi_modifiers)
        {
            rwi_modifiers=value.modifiers;[window flagsChanged:rwi_key_event(&value,NSEventTypeFlagsChanged,value.modifiers)];
        }
        if(positionSync||!(value.flags&RWH_INPUT_RELATIVE))
        {
            rwi_x=value.x;rwi_y=value.y;rwi_position_known=YES;rwi_adopt_point(rwi_position());
        }
        CGRect rect=rwi_window_rect();if(!rwi_rect_valid(rect)){result=0;return;}
        unsigned long ticks=[controller ticksForEventTime:value.timestamp];macdrv_event *event=NULL;
        if(value.type==RWH_MOUSE_MOVE)
        {
            BOOL realMotion=fabs(value.delta_x)+fabs(value.delta_y)>.000001;
            if(realMotion)rwi_restore_barrier=NO;
            double scale=retina_on?2:1;double previousX=rwi_x,previousY=rwi_y;CGPoint before=rwi_position(),candidate=before;
            BOOL relative=(value.flags&RWH_INPUT_RELATIVE)!=0;
            if(relative){candidate.x+=value.delta_x*scale;candidate.y+=value.delta_y*scale;rwi_adopt_point(candidate);}
            else{rwi_x=value.x;rwi_y=value.y;rwi_position_known=YES;rwi_adopt_point(rwi_position());}
            CGPoint point=rwi_position();RWHMouseMotion packet=rwh_mouse_motion(relative,point.x,point.y,value.delta_x,value.delta_y,scale,&rwi_dx,&rwi_dy);
            event=macdrv_create_event(packet.relative?MOUSE_MOVED_RELATIVE:MOUSE_MOVED_ABSOLUTE,window);
            event->mouse_moved.x=packet.x;event->mouse_moved.y=packet.y;
            event->mouse_moved.drag=rwi_buttons!=0;event->mouse_moved.time_ms=ticks;
            // Publish only changed virtual position. This never physically warps
            // and keeps Ready's overlay position snapshot coherent with clipping.
            if(relative&&(fabs(rwi_x-previousX)>.00000001||fabs(rwi_y-previousY)>.00000001)&&!rwi_send_position())result=0;
            if(relative&&!event->mouse_moved.x&&!event->mouse_moved.y){macdrv_release_event(event);event=NULL;}
        }
        else if(value.type==RWH_MOUSE_DOWN||value.type==RWH_MOUSE_UP)
        {
            CGPoint point=rwi_position();event=macdrv_create_event(MOUSE_BUTTON,window);
            if(value.type==RWH_MOUSE_DOWN)rwi_buttons|=1u<<value.button;else rwi_buttons&=~(1u<<value.button);
            event->mouse_button.button=value.button;event->mouse_button.pressed=value.type==RWH_MOUSE_DOWN;
            event->mouse_button.x=point.x;event->mouse_button.y=point.y;event->mouse_button.time_ms=ticks;
        }
        else if(value.type==RWH_SCROLL)
        {
            CGPoint point=rwi_position();double x=value.scroll_precise?value.scroll_point_x:10*value.scroll_x;
            double y=value.scroll_precise?value.scroll_point_y:10*value.scroll_y;
            if(value.scroll_precise&&!x)x=value.scroll_x;if(value.scroll_precise&&!y)y=value.scroll_y;
            x*=-6;y*=6;event=macdrv_create_event(MOUSE_SCROLL,window);
            event->mouse_scroll.x=point.x;event->mouse_scroll.y=point.y;event->mouse_scroll.time_ms=ticks;
            if(use_precise_scrolling)
            {
                event->mouse_scroll.x_scroll=x;event->mouse_scroll.y_scroll=y;
                if(!value.scroll_precise){if(x&&fabs(x)<120)event->mouse_scroll.x_scroll=x>0?120:-120;if(y&&fabs(y)<120)event->mouse_scroll.y_scroll=y>0?120:-120;}
            }
            else
            {
                if(value.timestamp-rwi_scroll_time>1)rwi_scroll_x=rwi_scroll_y=0;
                if(rwi_scroll_x*x>0)rwi_scroll_x=0;if(rwi_scroll_y*y>0)rwi_scroll_y=0;
                rwi_scroll_time=value.timestamp;rwi_scroll_x+=x;rwi_scroll_y+=y;
                if(rwi_scroll_x*x>0)event->mouse_scroll.x_scroll=copysign(120*ceil(fabs(rwi_scroll_x)/120),x);
                if(rwi_scroll_y*y>0)event->mouse_scroll.y_scroll=copysign(120*ceil(fabs(rwi_scroll_y)/120),y);
                rwi_scroll_x-=event->mouse_scroll.x_scroll;rwi_scroll_y-=event->mouse_scroll.y_scroll;
            }
            if(!event->mouse_scroll.x_scroll&&!event->mouse_scroll.y_scroll){macdrv_release_event(event);event=NULL;}
        }
        rwi_post(window,event);
    });return result;
}
