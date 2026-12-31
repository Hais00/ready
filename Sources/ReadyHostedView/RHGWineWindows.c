/* SPDX-License-Identifier: GPL-3.0-only */
#include "RHGWineWindows.h"
#include <string.h>
#include <math.h>
#include <limits.h>
static int peer(const RHGWineWindows*s,int32_t pid){for(unsigned i=0;i<RHG_WINE_MAX_PEERS;i++)if(s->peers[i].pid==pid)return (int)i;return -1;}
static int owner_index(const RHGWineWindows*s,uint64_t hwnd){for(unsigned i=0;i<RHG_WINE_MAX_WINDOWS;i++)if(s->windows[i].pid&&s->windows[i].hwnd==hwnd)return (int)i;return -1;}
void RHGWineWindowsInit(RHGWineWindows*s){memset(s,0,sizeof(*s));s->active=s->focused=-1;}
bool RHGWinePeerAdmit(RHGWineWindows*s,int32_t pid,uint64_t sec,uint64_t usec){
 if(pid<=0||!sec||usec>=1000000)return false;int i=peer(s,pid);
 if(i>=0)return s->peers[i].birthSeconds==sec&&s->peers[i].birthMicroseconds==usec;
 if(s->peerCount==RHG_WINE_MAX_PEERS)return false;
 for(i=0;i<RHG_WINE_MAX_PEERS;i++)if(!s->peers[i].pid){s->peers[i]=(RHGWinePeer){pid,sec,usec,0};s->peerCount++;return true;}return false;
}
bool RHGWinePeerSequence(RHGWineWindows*s,int32_t pid,uint64_t sequence){int i=peer(s,pid);if(i<0||sequence<=s->peers[i].lastSequence)return false;s->peers[i].lastSequence=sequence;return true;}
int RHGWineWindowFind(const RHGWineWindows*s,int32_t pid,uint64_t hwnd){for(unsigned i=0;i<RHG_WINE_MAX_WINDOWS;i++)if(s->windows[i].pid==pid&&s->windows[i].hwnd==hwnd)return (int)i;return -1;}
static bool visible(const RHGWineWindow*w){return w->pid>0&&w->context&&w->ready&&(w->flags&RHG_WINE_VISIBLE);}
int RHGWineWindowSelect(RHGWineWindows*s){
 int chosen=-1;uint64_t order=0;
 for(unsigned i=0;i<RHG_WINE_MAX_WINDOWS;i++){RHGWineWindow*w=&s->windows[i];if(!visible(w)||((w->flags&RHG_WINE_TOOL)&&!(w->flags&RHG_WINE_MODAL)))continue;if(w->order>order){chosen=(int)i;order=w->order;}}
 /* Explicit UI/mouse focus is independent from the owned-window z-order.
  * A modeless owned window must not undo explicit selection of its owner. Metadata refresh must not steal that focus. */
 if(s->focused>=0){RHGWineWindow*w=&s->windows[s->focused];if(visible(w)&&!(w->flags&RHG_WINE_TOOL))chosen=s->focused;else s->focused=-1;}
 /* An owned modal remains in front of its owner even if the owner is raised.
  * Follow a bounded owner chain; untrusted cycles cannot monopolize dispatch. */
 for(unsigned depth=0;chosen>=0&&depth<RHG_WINE_MAX_WINDOWS;depth++){
  int modal=-1;order=0;RHGWineWindow*owner=&s->windows[chosen];
  for(unsigned i=0;i<RHG_WINE_MAX_WINDOWS;i++){RHGWineWindow*w=&s->windows[i];if(visible(w)&&(!(w->flags&RHG_WINE_TOOL)||(w->flags&RHG_WINE_MODAL))&&((w->flags&RHG_WINE_MODAL)||(owner->flags&RHG_WINE_DISABLED))&&w->owner==owner->hwnd&&w->order>order){modal=(int)i;order=w->order;}}
  if(modal<0)break;chosen=modal;
 }
 s->active=chosen;return chosen;
}
bool RHGWineWindowUpdate(RHGWineWindows*s,RHGWineWindow w){
 if(peer(s,w.pid)<0||!w.hwnd||!w.generation||w.owner==w.hwnd||(w.kind!=RHG_WINE_BITMAP&&!RHGWindowRendererKind(w.kind))||
    (w.flags&~31u)||!isfinite(w.x)||!isfinite(w.y)||!isfinite(w.width)||!isfinite(w.height)||fabs(w.x)>65536||fabs(w.y)>65536||w.width<1||w.height<1||w.width>16384||w.height>16384||s->order==UINT64_MAX)return false;
 int i=RHGWineWindowFind(s,w.pid,w.hwnd);bool added=i<0;
 for(unsigned n=0;n<RHG_WINE_MAX_WINDOWS;n++)if(s->windows[n].pid&&s->windows[n].pid!=w.pid&&s->windows[n].hwnd==w.hwnd)return false;
 if(i>=0){RHGWineWindow*old=&s->windows[i];if(w.generation!=old->generation)return false;w.order=old->order;w.ready=old->ready;
  if(old->ready&&(w.context!=old->context||w.kind!=old->kind)){w.pendingContext=w.context;w.pendingKind=w.kind;w.context=old->context;w.kind=old->kind;}
  else{w.pendingContext=old->pendingContext;w.pendingKind=old->pendingKind;}
  if((w.flags&RHG_WINE_VISIBLE)&&!(old->flags&RHG_WINE_VISIBLE))w.order=s->order+1;
 }else{
  if(s->windowCount==RHG_WINE_MAX_WINDOWS)return false;
  for(i=0;i<RHG_WINE_MAX_WINDOWS;i++)if(!s->windows[i].pid)break;
  w.order=s->order+1;w.ready=false;w.pendingContext=0;w.pendingKind=0;
 }
 /* An owner chain must remain acyclic, including previously missing owners. */
 uint64_t owner=w.owner;
 for(unsigned n=0;owner&&n<RHG_WINE_MAX_WINDOWS;n++){if(owner==w.hwnd)return false;int p=owner_index(s,owner);if(p<0)break;owner=s->windows[p].owner;}
 if(!(w.flags&RHG_WINE_TOOL)&&(w.flags&RHG_WINE_VISIBLE)&&(added||!(s->windows[i].flags&RHG_WINE_VISIBLE)))s->focused=-1;
 s->windows[i]=w;if(w.order>s->order)s->order=w.order;if(added)s->windowCount++;RHGWineWindowSelect(s);return true;
}
bool RHGWineWindowReady(RHGWineWindows*s,int32_t pid,uint64_t hwnd,uint64_t generation,uint32_t context){
 int i=RHGWineWindowFind(s,pid,hwnd);if(i<0||!context||s->windows[i].generation!=generation)return false;
 RHGWineWindow*w=&s->windows[i];
 if(w->pendingContext==context){w->context=w->pendingContext;w->kind=w->pendingKind;w->pendingContext=0;w->pendingKind=0;}
 else if(w->context!=context)return false;
 w->ready=true;RHGWineWindowSelect(s);return true;
}
bool RHGWineWindowRemove(RHGWineWindows*s,int32_t pid,uint64_t hwnd,uint64_t generation){int i=RHGWineWindowFind(s,pid,hwnd);if(i<0||s->windows[i].generation!=generation)return false;if(s->focused==i)s->focused=-1;memset(&s->windows[i],0,sizeof(s->windows[i]));s->windowCount--;RHGWineWindowSelect(s);return true;}
void RHGWinePeerRemove(RHGWineWindows*s,int32_t pid){int p=peer(s,pid);if(p<0)return;for(unsigned i=0;i<RHG_WINE_MAX_WINDOWS;i++)if(s->windows[i].pid==pid){if(s->focused==(int)i)s->focused=-1;memset(&s->windows[i],0,sizeof(s->windows[i]));s->windowCount--;}memset(&s->peers[p],0,sizeof(s->peers[p]));s->peerCount--;RHGWineWindowSelect(s);}
bool RHGWineWindowFocus(RHGWineWindows*s,int32_t pid,uint64_t hwnd,uint64_t generation){int i=RHGWineWindowFind(s,pid,hwnd);if(i<0||!visible(&s->windows[i])||(s->windows[i].flags&RHG_WINE_TOOL)||s->windows[i].generation!=generation||s->order==UINT64_MAX)return false;/* Raise blocking owned dialogs too. Selecting a disabled launcher must not leave
 * its modal receiving input behind the launcher's newer visual z-order. */
 if(s->order>UINT64_MAX-RHG_WINE_MAX_WINDOWS)return false;
 s->focused=i;s->windows[i].order=++s->order;
 bool raised[RHG_WINE_MAX_WINDOWS]={0};raised[i]=true;
 for(unsigned n=0;n<RHG_WINE_MAX_WINDOWS;n++){
  int next=-1;uint64_t oldest=UINT64_MAX;
  for(unsigned j=0;j<RHG_WINE_MAX_WINDOWS;j++){
   RHGWineWindow*w=&s->windows[j];int parent=owner_index(s,w->owner);
   if(!raised[j]&&visible(w)&&parent>=0&&raised[parent]&&((w->flags&(RHG_WINE_MODAL|RHG_WINE_TOOL))||(s->windows[parent].flags&RHG_WINE_DISABLED))&&w->order<oldest){next=(int)j;oldest=w->order;}
  }
  if(next<0)break;raised[next]=true;s->windows[next].order=++s->order;
 }
 RHGWineWindowSelect(s);return true;}
bool RHGWineWindowDirect(const RHGWineWindows*s){
 if(s->active<0||!RHGWindowRendererKind(s->windows[s->active].kind))return false;
 const RHGWineWindow*active=&s->windows[s->active];
 for(unsigned i=0;i<RHG_WINE_MAX_WINDOWS;i++){const RHGWineWindow*w=&s->windows[i];if(w->pid&&(w->flags&RHG_WINE_VISIBLE)&&((RHGWindowRendererKind(w->pendingKind)&&w->pendingContext)||(!w->ready&&RHGWindowRendererKind(w->kind)&&w->context)))return false;}
 for(unsigned i=0;i<RHG_WINE_MAX_WINDOWS;i++)if((int)i!=s->active&&visible(&s->windows[i])&&s->windows[i].order>active->order)return false;
 return true;
}
