/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef RHG_WINE_PROTOCOL_H
#define RHG_WINE_PROTOCOL_H
#include "ReadyHostedGameProtocol.h"
/* Optional Wine window-session extension. Native producers keep wire V6 and
 * its original single-process admission. No legacy operation changes meaning. */
enum {RHG_WINE_HELLO=32,RHG_WINE_WINDOW_UPDATE=33,RHG_WINE_WINDOW_PRESENTED=34,
 RHG_WINE_WINDOW_CLOSED=35,RHG_WINE_POLL=36,RHG_WINE_FOCUS=37,RHG_WINE_POINTER=38,RHG_WINE_WINDOW_TITLE=39,
 RHG_WINE_BLUR_PREPARED=40,RHG_WINE_BLUR_READY=41,RHG_WINE_BLUR_UNAVAILABLE=42,RHG_WINE_CURSOR_IMAGE=43,
 RHG_WINE_FRAME_HANDOFF=44};
#define RHG_WINE_SESSION_VERSION 1u
/* HELLO-only optional metadata capabilities in reply.framesInFlight. The high
 * bit cannot be mistaken for a legacy maximum frame count (0..2). */
#define RHG_WINE_HELLO_WINDOW_TITLES (UINT32_C(1)<<31)
#define RHG_WINE_HELLO_WINDOW_POINTERS (UINT32_C(1)<<30)
#define RHG_WINE_HELLO_SOURCE_GEOMETRY (UINT32_C(1)<<29)
#define RHG_WINE_HELLO_INPUT_GATE (UINT32_C(1)<<28)
#define RHG_WINE_HELLO_LIVE_OVERLAY (UINT32_C(1)<<27)
#define RHG_WINE_HELLO_CURSOR_IMAGES (UINT32_C(1)<<25)
#define RHG_WINE_HELLO_FRAME_HANDOFF (UINT32_C(1)<<24)
#define RHG_WINE_CLIENT_SOURCE_GEOMETRY (1u<<0)
#define RHG_WINE_CLIENT_INPUT_GATE (1u<<1)
#define RHG_WINE_CLIENT_LIVE_OVERLAY (1u<<2)
#define RHG_WINE_CLIENT_FRAME_HANDOFF (1u<<4)
/* Optional shared AppKit/OpenGL producer; existing Wine peers retain flags 0..7. */
#define RHG_WINDOW_CLIENT_NATIVE_APPKIT (1u<<3)
#define RHG_WINDOW_HELLO_NATIVE_APPKIT (UINT32_C(1)<<26)
/* Negotiated INPUT_GATE peers accept RHG_FOCUS keyCode=2: release held input
 * without changing Win32 activation. Legacy focus remains strictly 0 / 1. */
/* POINTER: windowID/generation bind the request; kind is RHG_POINTER_*,
 * flags is the action and x/y are normalized virtual coordinates. */
typedef struct {
 mach_msg_header_t h;uint32_t magic,version,op,sessionVersion;uint64_t requestID;
 uint8_t nonce[RHG_NONCE_BYTES];
 uint64_t windowID,generation,ownerID;
 uint32_t kind,contextID,windowsPID,flags,width,height,pixelFormat,reserved;
 uint64_t deviceRegistryID;
 double x,y,logicalWidth,logicalHeight;
 double sourceWidth,sourceHeight,contentX,contentY;
} RHGWineRequest;
/* Optional title update: a separate bounded payload never changes V6 or the
 * existing window-state layout. UTF-8, NUL terminated; display only, not logs. */
#define RHG_WINE_TITLE_BYTES 128
 typedef struct {
 mach_msg_header_t h;uint32_t magic,version,op,sessionVersion;uint64_t requestID;
 uint8_t nonce[RHG_NONCE_BYTES];uint64_t windowID,generation;
 char title[RHG_WINE_TITLE_BYTES];
} RHGWineTitleRequest;
_Static_assert(sizeof(RHGWineTitleRequest)<=256,"Wine title receive envelope");
_Static_assert(__builtin_offsetof(RHGWineTitleRequest,windowID)==__builtin_offsetof(RHGWineRequest,windowID),"Wine title identity prefix");
/* Common audited prefix, distinct bounded payload; legacy V6 stays unchanged. */
_Static_assert(sizeof(RHGWineRequest)<=256,"Wine extension receive envelope");
_Static_assert(__builtin_offsetof(RHGWineRequest,nonce)==__builtin_offsetof(RHGRequest,nonce),"Wine audited capability prefix");
/* Explicit external-output-only frame transfer. This is a complex Mach
 * message carrying one IOSurface send right. The IOSurface remains local to
 * macOS; a receiver must read/copy its pixels into its own bounded upload
 * storage before replying ACCEPTED. No IOSurface/Mach handle is a Linux or
 * Vulkan handle. */
enum {RHG_FRAME_SINK_ACCEPTED=0,RHG_FRAME_SINK_RETRY=1,RHG_FRAME_SINK_STOP=2};
enum {RHG_FRAME_FORMAT_BGRA8=1,RHG_FRAME_FORMAT_RGBA8=2};
enum {RHG_FRAME_FLAG_SRGB=1u<<0};
typedef struct {
 mach_msg_header_t h;mach_msg_body_t body;mach_msg_port_descriptor_t port;
 uint32_t magic,version,op,sessionVersion;uint64_t requestID;
 uint8_t nonce[RHG_NONCE_BYTES];uint64_t windowID,generation,frameID,deviceRegistryID;
 uint32_t contextID,width,height,pixelFormat,flags,bytesPerRow,reserved;
 char colorSpaceName[128];
} RHGWineFrameRequest;
_Static_assert(__builtin_offsetof(RHGWineFrameRequest,port)==sizeof(mach_msg_header_t)+sizeof(mach_msg_body_t),"frame Mach descriptor follows body");
_Static_assert(sizeof(RHGWineFrameRequest)<=512,"frame handoff metadata envelope is bounded");
#endif
