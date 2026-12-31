/* SPDX-License-Identifier: LGPL-2.1-or-later */
#ifndef READY_WINE_HOSTED_H
#define READY_WINE_HOSTED_H
#include <stdint.h>
#include <stddef.h>

#define READY_WINE_HOSTED_ABI 1u
#define READY_WINE_HOSTED_ENTRY "ReadyWineHostedGetBridgeV1"
/* All pointer arguments are borrowed for the duration of the call. The bridge
 * must copy strings/metadata it needs later. Wine objects remain Wine-owned. */
enum rwh_input_type { RWH_KEY_DOWN=1,RWH_KEY_UP,RWH_MOUSE_MOVE,RWH_MOUSE_DOWN,
    RWH_MOUSE_UP,RWH_SCROLL,RWH_FLAGS,RWH_FOCUS };
enum { RWH_INPUT_RELATIVE=1u<<0,RWH_INPUT_DRAG=1u<<1,RWH_INPUT_HOLD=1u<<2 };
struct rwh_process_info {
    uint32_t size,version,windows_pid,native_pid;
    uint64_t primary_hwnd;
    const uint16_t *pe_image;
    /* Session feature bits: 1=window sessions, 2=input-only focus release.
     * Legacy single-window producers retain zero. */
    uint32_t pe_image_chars,reserved;
};
struct rwh_window_info {
    uint32_t size,version;
    uint64_t hwnd;
    void *wine_window;
    double x,y,width,height;
};
struct rwh_surface_info {
    uint32_t size,version;
    uint64_t hwnd;
    uint32_t context_id,pixel_format;
    void *metal_layer;
    uint64_t device_registry_id;
    uint32_t pixel_width,pixel_height,display_sync_enabled,reserved;
    double logical_width,logical_height,contents_scale;
};
struct rwh_input {
    uint32_t size,version,type,flags;
    uint64_t sequence,modifiers;
    uint32_t key_code,button,repeat,characters_length;
    double timestamp,x,y,delta_x,delta_y,scroll_x,scroll_y;
    char characters[32];
    uint32_t scroll_precise,scroll_inverted,scroll_phase,scroll_momentum_phase;
    uint32_t scroll_cg_phase,scroll_cg_momentum_phase;
    int64_t scroll_line_x,scroll_line_y,scroll_point_x,scroll_point_y;
    double scroll_fixed_x,scroll_fixed_y;
};
struct rwh_geometry {
    uint32_t size,version;
    double x,y,width,height,contents_scale;
};
enum rwh_pointer_kind { RWH_POINTER_ASSOCIATE=1,RWH_POINTER_WARP,RWH_POINTER_CURSOR };
enum { RWH_CURSOR_HIDE=1,RWH_CURSOR_SHOW,RWH_CURSOR_HIDE_UNTIL_MOVE,RWH_CURSOR_CANCEL_UNTIL_MOVE };
struct rwh_cursor_image {
 uint32_t size,version,width,height;
 double logical_width,logical_height,hot_x,hot_y;
 const uint8_t *rgba;
};
struct rwh_pointer_request {
    uint32_t size,version,kind,action;
    double x,y;
};
struct rwh_pointer_reply {
    uint32_t size,version;
    int32_t error;
    uint32_t captured,associated,hide_count,hidden_until_move,reserved;
    double x,y;
};
struct rwh_driver_callbacks {
    uint32_t size,version;
    /* The bridge calls only after authenticated host input. Adapter schedules
     * Cocoa work through Wine's main-thread dispatcher, preserving FIFO order.
     * x/y are normalized, top-left; deltas are host logical points. */
    int (*deliver_input)(uint64_t hwnd,const struct rwh_input *,void *user);
    int (*apply_geometry)(uint64_t hwnd,const struct rwh_geometry *,void *user);
};
struct rwh_bridge_v1 {
    uint32_t size,version;
    /* Called only after PE gate AND a same-process primary renderer HWND is
     * known. Never connect in a library constructor or generic Wine init. */
    int (*initialize)(const struct rwh_process_info *,const struct rwh_driver_callbacks *,void *user);
    int (*window_created)(const struct rwh_window_info *);
    void (*window_destroyed)(uint64_t hwnd);
    int (*context_created)(const struct rwh_surface_info *);
    void (*context_destroyed)(uint64_t hwnd,uint32_t context_id);
    void (*window_visibility)(uint64_t hwnd,uint32_t visible);
    /* Optional. A bridge may instead observe nextDrawable only for its one
     * registered original layer. A drawable alone is NOT a presented frame. */
    void (*drawable_created)(uint64_t hwnd,void *metal_drawable);
    int (*pointer_policy)(uint64_t hwnd,const struct rwh_pointer_request *,struct rwh_pointer_reply *);
    /* Optional trailing extension: arm observation before a framework can
     * cache nextDrawable's IMP. No host connection or frame admission here. */
    int (*prepare_layer)(void *metal_layer);
};
typedef const struct rwh_bridge_v1 *(*rwh_bridge_entry)(void);
/* Optional session-window table. The existing renderer-only ABI is unchanged. */
#define RWH_WINDOW_SESSION_ABI 1u
#define RWH_WINDOW_SESSION_ENTRY "ReadyWineHostedGetWindowSessionV1"
enum {RWH_WINDOW_BITMAP=1,RWH_WINDOW_METAL=2};
enum {RWH_WINDOW_VISIBLE=1u,RWH_WINDOW_MODAL=2u,RWH_WINDOW_TOOL=4u,RWH_WINDOW_RESIZABLE=8u,RWH_WINDOW_DISABLED=16u};
struct rwh_session_window {
 uint32_t size,version;
 uint64_t hwnd,generation,owner;
 uint32_t kind,context_id,flags,pixel_format;
 void *metal_layer;
 uint64_t device_registry_id;
 uint32_t pixel_width,pixel_height;
 double x,y,width,height,source_width,source_height,content_x,content_y;
};
struct rwh_window_session_v1 {
 uint32_t size,version;
 int (*initialize)(const struct rwh_process_info*,const struct rwh_driver_callbacks*,void*user);
 int (*window_update)(const struct rwh_session_window*);
 void (*window_presented)(uint64_t hwnd,uint64_t generation,uint32_t context);
 void (*window_closed)(uint64_t hwnd,uint64_t generation);
 int (*prepare_layer)(void*metal_layer);
 int (*pointer_policy)(uint64_t hwnd,const struct rwh_pointer_request*,struct rwh_pointer_reply*);
 /* Optional trailing metadata, never needed for input/render admission. */
 void (*window_title)(uint64_t hwnd,uint64_t generation,const char *utf8);
 /* Optional trailing bitmap; borrowed premultiplied RGBA8, <=256x256. */
 int (*cursor_image)(uint64_t hwnd,const struct rwh_cursor_image*);
};
typedef const struct rwh_window_session_v1*(*rwh_window_session_entry)(void);
#endif
