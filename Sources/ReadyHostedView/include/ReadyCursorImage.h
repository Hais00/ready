/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef READY_CURSOR_IMAGE_H
#define READY_CURSOR_IMAGE_H
#import <AppKit/AppKit.h>
#include "RHGWineProtocol.h"
#define RHG_CURSOR_MAX_PIXELS 256u
#define RHG_CURSOR_MAX_BYTES (RHG_CURSOR_MAX_PIXELS*RHG_CURSOR_MAX_PIXELS*4u)
/* Separate optional payload; original V6 requests/replies keep their layout. */
typedef struct {
 mach_msg_header_t h;uint32_t magic,version,op,sessionVersion;uint64_t requestID;
 uint8_t nonce[RHG_NONCE_BYTES];uint64_t windowID,generation;
 uint32_t width,height,byteCount,reserved;
 double logicalWidth,logicalHeight,hotX,hotY;
 uint8_t rgba[];
} RHGCursorImageRequest;
_Static_assert(offsetof(RHGCursorImageRequest,windowID)==offsetof(RHGWineRequest,windowID),"cursor identity prefix");
static inline BOOL RHGCursorImageValid(const RHGCursorImageRequest*q,size_t length){
 return length>=sizeof(*q)&&q->width&&q->height&&q->width<=RHG_CURSOR_MAX_PIXELS&&q->height<=RHG_CURSOR_MAX_PIXELS&&
  q->byteCount==q->width*q->height*4u&&length==sizeof(*q)+q->byteCount&&!q->reserved&&
  isfinite(q->logicalWidth)&&isfinite(q->logicalHeight)&&q->logicalWidth>0&&q->logicalHeight>0&&q->logicalWidth<=256&&q->logicalHeight<=256&&
  isfinite(q->hotX)&&isfinite(q->hotY)&&q->hotX>=0&&q->hotY>=0&&q->hotX<q->logicalWidth&&q->hotY<q->logicalHeight;
}
static inline NSMutableData*RHGEncodeCursor(NSCursor*cursor,uint64_t window,uint64_t generation){
 if(!cursor)return nil;NSImage*image=cursor.image;NSSize logical=image.size;NSPoint hot=cursor.hotSpot;
 if(!isfinite(logical.width)||!isfinite(logical.height)||logical.width<=0||logical.height<=0||logical.width>256||logical.height>256)return nil;
 NSRect rect=NSMakeRect(0,0,logical.width,logical.height);CGImageRef source=[image CGImageForProposedRect:&rect context:nil hints:nil];if(!source)return nil;
 size_t width=CGImageGetWidth(source),height=CGImageGetHeight(source);if(!width||!height||width>256||height>256)return nil;
 NSMutableData*data=[NSMutableData dataWithLength:sizeof(RHGCursorImageRequest)+width*height*4];RHGCursorImageRequest*q=data.mutableBytes;
 *q=(RHGCursorImageRequest){.op=RHG_WINE_CURSOR_IMAGE,.sessionVersion=RHG_WINE_SESSION_VERSION,.windowID=window,.generation=generation,.width=(uint32_t)width,.height=(uint32_t)height,.byteCount=(uint32_t)(width*height*4),.logicalWidth=logical.width,.logicalHeight=logical.height,.hotX=hot.x,.hotY=hot.y};
 if(!RHGCursorImageValid(q,data.length))return nil;
 CGColorSpaceRef color=CGColorSpaceCreateDeviceRGB();CGContextRef context=CGBitmapContextCreate(q->rgba,width,height,8,width*4,color,kCGImageAlphaPremultipliedLast|kCGBitmapByteOrder32Big);CGColorSpaceRelease(color);if(!context)return nil;
 CGContextDrawImage(context,CGRectMake(0,0,width,height),source);CGContextRelease(context);return data;
}
static inline NSCursor*RHGDecodeCursor(const RHGCursorImageRequest*q,size_t length){
 if(!RHGCursorImageValid(q,length))return nil;
 CFDataRef data=CFDataCreate(kCFAllocatorDefault,q->rgba,q->byteCount);CGDataProviderRef provider=CGDataProviderCreateWithCFData(data);CFRelease(data);
 CGColorSpaceRef color=CGColorSpaceCreateDeviceRGB();CGImageRef image=CGImageCreate(q->width,q->height,8,32,q->width*4,color,kCGImageAlphaPremultipliedLast|kCGBitmapByteOrder32Big,provider,NULL,false,kCGRenderingIntentDefault);CGColorSpaceRelease(color);CGDataProviderRelease(provider);if(!image)return nil;
 NSImage*ns=[[NSImage alloc]initWithCGImage:image size:NSMakeSize(q->logicalWidth,q->logicalHeight)];CGImageRelease(image);
 return [[NSCursor alloc]initWithImage:ns hotSpot:NSMakePoint(q->hotX,q->hotY)];
}
#endif
