# SPDX-License-Identifier: LGPL-2.1-or-later
"""Pure, anchor-checked Wine11.20 input hooks. Never writes vendor/provider files."""
def _one(text,anchor,replacement):
    if text.count(anchor)!=1:raise ValueError('Wine input ABI anchor changed: '+anchor[:100])
    return text.replace(anchor,replacement)

def transform(name,text):
    if name=='cocoa_app.m':
        declarations='''
extern bool ready_wine_hosted_input_enabled(void);
extern int ready_wine_hosted_input_get_cursor(CGPoint *);
extern int ready_wine_hosted_input_set_cursor(CGPoint);
extern void ready_wine_hosted_input_cursor_visible(int);
extern void ready_wine_hosted_input_cursor_shape(NSCursor*);
extern int ready_wine_hosted_input_clip(CGRect);
extern int ready_wine_hosted_input_is_clipping(void);
'''
        text=_one(text,'#import "cocoa_window.h"','#import "cocoa_window.h"\n'+declarations)
        hooks=[
            ('    - (void) setCursor:(NSCursor*)newCursor\n    {','\n        if (ready_wine_hosted_input_enabled()) ready_wine_hosted_input_cursor_shape(newCursor);'),
            ('    - (void) hideCursor\n    {','\n        if (ready_wine_hosted_input_enabled()) { clientWantsCursorHidden = TRUE; ready_wine_hosted_input_cursor_visible(0); return; }'),
            ('    - (void) unhideCursor\n    {','\n        if (ready_wine_hosted_input_enabled()) { clientWantsCursorHidden = FALSE; ready_wine_hosted_input_cursor_visible(1); return; }'),
            ('int macdrv_get_cursor_position(CGPoint *pos)\n{','\n    if (ready_wine_hosted_input_enabled()) return ready_wine_hosted_input_get_cursor(pos);'),
            ('int macdrv_set_cursor_position(CGPoint pos)\n{','\n    if (ready_wine_hosted_input_enabled()) return ready_wine_hosted_input_set_cursor(pos);'),
            ('int macdrv_clip_cursor(CGRect r)\n{','\n    if (ready_wine_hosted_input_enabled()) return ready_wine_hosted_input_clip(r);'),
            ('    - (void) updateCursor:(BOOL)force\n    {','\n        if (ready_wine_hosted_input_enabled()) return;'),
            ('    - (BOOL) setCursorPosition:(CGPoint)pos\n    {','\n        if (ready_wine_hosted_input_enabled()) return ready_wine_hosted_input_set_cursor(cgpoint_win_from_mac(pos));'),
            ('    - (BOOL) startClippingCursor:(CGRect)rect\n    {','\n        if (ready_wine_hosted_input_enabled()) return ready_wine_hosted_input_clip(cgrect_win_from_mac(rect));'),
            ('    - (BOOL) stopClippingCursor\n    {','\n        if (ready_wine_hosted_input_enabled()) return ready_wine_hosted_input_clip(CGRectInfinite);'),
            ('    - (BOOL) clippingCursor\n    {','\n        if (ready_wine_hosted_input_enabled()) return ready_wine_hosted_input_is_clipping();'),
        ]
        for anchor,addition in hooks:text=_one(text,anchor,anchor+addition)
        return text
    if name=='window.c':
        anchor='WINE_DEFAULT_DEBUG_CHANNEL(macdrv);'
        text=_one(text,anchor,anchor+'\nextern bool ready_wine_hosted_managed(void);\nextern void ready_wine_hosted_input_update_rect(uint64_t,CGRect);')
        anchor='    data->rects = *rects;'
        text=_one(text,anchor,anchor+'\n    if (ready_wine_hosted_managed() && parent == NtUserGetDesktopWindow()) ready_wine_hosted_input_update_rect((uint64_t)(uintptr_t)hwnd,cgrect_from_rect(rects->client));')
        anchor='    data->rects = *new_rects;'
        return _one(text,anchor,anchor+'\n    if (ready_wine_hosted_managed() && data->cocoa_window) ready_wine_hosted_input_update_rect((uint64_t)(uintptr_t)hwnd,cgrect_from_rect(new_rects->client));')
    if name=='mouse.c':
        anchor='    BOOL ret = macdrv_set_cursor_position(CGPointMake(x, y));'
        return _one(text,anchor,anchor+'''
    /* NtUserSetCursorPos already changed wineserver's cached position. A
     * suppressed hosted focus warp must restore it before returning to game. */
    if (ret == 2)
    {
        CGPoint saved;
        if (!macdrv_get_cursor_position(&saved)) return FALSE;
        /* Driver coordinates are raw-monitor-DPI. Repeating the public
         * NtUser API here would map virtual DPI twice and recurse into driver. */
        SERVER_START_REQ(set_cursor)
        {
            req->flags = SET_CURSOR_POS;
            req->x = floor(saved.x);
            req->y = floor(saved.y);
            ret = !wine_server_call(req);
        }
        SERVER_END_REQ;
        return ret;
    }
''')
    raise ValueError('Unexpected Wine input translation unit: '+name)
