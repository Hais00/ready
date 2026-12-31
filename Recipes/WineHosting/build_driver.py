#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Build isolated patched winemac artifacts for pinned Wine11.20/WineCX11.19.
Original source/build/provider files are read-only inputs. No make build executes.
"""
import argparse, difflib, hashlib, json, os, pathlib, shlex, shutil, subprocess, runpy
HERE=pathlib.Path(__file__).resolve().parent

def replace(s,a,b):
    if s.count(a)!=1: raise RuntimeError('Wine ABI anchor changed: '+a[:90])
    return s.replace(a,b)
def sha(p): return hashlib.sha256(p.read_bytes()).hexdigest()
def main():
    p=argparse.ArgumentParser();p.add_argument('--source',type=pathlib.Path,required=True);p.add_argument('--build',type=pathlib.Path,required=True);p.add_argument('--output',type=pathlib.Path,required=True);p.add_argument('--runtime',type=pathlib.Path,required=True);p.add_argument('--dxmt',action='store_true');p.add_argument('--winecx',action='store_true');p.add_argument('--metal-context',choices=['existing'],default='existing');p.add_argument('--input-module-dir',type=pathlib.Path);p.add_argument('--window-session',action='store_true');p.add_argument('--generate-only',action='store_true');args=p.parse_args()
    source=args.source.resolve();build=args.build.resolve();out=args.output.resolve()
    if out.exists():raise RuntimeError('output must be new (immutable artifacts)')
    copied=out/'source';copied.mkdir(parents=True);objects=out/'objects';objects.mkdir()
    driver=source/'dlls/winemac.drv'
    for f in driver.glob('*.h'):shutil.copy2(f,copied/f.name)
    for f in ('ready_wine_hosted.h','ready_hosted.m','ready_hosted_geometry.m','ready_window_session.m','ready_window_job.c','ready_window_display.c'):shutil.copy2(HERE/f,copied/f)
    patches=[]
    def save(name,s):
        old=(driver/name).read_text();(copied/name).write_text(s)
        patches.extend(difflib.unified_diff(old.splitlines(True),s.splitlines(True),fromfile='a/dlls/winemac.drv/'+name,tofile='b/dlls/winemac.drv/'+name))
    extra='\n    UINT ready_hosted_allowed;\n    UINT ready_hosted_pid;\n    WCHAR ready_hosted_pe[32768];'
    if args.window_session:extra+='\n    WCHAR ready_hosted_job_name[1024];'
    s=(driver/'unixlib.h').read_text();s=replace(s,'    UINT64 app_quit_request_callback;','    UINT64 app_quit_request_callback;'+extra);save('unixlib.h',s)
    gate=r'''
    params.ready_hosted_allowed = 0;
    params.ready_hosted_pid = GetCurrentProcessId();
    memset(params.ready_hosted_pe, 0, sizeof(params.ready_hosted_pe));
    {
        WCHAR enabled[4], expected[32768], actual[32768], canonical_expected[32768], canonical_actual[32768];
        DWORD n;
        if (GetEnvironmentVariableW(L"READY_WINE_HOSTED", enabled, 4) == 1 && enabled[0] == '1' &&
            (n = GetEnvironmentVariableW(L"READY_WINE_HOSTED_PE", expected, 32768)) && n < 32768 &&
            (n = GetModuleFileNameW(NULL, actual, 32768)) && n < 32768 &&
            (n = GetFullPathNameW(expected, 32768, canonical_expected, NULL)) && n < 32768 &&
            (n = GetFullPathNameW(actual, 32768, canonical_actual, NULL)) && n < 32768 &&
            !lstrcmpiW(canonical_expected, canonical_actual))
        {
            params.ready_hosted_allowed = 1;
            lstrcpyW(params.ready_hosted_pe, canonical_actual);
        }
    }
'''
    if args.window_session:
        if not args.input_module_dir:raise RuntimeError('Window sessions require the complete hosted input adapter')
        gate+='\n    memset(params.ready_hosted_job_name,0,sizeof(params.ready_hosted_job_name));\n'
        gate+=r'''
    {
        WCHAR mode[4], job_name[1024], actual[32768], canonical[32768];DWORD n;
        if(GetEnvironmentVariableW(L"READY_WINE_HOSTED_WINDOWS",mode,4)==1 && mode[0]=='1' &&
           GetEnvironmentVariableW(L"READY_WINE_JOB_NT_NAME",job_name,1024)>0 &&
           (n=GetModuleFileNameW(NULL,actual,32768)) && n<32768 &&
           (n=GetFullPathNameW(actual,32768,canonical,NULL)) && n<32768)
        {
            params.ready_hosted_allowed=2;
            lstrcpyW(params.ready_hosted_pe,canonical);
            lstrcpyW(params.ready_hosted_job_name,job_name);
        }
    }
'''
    s=(driver/'dllmain.c').read_text();s=replace(s,'    params.strings = strings;',gate+'\n    params.strings = strings;');save('dllmain.c',s)
    s=(driver/'macdrv_main.c').read_text();s=replace(s,'static NTSTATUS macdrv_init(void *arg)','extern void ready_wine_hosted_configure(unsigned int, unsigned int, const unsigned short *);\nextern bool ready_wine_hosted_managed(void);\nextern void ready_wine_hosted_keep_awake(void);\nstatic NTSTATUS macdrv_init(void *arg)')
    s=replace(s,'    app_icon_callback = params->app_icon_callback;','    ready_wine_hosted_configure(params->ready_hosted_allowed, params->ready_hosted_pid, params->ready_hosted_pe);\n    app_icon_callback = params->app_icon_callback;')
    if args.window_session:
        s=replace(s,'extern void ready_wine_hosted_configure(unsigned int, unsigned int, const unsigned short *);','extern void ready_wine_hosted_configure(unsigned int, unsigned int, const unsigned short *, const unsigned short *);')
        s=replace(s,'ready_wine_hosted_configure(params->ready_hosted_allowed, params->ready_hosted_pid, params->ready_hosted_pe);','ready_wine_hosted_configure(params->ready_hosted_allowed, params->ready_hosted_pid, params->ready_hosted_pe, params->ready_hosted_job_name);')
    s=replace(s,'    setup_options();','    setup_options();\n    if (ready_wine_hosted_managed()) capture_displays_for_fullscreen = false;\n    ready_wine_hosted_keep_awake();')
    s=replace(s,'    params.app_quit_request_callback = params32->app_quit_request_callback;','    params.app_quit_request_callback = params32->app_quit_request_callback;\n    /* PE32 original driver keeps its original call ABI; hosted PE32 unsupported. */\n    params.ready_hosted_allowed=0;\n    params.ready_hosted_pid=0;\n    memset(params.ready_hosted_pe,0,sizeof(params.ready_hosted_pe));');save('macdrv_main.c',s)
    if args.window_session:
        p=copied/'macdrv_main.c';s=p.read_text()
        s=replace(s,'    memset(params.ready_hosted_pe,0,sizeof(params.ready_hosted_pe));','    memset(params.ready_hosted_pe,0,sizeof(params.ready_hosted_pe));\n    memset(params.ready_hosted_job_name,0,sizeof(params.ready_hosted_job_name));')
        p.write_text(s)
    s=(driver/'window.c').read_text()
    if not args.winecx:
        s=replace(s,'bool macdrv_client_surface_acquire_metal_swapchain(struct macdrv_client_surface *surface)','extern bool ready_wine_hosted_enabled(void);\nbool macdrv_client_surface_acquire_metal_swapchain(struct macdrv_client_surface *surface)')
        anchor='    if (surface->metal_swapchain) return true;'
        s=replace(s,anchor,anchor+'''\n    if (ready_wine_hosted_enabled())
        {
            RECT rect;
            if (!(data = get_win_data(hwnd))) return false;
            release_win_data(data);
            if (NtUserGetAncestor(hwnd, GA_ROOT) != hwnd) return false;
            if (!NtUserGetClientRect(hwnd, &rect, NtUserGetWinMonitorDpi(hwnd, MDT_RAW_DPI))) return false;
            surface->metal_swapchain = macdrv_create_offscreen_swapchain(hwnd, cgrect_from_rect(rect));
            return surface->metal_swapchain != NULL;
        }
    ''')
    if args.winecx and args.window_session:
        s=replace(s,'bool macdrv_client_surface_acquire_metal_swapchain(struct macdrv_client_surface *surface)','extern bool ready_wine_hosted_window_session(void);\nbool macdrv_client_surface_acquire_metal_swapchain(struct macdrv_client_surface *surface)')
        anchor='    if (surface->metal_swapchain) return true;'
        s=replace(s,anchor,anchor+'''\n    /* WineCX normally binds its renderer to WineContentView. In a Ready
     * window session, export WineCX's offscreen CAContext to the host. */
    if (ready_wine_hosted_window_session())
        {
            HWND toplevel = NtUserGetAncestor(hwnd, GA_ROOT);
            RECT container, frame;
            if (!toplevel || !get_hosted_rects(hwnd, toplevel, &container, &frame)) return false;
            surface->remote_toplevel = toplevel;
            surface->metal_swapchain = macdrv_create_offscreen_swapchain(toplevel, hwnd,
                    cgrect_from_rect(container), cgrect_from_rect(frame));
            return surface->metal_swapchain != NULL;
        }
    ''')
    if args.dxmt:
        s=replace(s,'static CFMutableDictionaryRef win_datas;','static CFMutableDictionaryRef win_datas;\nstatic void ready_dxmt_update_view(struct macdrv_win_data *data);\nstatic void ready_dxmt_dispose_view(struct macdrv_win_data *data);')
        anchor='static void sync_window_position(struct macdrv_win_data *data, UINT swp_flags, const struct window_rects *old_rects)\n{'
        s=replace(s,anchor,anchor+'\n    ready_dxmt_update_view(data);')
        anchor='    if (data->drag_event) NtSetEvent(data->drag_event, NULL);\n\n    destroy_cocoa_window(data);'
        s=replace(s,anchor,'    if (data->drag_event) NtSetEvent(data->drag_event, NULL);\n\n    ready_dxmt_dispose_view(data);\n    destroy_cocoa_window(data);')
        s+='\n'+(HERE/'ready_dxmt_legacy.c').read_text()
    if args.window_session:
        native_header=(driver/'macdrv.h').read_text()
        focus_fields='    bool ready_focus_mode_valid; DEVMODEW ready_focus_mode; WCHAR ready_focus_device[CCHDEVICENAME]; RECT ready_focus_rect;\n'
        geometry_fields='    bool ready_geometry_logged; RECT ready_virtual_rect,ready_monitor_rect;\n'
        if args.winecx:
            anchor='    CFMutableArrayRef   d3dmetal_client_surfaces;\n};'
            replacement='    CFMutableArrayRef   d3dmetal_client_surfaces;\n'+focus_fields+geometry_fields+'};'
        else:
            anchor='    unsigned int        fullscreen : 1;         /* is the window visible rect fullscreen? (unrelated to native AppKit/Cocoa fullscreen) */\n};'
            replacement='    unsigned int        fullscreen : 1;         /* is the window visible rect fullscreen? (unrelated to native AppKit/Cocoa fullscreen) */\n'+focus_fields+geometry_fields+'};'
        native_header=replace(native_header,anchor,replacement)
        save('macdrv.h',native_header)
        header=(driver/'macdrv_cocoa.h').read_text()
        header=replace(header,'    NUM_EVENT_TYPES','    READY_HOSTED_UI_PREPARE,\n    NUM_EVENT_TYPES')
        header=replace(header,'    union {\n        struct {\n            int reason;', '    union {\n        struct { uint64_t generation,epoch; } ready_hosted_ui;\n        struct {\n            int reason;')
        save('macdrv_cocoa.h',header)
        events=(driver/'event.c').read_text()
        events=replace(events,'WINE_DEFAULT_DEBUG_CHANNEL(event);','WINE_DEFAULT_DEBUG_CHANNEL(event);\nextern void ready_wine_hosted_ui_prepare(HWND,const macdrv_event*);')
        events=replace(events,'        "WINDOW_RESTORE_REQUESTED",','        "WINDOW_RESTORE_REQUESTED",\n        "READY_HOSTED_UI_PREPARE",')
        events=replace(events,'        event_mask |= event_mask_for_type(WINDOW_DID_UNMINIMIZE);','        event_mask |= event_mask_for_type(READY_HOSTED_UI_PREPARE);\n        event_mask |= event_mask_for_type(WINDOW_DID_UNMINIMIZE);')
        events=replace(events,'    case WINDOW_RESTORE_REQUESTED:','    case READY_HOSTED_UI_PREPARE:\n        ready_wine_hosted_ui_prepare(hwnd,event);\n        break;\n    case WINDOW_RESTORE_REQUESTED:')
        save('event.c',events)
    if args.window_session:
        anchor='void macdrv_window_got_focus(HWND hwnd, const macdrv_event *event)'
        s=replace(s,anchor,'#include "ready_window_display.c"\n'+anchor)
        anchor='void macdrv_window_lost_focus(HWND hwnd, const macdrv_event *event)\n{'
        s=replace(s,anchor,anchor+'\n    ready_hosted_save_display(hwnd);')
        s=replace(s,'static CFMutableDictionaryRef win_datas;','static CFMutableDictionaryRef win_datas;\n#include <unistd.h>\n#include "ready_window_job.c"\nextern bool ready_wine_hosted_window_session(void);\nextern void ready_wine_hosted_session_metadata(void*,uint64_t,uint32_t,uint32_t);\nextern void ready_wine_hosted_session_geometry(void*);')
        anchor='static void create_cocoa_window(struct macdrv_win_data *data)\n{'
        s=replace(s,anchor,anchor+'\n    if(ready_wine_hosted_window_session() && !ready_window_job_member()) { ERR("Hosted GUI process is outside the session job\\n"); _exit(78); }')
        metadata='''
    if(data->cocoa_window && ready_wine_hosted_window_session())
    {
        HWND owner=NtUserGetWindowRelative(data->hwnd,GW_OWNER);
        if(owner)owner=NtUserGetAncestor(owner,GA_ROOT);
        DWORD style=NtUserGetWindowLongW(data->hwnd,GWL_STYLE),ex=NtUserGetWindowLongW(data->hwnd,GWL_EXSTYLE);
        unsigned flags=(NtUserIsWindowVisible(data->hwnd)?1:0)|(owner&&(NtUserGetWindowLongW(owner,GWL_STYLE)&WS_DISABLED)?2:0)|
            (((style&(WS_POPUP|WS_CHILD))==WS_CHILD)||(ex&WS_EX_NOACTIVATE)?4:0)|(style&WS_THICKFRAME?8:0)|(style&WS_DISABLED?16:0);
        ready_wine_hosted_session_metadata(data->cocoa_window,(uint64_t)(uintptr_t)owner,flags,1);
    }
'''
        s=replace(s,'\n    set_cocoa_window_properties(data);',metadata+'\n    set_cocoa_window_properties(data);')
        anchor='static void sync_window_position(struct macdrv_win_data *data, UINT swp_flags, const struct window_rects *old_rects)\n{'
        s=replace(s,anchor,anchor+metadata.replace('owner,flags,1);','owner,flags,0);'))
        # The initial metadata updates logical visibility before native ordering,
        # but geometry is flushed only after the native frame has been applied.
        start=s.index(anchor);end=s.index('/**********************************************************************',start+len(anchor))
        part=s[start:end]
        part=replace(part,'        if (data->minimized) return;','        if (data->minimized) { if(ready_wine_hosted_window_session())ready_wine_hosted_session_geometry(data->cocoa_window); return; }')
        position=part.rfind('\n}')
        part=part[:position]+'\n    if(data->cocoa_window && ready_wine_hosted_window_session())ready_wine_hosted_session_geometry(data->cocoa_window);'+part[position:]
        s=s[:start]+part+s[end:]
    if args.window_session:
        s+='\n'+r'''/* Readiness is acknowledged on the owning Win32 GUI thread at a posted-event
 * pump boundary, after initialization. Prepare the same logical activation
 * Ready would request, before exposing the first GDI image. */
extern uint32_t ready_wine_hosted_ui_valid(void*,uint64_t,uint64_t);
extern void ready_wine_hosted_ui_complete(void*,uint64_t,uint64_t);
void ready_wine_hosted_ui_prepare(HWND hwnd,const macdrv_event*event)
{
    if(!ready_wine_hosted_window_session())return;
    uint64_t generation=event->ready_hosted_ui.generation,epoch=event->ready_hosted_ui.epoch;
    if(ready_wine_hosted_ui_valid(event->window,generation,epoch))
    {
        DWORD style=NtUserGetWindowLongW(hwnd,GWL_STYLE),ex=NtUserGetWindowLongW(hwnd,GWL_EXSTYLE);
        if(can_window_become_foreground(hwnd)&&!(style&WS_MINIMIZE)&&!(ex&WS_EX_NOACTIVATE))NtUserSetForegroundWindowInternal(hwnd);
    }
    ready_wine_hosted_ui_complete(event->window,generation,epoch);
}
'''
    if args.window_session:
        # A Win32 fullscreen app may minimize itself on activation loss. Ready
        # owns the visible Mac window, so Cocoa cannot restore that HWND for us.
        # Restore only the addressed session window before rejecting foreground
        # activation on WS_MINIMIZE, exactly as selecting a minimized app would.
        anchor='    if (can_window_become_foreground(hwnd) && !(style & WS_MINIMIZE))'
        s=replace(s,anchor,r'''    if(ready_wine_hosted_window_session())
    {
        if(getenv("RWH_GEOMETRY_DIAGNOSTICS")&&!strcmp(getenv("RWH_GEOMETRY_DIAGNOSTICS"),"1"))
            fprintf(stderr,"{\"type\":\"wine-focus-gui\",\"window\":%llu,\"styleBefore\":%u,\"minimized\":%s}\n",(unsigned long long)(ULONG_PTR)hwnd,style,(style&WS_MINIMIZE)?"true":"false");
        if(style&WS_MINIMIZE)
        {
            NtUserShowWindow(hwnd,SW_RESTORE);
            style=NtUserGetWindowLongW(hwnd,GWL_STYLE);
        }
    }
''' + anchor)
        s=replace(s,'        NtUserSetForegroundWindowInternal(hwnd);\n        return;', '        NtUserSetForegroundWindowInternal(hwnd);\n        if(ready_wine_hosted_window_session())ready_hosted_restore_display(hwnd);\n        return;')
        anchor='    TRACE("win %p/%p new Cocoa frame %s fullscreen %d in_resize %d\\n", hwnd, data->cocoa_window,'
        s=replace(s,anchor,r'''    if(getenv("RWH_GEOMETRY_DIAGNOSTICS")&&!strcmp(getenv("RWH_GEOMETRY_DIAGNOSTICS"),"1"))
        fprintf(stderr,"{\"type\":\"wine-cocoa-frame-event\",\"window\":%llu,\"old\":[%d,%d,%d,%d],\"new\":[%.17g,%.17g,%.17g,%.17g]}\n",(unsigned long long)(ULONG_PTR)hwnd,data->rects.window.left,data->rects.window.top,data->rects.window.right,data->rects.window.bottom,event->window_frame_changed.frame.origin.x,event->window_frame_changed.frame.origin.y,event->window_frame_changed.frame.size.width,event->window_frame_changed.frame.size.height);
''' + anchor)
        source_anchor='    macdrv_set_view_frame(surface->cocoa_view, cgrect_from_rect(client->monitor_rect));'
        diag=r'''    if(ready_wine_hosted_window_session()&&(!data->ready_geometry_logged||!EqualRect(&data->ready_virtual_rect,&client->virtual_rect)||!EqualRect(&data->ready_monitor_rect,&client->monitor_rect)))
    {
        data->ready_geometry_logged=TRUE;data->ready_virtual_rect=client->virtual_rect;data->ready_monitor_rect=client->monitor_rect;
        fprintf(stderr,"{\"type\":\"wine-client-geometry\",\"window\":%llu,\"top\":%llu,\"virtual\":[%d,%d,%d,%d],\"monitor\":[%d,%d,%d,%d]}\n",(unsigned long long)(ULONG_PTR)hwnd,(unsigned long long)(ULONG_PTR)toplevel,client->virtual_rect.left,client->virtual_rect.top,client->virtual_rect.right,client->virtual_rect.bottom,client->monitor_rect.left,client->monitor_rect.top,client->monitor_rect.right,client->monitor_rect.bottom);
    }
'''
        s=replace(s,source_anchor,diag+source_anchor)
    save('window.c',s)
    s=(driver/'cocoa_window.m').read_text();s=replace(s,'WINE_DEFAULT_DEBUG_CHANNEL(macdrv);','WINE_DEFAULT_DEBUG_CHANNEL(macdrv);\n'+('#define RWH_WINDOW_SESSION 1\n'if args.window_session else'')+('#define RWH_INPUT_MODULE 1\n'if args.input_module_dir else'')+'#include "ready_hosted.m"')
    if args.window_session:
        anchor='    - (void) setFrameFromWine:(NSRect)contentRect\n    {'
        s=replace(s,anchor,anchor+r'''
        if(getenv("RWH_GEOMETRY_DIAGNOSTICS")&&!strcmp(getenv("RWH_GEOMETRY_DIAGNOSTICS"),"1"))
            fprintf(stderr,"{\"type\":\"wine-set-source-frame\",\"window\":%llu,\"rect\":[%.17g,%.17g,%.17g,%.17g]}\n",(unsigned long long)(uintptr_t)self.hwnd,contentRect.origin.x,contentRect.origin.y,contentRect.size.width,contentRect.size.height);
''')
        # Win32 owns the minimized state in a hosted session. Native AppKit
        # miniaturize/deminiaturize can order the otherwise hidden Wine window
        # in and discard the authenticated focus event during restoration.
        s=replace(s,'        if (state->minimized_valid)','        if(rwh_managed)pendingMinimize=FALSE;\n        if (state->minimized_valid && !rwh_managed)')
        s=replace(s,'        [window setTitle:titleString];','        [window setTitle:titleString];\n        rwh_session_publish(rwh_session_record(window));')
        for call in ['[window setWindowFeatures:wf];','[window setMacDrvState:state];','[window setMacDrvParentWindow:parent];']:
            s=replace(s,'        '+call,'        '+call+'\n        if(rwh_window_session)rwh_session_publish(rwh_session_record(window));')
        start=s.index('    - (void) setFrameAndWineFrame:');end=s.index('    - (void) setFrameFromWine:',start)
        part=s[start:end];part=replace(part,'#endif\n    }','#endif\n        if(rwh_window_session)rwh_session_publish(rwh_session_record(self));\n    }');s=s[:start]+part+s[end:]
    s=replace(s,'    static WineWindow* causing_becomeKeyWindow;', '''    - (void) orderWindow:(NSWindowOrderingMode)mode relativeTo:(NSInteger)number
    {
        if (rwh_managed) { rwh_visibility(self, hwnd, mode != NSWindowOut); return; }
        [super orderWindow:mode relativeTo:number];
    }
    - (BOOL) isVisible { return rwh_managed ? [rwh_visible containsObject:rwh_key(hwnd)] : [super isVisible]; }
    - (BOOL) isKeyWindow { return rwh_managed ? rwh_enabled && self == rwh_primary && rwh_focused : [super isKeyWindow]; }
    - (void) makeKeyWindow
    {
        if (rwh_managed) { if (rwh_can_focus(self)) { rwh_focused=YES; [[WineApplicationController sharedController] windowGotFocus:self]; } return; }
        [super makeKeyWindow];
    }
    static WineWindow* causing_becomeKeyWindow;''')
    s=replace(s,'        [window setContentView:contentView];','        [window setContentView:contentView];\n        rwh_register(window, hwnd);')
    s=replace(s,'    - (void) orderBelow:(WineWindow*)prev orAbove:(WineWindow*)next activate:(BOOL)activate\n    {','    - (void) orderBelow:(WineWindow*)prev orAbove:(WineWindow*)next activate:(BOOL)activate\n    {\n        if (rwh_managed) { rwh_visibility(self,hwnd,YES); if (activate && rwh_can_focus(self)) [[WineApplicationController sharedController] windowGotFocus:self]; return; }')
    s=replace(s,'    - (void) makeFocused:(BOOL)activate\n    {','    - (void) makeFocused:(BOOL)activate\n    {\n        if (rwh_managed) { if (rwh_can_focus(self)) { rwh_focused=YES; [[WineApplicationController sharedController] windowGotFocus:self]; } return; }')
    s=replace(s,'    - (void) updateFullscreen\n    {','    - (void) updateFullscreen\n    {\n        if (rwh_managed) return;')
    if not args.winecx:
        s=replace(s,'    macdrv_create_remote_layer(hwnd, context_id);','    if (rwh_enabled) rwh_export(hwnd,offscreen_layer,context_id);\n    else macdrv_create_remote_layer(hwnd, context_id);')
        s=replace(s,'    if (context_id) macdrv_release_remote_layer(hwnd, context_id);','    if (context_id && rwh_enabled && rwh_bridge) rwh_bridge->context_destroyed((uint64_t)(uintptr_t)hwnd,context_id);\n    else if (context_id) macdrv_release_remote_layer(hwnd, context_id);')
    if args.window_session:
        # Keep the transformed Cocoa source in memory; copied/cocoa_window.m
        # is not written until the final save below.
        s=replace(s,'        [window close];','        if(rwh_window_session)rwh_session_closed(window);\n        [window close];')
        s=replace(s,'            disabled = newValue;','            disabled = newValue;\n            if(rwh_window_session)rwh_session_publish(rwh_session_record(self));')
        anchor='        CGImageRelease(image);\n    });\n}\n}'
        # Only the color-image update owns this particular image/closure shape.
        start=s.index('void macdrv_window_set_color_image(');end=s.index('/***********************************************************************',start+10)
        part=s[start:end];part=replace(part,'        CGImageRelease(image);','        if(rwh_window_session && image && CGImageGetWidth(image) && CGImageGetHeight(image))rwh_session_bitmap(window,image);\n        CGImageRelease(image);')
        s=s[:start]+part+s[end:]
        if not args.winecx:
            s=replace(s,'    if (context_id && rwh_enabled && rwh_bridge) rwh_bridge->context_destroyed((uint64_t)(uintptr_t)hwnd,context_id);','    if(context_id && rwh_window_session)rwh_session_context_lost((uint64_t)(uintptr_t)hwnd,context_id);\n    else if (context_id && rwh_enabled && rwh_bridge) rwh_bridge->context_destroyed((uint64_t)(uintptr_t)hwnd,context_id);')
        else:
            s=replace(s,'    if (context_id) macdrv_release_remote_layer(hwnd, context_id);','    if (context_id && rwh_window_session) rwh_session_context_lost((uint64_t)(uintptr_t)client_hwnd,context_id);\n    else if (context_id && rwh_enabled && rwh_bridge) rwh_bridge->context_destroyed((uint64_t)(uintptr_t)client_hwnd,context_id);\n    else if (context_id) macdrv_release_remote_layer(hwnd, context_id);')
        (copied/'cocoa_window.m').write_text(s)
    if args.winecx and args.window_session:
        s=(copied/'cocoa_window.m').read_text()
        s=replace(s,'    macdrv_create_remote_layer(hwnd, client_hwnd, context_id);','''    if (rwh_window_session)
    {
        OnMainThread(^{ rwh_prepare_metal_layer(offscreen_layer); rwh_export(client_hwnd,offscreen_layer,context_id); });
    }
    else macdrv_create_remote_layer(hwnd, client_hwnd, context_id);''')
        (copied/'cocoa_window.m').write_text(s)
    save('cocoa_window.m',s)
    if args.dxmt or args.winecx:
        s=(copied/'cocoa_window.m').read_text()
        s=replace(s,'@interface CALayerHost : CALayer','@interface CALayer (ReadyExistingContext)\n- (CAContext *)context;\n@end\n\n@interface CALayerHost : CALayer')
        s=replace(s,'                                              defer:YES] autorelease];','                                              defer:!rwh_enabled] autorelease];')
        prepare_layer = '        if (rwh_enabled) { rwh_prepare_metal_layer(layer); dispatch_async(dispatch_get_main_queue(),^{rwh_export_existing_view(view,layer,0);}); }'
        if args.dxmt and args.window_session:
            prepare_layer = '        if (rwh_window_session) layer = rwh_dxmt_hosted_layer(view, layer);\n        else '+prepare_layer.lstrip()
            s=replace(s,'void macdrv_view_release_metal_view(WineMetalView *view)\n{\n    OnMainThread(^{',
                      'void macdrv_view_release_metal_view(WineMetalView *view)\n{\n    OnMainThread(^{\n        rwh_dxmt_release_layer(view);')
        s=replace(s,'        layer = (CAMetalLayer*)view.layer;','        layer = (CAMetalLayer*)view.layer;\n'+prepare_layer)
        (copied/'cocoa_window.m').write_text(s)
    if args.window_session:
        s=(copied/'cocoa_window.m').read_text()
        s=replace(s,'            [view wine_setBackingSize:(int[2]){ 0 }];','            [view wine_setBackingSize:(int[2]){ 0 }];\n            if(rwh_window_session)rwh_session_publish(rwh_session_record((WineWindow*)view.window));')
        (copied/'cocoa_window.m').write_text(s)
    # Quiet all managed-session GUI helpers without granting renderer authority.
    s=(driver/'cocoa_app.m').read_text()
    s=replace(s,'#import "cocoa_window.h"','#import "cocoa_window.h"\nextern bool ready_wine_hosted_managed(void);')
    for signature in ['    - (void) transformProcessToForeground:(BOOL)activateIfTransformed\n    {','    - (void) tryToActivateIgnoringOtherApps:(BOOL)ignore\n    {']:
        s=replace(s,signature,signature+'\n        if (ready_wine_hosted_managed()) return;')
    (copied/'cocoa_app.m').write_text(s)
    s=(driver/'cocoa_main.m').read_text()
    s=replace(s,'#import "cocoa_app.h"','#import "cocoa_app.h"\nextern bool ready_wine_hosted_managed(void);')
    s=replace(s,'            [WineApplication sharedApplication];','            [WineApplication sharedApplication];\n            if (ready_wine_hosted_managed()) [NSApp setActivationPolicy:NSApplicationActivationPolicyProhibited];')
    (copied/'cocoa_main.m').write_text(s)
    input_names=[]
    if args.input_module_dir:
        module_dir=args.input_module_dir.resolve()
        shutil.copy2(module_dir/'ready_hosted_input.m',copied/'ready_hosted_input.m')
        shutil.copy2(module_dir/'ready_hosted_mouse_motion.h',copied/'ready_hosted_mouse_motion.h')
        shutil.copy2(module_dir/'input_patch.py',out/'input_patch.py')
        transform=runpy.run_path(str(out/'input_patch.py'))['transform']
        s=(copied/'ready_hosted.m').read_text()
        start=s.index('static int rwh_input(');end=s.index('static int rwh_geometry(',start)
        s=s[:start]+'#include "ready_hosted_input.m"\nstatic int rwh_input(uint64_t hwnd,const struct rwh_input *input,void *user) { return rwh_deliver_input(hwnd,input,user); }\n'+s[end:]
        s=replace(s,'            if (!api->window_created(&info)) _exit(78);','            if (!api->window_created(&info)) _exit(78);\n            rwh_input_bridge_ready();')
        (copied/'ready_hosted.m').write_text(s)
        for name in ['cocoa_app.m','mouse.c','window.c']:
            (copied/name).write_text(transform(name,(copied/name).read_text() if (copied/name).exists() else (driver/name).read_text()));input_names.append(name)
    patches=[]
    for name in dict.fromkeys(['unixlib.h','dllmain.c','macdrv_main.c','window.c','cocoa_window.m','cocoa_app.m','cocoa_main.m',*input_names]):
        patches.extend(difflib.unified_diff((driver/name).read_text().splitlines(True),(copied/name).read_text().splitlines(True),fromfile='a/dlls/winemac.drv/'+name,tofile='b/dlls/winemac.drv/'+name))
    (out/'winemac-hosting.patch').write_text(''.join(patches))
    if args.generate_only:
        report={'schema':'wine-hosted-driver-generation-preflight-v1','status':'GENERATED_SOURCE_ONLY_NOT_COMPILED',
            'variant':'winecx' if args.winecx else 'wine1120-dxmt' if args.dxmt else 'wine1120',
            'source':str(source),'build':str(build),'patchSha256':sha(out/'winemac-hosting.patch'),
            'generatedFiles':{str(x.relative_to(out)):sha(x) for x in out.rglob('*') if x.is_file()},
            'sourceUnmodified':True,'compiled':False,'providerInstalled':False,'runtimeChanged':False}
        (out/'generation-report.json').write_text(json.dumps(report,indent=2)+'\n')
        print(json.dumps(report,indent=2))
        return
    env=dict(os.environ);env['PATH']='/opt/homebrew/opt/bison/bin:/opt/homebrew/opt/flex/bin:/opt/homebrew/opt/llvm/bin:/opt/homebrew/bin:/usr/bin:/bin'
    (out/'tmp').mkdir();env['TMPDIR']=str(out/'tmp')
    def dry(target,force):
        path = pathlib.Path(force)
        alternate = path if path.is_absolute() else (build / path).absolute()
        if path.is_absolute():
            path = pathlib.Path(os.path.relpath(path, build))
        raw = subprocess.check_output(['/opt/homebrew/bin/gmake', '-n', '-W', str(path),
                                       '-W', str(alternate.resolve()), target],
                                      cwd=build, env=env, text=True)
        commands = []
        for line in raw.replace('\\\n', ' ').splitlines():
            command = shlex.split(line)
            if command and pathlib.Path(command[0]).name in ('clang', 'winegcc', 'x86_64-w64-mingw32-gcc'):
                commands.append(command)
        return commands
    changed={}
    compile_targets=[('cocoa_window.m','cocoa_window.o'),('macdrv_main.c','macdrv_main.o'),('window.c','window.o'),('dllmain.c','x86_64-windows/dllmain.o')]
    if args.window_session:
        compile_targets.append(('event.c', 'event.o'))
    for name in ['cocoa_app.m','cocoa_main.m',*input_names]:
        if any(n==name for n,_ in compile_targets):continue
        compile_targets.append((name,pathlib.Path(name).stem+'.o'))
    if args.winecx:
        link=next(x for x in dry('dlls/winemac.drv/winemac.so','dlls/winemac.drv/cocoa_window.o') if 'dlls/winemac.drv/winemac.so' in x and '-c' not in x)
        for item in link:
            if not item.startswith('dlls/winemac.drv/') or not item.endswith('.o'):continue
            target=pathlib.Path(item).name
            if any(t==target for _,t in compile_targets):continue
            stem=pathlib.Path(target).stem;name=stem+('.m' if (driver/(stem+'.m')).exists() else '.c')
            compile_targets.append((name,target))
    for name,target in compile_targets:
        full='dlls/winemac.drv/'+target
        commands = dry(full, driver / name)
        command = next((x for x in commands if '-c' in x and full in x), None)
        if command is None:
            raise RuntimeError('No compile command for Wine driver object ' + full)
        dest=objects/target;dest.parent.mkdir(exist_ok=True)
        command=[str(dest) if x==full else str(copied/name) if (copied/name).exists() and x.endswith('/'+name) else x for x in command]
        command.extend(['-I'+str(args.runtime/'include/wine/windows')])
        subprocess.run(command,cwd=build,env=env,check=True);changed[full]=str(dest)
    resource=out/'winemac.res'
    subprocess.run([str(args.runtime/'bin/wrc'),'-u','-o',str(resource),'--nostdinc','-I'+str(driver),'-I'+str(build/'include'),'-I'+str(source/'include'),'-I'+str(source/'include/msvcrt'),'-D_UCRT',str(driver/'winemac.rc')],cwd=build,env=env,check=True)
    stage=out/'driver-stage';(stage/'x86_64-unix').mkdir(parents=True);(stage/'x86_64-windows').mkdir()
    for target,dest in [('dlls/winemac.drv/winemac.so',stage/'x86_64-unix/winemac.so'),('dlls/winemac.drv/x86_64-windows/winemac.drv',stage/'x86_64-windows/winemac.drv')]:
        commands=dry(target,'dlls/winemac.drv/'+('cocoa_window.o' if target.endswith('.so') else 'x86_64-windows/dllmain.o'))
        command=next(x for x in commands if target in x and '-c' not in x)
        command=[str(dest) if x==target else changed.get(x,x) for x in command]
        if args.winecx and target.endswith('.so'):
            command=[str(args.runtime/'lib/wine/x86_64-unix'/pathlib.Path(x).name) if x in ['dlls/ntdll/ntdll.so','dlls/win32u/win32u.so'] else x for x in command]
        if target.endswith('.drv'):
            rewritten=[str(args.runtime/'bin/winegcc')]
            skip=False
            for item in command[1:]:
                if skip: skip=False;continue
                if item=='--wine-objdir':skip=True;continue
                if item.endswith('.res'):continue # generated resources appended below
                if item.endswith('.a'):
                    archive=pathlib.Path(item)
                    installed=args.runtime/'lib/wine/x86_64-windows'/archive.name
                    if installed.is_file():
                        item=str(installed)
                    elif archive.name.endswith('.delay.a') and archive.parts[0]=='dlls' and len(archive.parts)==4:
                        # The installed runtime may omit link-only delay import archives.
                        # Reproduce Wine's import library recipe from the matching source.
                        module=archive.parts[1]
                        generated=out/archive.name
                        subprocess.run([str(args.runtime/'bin/winebuild'),'-w','--implib','-o',str(generated),
                            '--cc-cmd=x86_64-w64-mingw32-gcc','--without-dlltool','-b','x86_64-w64-mingw32',
                            '--export',str(source/'dlls'/module/(module+'.spec'))],cwd=build,env=env,check=True)
                        item=str(generated)
                    else:
                        item=str(installed)
                rewritten.append(item)
            rewritten.extend([str(resource),'--winebuild='+str(args.runtime/'bin/winebuild')])
            command=rewritten
        subprocess.run(command,cwd=build,env=env,check=True)
    report={'schema':1,'scope':'WineCX same-process Metal prototype (unverified)' if args.winecx else 'windowed Vulkan/DXMT same-process primary HWND prototype' if args.dxmt else 'windowed Vulkan same-process primary HWND prototype','architecture':'x86_64','wineCX':args.winecx,'windowSessions':args.window_session,'hostedInputEnabled':bool(args.input_module_dir),'hostedMetalContext':args.metal_context if args.dxmt or args.winecx else None,'source':str(source),'build':str(build),'files':{str(x.relative_to(out)):sha(x) for x in stage.rglob('*') if x.is_file()},'sourceSHA256':{name:sha(driver/name) for name in ['dllmain.c','unixlib.h','macdrv_main.c','window.c','cocoa_window.m','cocoa_app.m','cocoa_main.m',*input_names]},'adaptedSourceSHA256':{x.name:sha(x) for x in copied.iterdir() if x.is_file()},'sourceUnmodified':True,'providerInstalled':False,'peResourcesIncluded':True,'peResourceLanguages':'source default English; no gettext catalogs'}
    (out/'build-report.json').write_text(json.dumps(report,indent=2)+'\n');print(json.dumps(report,indent=2))
if __name__=='__main__':main()
