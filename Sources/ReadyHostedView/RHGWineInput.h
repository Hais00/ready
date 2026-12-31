/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef RHG_WINE_INPUT_H
#define RHG_WINE_INPUT_H
#include "RHGInputMotion.h"
/* Main-thread bounded queues keep route order independently of NSEvent time.
 * Window slots/creation order must never reorder focus loss after focus gain. */
typedef struct {RHGInputQueue input;uint64_t order[RHG_INPUT_QUEUE_CAPACITY];} RHGWineInputQueue;
static inline void RHGWineInputClear(RHGWineInputQueue*q){RHGInputQueueClear(&q->input);}
static inline void RHGWineInputBarrier(RHGWineInputQueue*q){RHGInputQueueBarrier(&q->input);}
static inline uint64_t RHGWineInputFirst(const RHGWineInputQueue*q){return q->input.count?q->order[0]:UINT64_MAX;}
static inline bool RHGWineInputPush(RHGWineInputQueue*q,RHGInput event,uint64_t order){
 if(!order||order==UINT64_MAX)return false;
 RHGInput merged;
 if(q->input.count&&q->input.mergeAllowed&&RHGInputMergeMotion(q->input.events[q->input.count-1],event,&merged)){
  q->input.events[q->input.count-1]=merged;return true;
 }
 if(q->input.count==RHG_INPUT_QUEUE_CAPACITY){
  uint32_t motion=0;while(motion<q->input.count&&q->input.events[motion].type!=RHG_MOUSE_MOVE)motion++;
  if(motion==q->input.count)return false;
  memmove(q->input.events+motion,q->input.events+motion+1,(q->input.count-motion-1)*sizeof(RHGInput));
  memmove(q->order+motion,q->order+motion+1,(q->input.count-motion-1)*sizeof(uint64_t));q->input.count--;
 }
 uint32_t at=q->input.count++;q->input.events[at]=event;q->order[at]=order;q->input.mergeAllowed=event.type==RHG_MOUSE_MOVE;return true;
}
static inline uint32_t RHGWineInputPopBefore(RHGWineInputQueue*q,RHGInput*out,uint32_t capacity,uint64_t before){
 uint32_t count=0;while(count<q->input.count&&count<capacity&&q->order[count]<before)count++;
 if(!count)return 0;
 memcpy(out,q->input.events,count*sizeof(RHGInput));q->input.count-=count;
 memmove(q->input.events,q->input.events+count,q->input.count*sizeof(RHGInput));
 memmove(q->order,q->order+count,q->input.count*sizeof(uint64_t));if(!q->input.count)q->input.mergeAllowed=false;return count;
}
#endif
