/* SPDX-License-Identifier: GPL-3.0-only */
#import <AppKit/AppKit.h>
#import <QuartzCore/QuartzCore.h>
#import "RHGWineProtocol.h"
#import "RHGWineWindows.h"
#import "ReadyHostedView.h"
#import "RHGPointerState.h"
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct {
  dev_t device;
  ino_t inode;
  BOOL enabled;
} RHGWineLoaderIdentity;

static inline BOOL RHGMatchesWineLoaderIdentity(const char *path, RHGWineLoaderIdentity identity) {
  struct stat file;
  return identity.enabled && path && lstat(path, &file) == 0 &&
    S_ISREG(file.st_mode) && file.st_uid == geteuid() && !(file.st_mode & 0022) &&
    file.st_dev == identity.device && file.st_ino == identity.inode;
}

static inline BOOL RHGMatchesExecutable(const char *path, const char *expected, RHGWineLoaderIdentity identity) {
  if (!path || !expected) return NO;
  if (!identity.enabled) return strcmp(path, expected) == 0;
  // WineCX may execute a per-application hard link to the pinned loader.
  return RHGMatchesWineLoaderIdentity(expected, identity) && RHGMatchesWineLoaderIdentity(path, identity);
}

@interface RHGWineScene:NSObject
@property(nonatomic)RHGWineLoaderIdentity wineLoaderIdentity;
@property(nonatomic,readonly)pid_t activePID;
@property(nonatomic,readonly)uint32_t activeKind;
@property(nonatomic,readonly)uint64_t activeWindow;
@property(nonatomic,readonly)uint32_t activeContext;
@property(nonatomic,readonly)BOOL bitmapActive,hasSurface;
@property(nonatomic,readonly)NSCursor*activeCursor;
@property(nonatomic,readonly)BOOL inputGateSupported;
@property(nonatomic,readonly)BOOL liveOverlaySupported;
@property(nonatomic)BOOL cardPresentation;
/* External-only mode receives frame payloads through the separate bounded
 * handoff callback and never attaches a Wine CAContext to the local view. */
@property(nonatomic)BOOL externalFrameOnly;
@property(nonatomic,readonly)BOOL cardsActive;
@property(nonatomic,copy)void(^changed)(void);
-(instancetype)initWithView:(NSView*)view expectedExecutable:(NSString*)path deviceRegistryID:(uint64_t)device;
/* Caller verifies the Mach audit UID, nonce, common header and exact size. */
-(uint32_t)handle:(const RHGWineRequest*)request pid:(pid_t)pid auditVersion:(uint32_t)version reply:(RHGReply*)reply;
-(BOOL)validateExternalFrameRequest:(const RHGWineFrameRequest*)request pid:(pid_t)pid auditVersion:(uint32_t)version;
-(BOOL)externalFrameRequestWasAccepted:(const RHGWineFrameRequest*)request pid:(pid_t)pid;
-(BOOL)commitExternalFrameRequest:(const RHGWineFrameRequest*)request pid:(pid_t)pid;
-(void)resize:(NSSize)size scale:(double)scale;
-(BOOL)input:(RHGInput)input;
-(void)setFocused:(BOOL)focused;
-(void)stop;
-(NSDictionary*)facts;
-(RHGVirtualPointer)pointerForPID:(pid_t)pid window:(uint64_t)window;
-(void)storePointer:(RHGVirtualPointer)pointer pid:(pid_t)pid window:(uint64_t)window;
-(uint32_t)copyWindows:(RHGHostWineWindow*)windows capacity:(uint32_t)capacity;
-(BOOL)focusWindow:(uint64_t)window pid:(pid_t)pid version:(uint32_t)version generation:(uint64_t)generation;
-(BOOL)moveCard:(int)direction;
@end
