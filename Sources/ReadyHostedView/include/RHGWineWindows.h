/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef RHG_WINE_WINDOWS_H
#define RHG_WINE_WINDOWS_H
#include <stdbool.h>
#include <stdint.h>
#define RHG_WINE_MAX_PEERS 16
#define RHG_WINE_MAX_WINDOWS 64
enum {RHG_WINE_BITMAP=1,RHG_WINE_METAL=2,RHG_WINDOW_OPENGL=3};
static inline bool RHGWindowRendererKind(uint32_t kind){return kind==RHG_WINE_METAL||kind==RHG_WINDOW_OPENGL;}
enum {RHG_WINE_VISIBLE=1u<<0,RHG_WINE_MODAL=1u<<1,RHG_WINE_TOOL=1u<<2,RHG_WINE_RESIZABLE=1u<<3,RHG_WINE_DISABLED=1u<<4};
typedef struct {int32_t pid;uint64_t birthSeconds,birthMicroseconds,lastSequence;} RHGWinePeer;
typedef struct {
 int32_t pid;uint64_t hwnd,generation,owner,order;
 uint32_t context,kind,flags,pendingContext,pendingKind;bool ready;
 double x,y,width,height;
} RHGWineWindow;
typedef struct {
 RHGWinePeer peers[RHG_WINE_MAX_PEERS];RHGWineWindow windows[RHG_WINE_MAX_WINDOWS];
 uint64_t order;int active,focused;unsigned peerCount,windowCount;
} RHGWineWindows;
void RHGWineWindowsInit(RHGWineWindows*);
bool RHGWinePeerAdmit(RHGWineWindows*,int32_t pid,uint64_t seconds,uint64_t microseconds);
bool RHGWinePeerSequence(RHGWineWindows*,int32_t pid,uint64_t sequence);
void RHGWinePeerRemove(RHGWineWindows*,int32_t pid);
int RHGWineWindowFind(const RHGWineWindows*,int32_t pid,uint64_t hwnd);
bool RHGWineWindowUpdate(RHGWineWindows*,RHGWineWindow window);
bool RHGWineWindowRemove(RHGWineWindows*,int32_t pid,uint64_t hwnd,uint64_t generation);
bool RHGWineWindowReady(RHGWineWindows*,int32_t pid,uint64_t hwnd,uint64_t generation,uint32_t context);
bool RHGWineWindowFocus(RHGWineWindows*,int32_t pid,uint64_t hwnd,uint64_t generation);
int RHGWineWindowSelect(RHGWineWindows*);
bool RHGWineWindowDirect(const RHGWineWindows*);
#endif
