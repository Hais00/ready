/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef READY_HOSTED_VIEW_H
#define READY_HOSTED_VIEW_H
#include <stdbool.h>
#include <stdint.h>
#include "ReadyHostedGameProtocol.h"
#include "ReadyMetrics.h"
#include "ReadyWineNetwork.h"
#include "ReadyWebFrame.h"
#include "ReadyHUDModel.h"
#include "RHGOverlayTransition.h"
#include "../../../Engine/Host/Recording/ReadyRecordingStream.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef struct RHGHostOpaque *RHGHostRef;
typedef void (*RHGHostFirstFrameCallback)(void *context);
typedef void (*RHGHostOverlayBlurReadyCallback)(void *context);
/* Zero means waiting for another window; one AppKit/GDI, two completed game renderer (Metal/OpenGL). */
typedef void (*RHGHostSurfaceAvailabilityCallback)(void *context,uint32_t kind);
typedef struct {
 int32_t pid;uint32_t processVersion,contextID,width,height,pixelFormat,flags,bytesPerRow;
 uint64_t windowID,generation,frameID,sourceDeviceRegistryID;
 char colorSpaceName[128];
} RHGExternalFrameMetadata;
enum {RHG_EXTERNAL_FRAME_ACCEPTED=0,RHG_EXTERNAL_FRAME_RETRY=1,RHG_EXTERNAL_FRAME_STOP=2};
/* `iosurface` is a borrowed local IOSurfaceRef, never a cross-OS image handle.
 * ACCEPTED means only that the callback finished reading and copied its pixels
 * into bounded owned storage before return; retaining only the IOSurface is
 * insufficient, and this ACK does not mean Vulkan upload or monitor scanout.
 * RETRY keeps the producer's one of two
 * IOSurface slots leased and is retried with the same frameID. STOP terminates
 * the external-only producer; it never falls back to a local drawable. */
typedef uint32_t (*RHGHostExternalFrameHandoffCallback)(
 void *context,void *iosurface,const RHGExternalFrameMetadata *metadata);
/* All calls except copy-metrics are on the main thread. Window/view are AppKit
 * object pointers, never copied/reparented between processes. */
RHGHostRef RHGHostCreate(void *window, bool metalHUD, const char *expectedExecutable, const char *diagnosticPath);
/* Only for the direct Ready renderer, before any guest has connected. The
 * exported BGRA drawable must have a linear, CPU-addressable IOSurface. */
bool RHGHostEnableExternalMetal(RHGHostRef host);
/* After owner approval and before launch, switch this specific renderer to
 * external-only presentation. Direct surface acquires will be refused. */
bool RHGHostEnableNativeDisplay(RHGHostRef host, uint64_t pciRegistryID);
bool RHGHostEnableNativePyrowave(RHGHostRef host);
/* Host-local callbacks on main for the native renderer's Mac window only.
 * Each accepted present has a ticket and a request timestamp. A later
 * result for that ticket carries Metal's presentation time (zero if skipped).
 * Absence of a callback is not evidence that the frame was shown. */
typedef struct {
 uint64_t ticket, requestNS;
 double presentedTime;
 uint32_t width, height, refreshHz, packetBytes, decodeUS, gpuUS;
 bool completed;
} RHGNativeWindowFrame;
#ifdef __BLOCKS__
typedef void (^RHGNativeWindowObserver)(RHGNativeWindowFrame event);
void RHGHostSetNativeWindowObserver(RHGHostRef host, RHGNativeWindowObserver observer);
#endif
uint64_t RHGHostNativeDisplayPresentCount(RHGHostRef host);
/* Experimental remote CoreAnimation transport. Reuses an existing device identity;
 * never creates a host Metal device, drawable pool, or per-frame render RPC. */
RHGHostRef RHGHostCreateRemote(void *window, uint64_t existingDeviceRegistryID, const char *expectedExecutable, const char *diagnosticPath);
/* Require the native remote layer's first presented texture to identify the
 * selected Metal device. This is separate from Wine's remote layer protocol. */
bool RHGHostRequireMetalDevice(RHGHostRef host, uint64_t registryID);
/* Pin the already validated Wine loader before accepting any producer. */
bool RHGHostAllowWineLoaderAliases(RHGHostRef host);
/* Opt-in for a separately attested Wine window-session component. Legacy
 * native/Metal producers keep their original single-peer transport. */
bool RHGHostEnableWineWindowSession(RHGHostRef host);
/* Requires a real frame receiver before enabling the authenticated Wine
 * window-session handshake. This mode suppresses CALayerHost game composition
 * in the local launcher view and rejects producer startup if the peer does not
 * negotiate frame handoff. The context must live until
 * RHGHostStopAndWaitExternalFrames succeeds. No receiver means no external-only
 * launch. */
bool RHGHostEnableWineExternalFrameOutput(
 RHGHostRef host,void *context,RHGHostExternalFrameHandoffCallback callback);
/* Close frame admission and wait for callbacks already reading IOSurface pages.
 * A false result leaves host/context/surfaces quarantined; callers must retain
 * the lease and retry after the producer stop barrier. */
bool RHGHostStopAndWaitExternalFrames(RHGHostRef host,uint32_t timeoutMilliseconds);
bool RHGHostWineLiveOverlaySupported(RHGHostRef host);
void RHGHostSetSurfaceAvailabilityCallback(RHGHostRef host,void *context,RHGHostSurfaceAvailabilityCallback callback);
/* A snapshot is bounded and belongs only to this admitted session. Selection
 * revalidates pid + HWND + generation; no global desktop window adoption. */
#define RHG_HOST_WINE_MAX_WINDOWS 64
 typedef struct {
 int32_t pid;uint32_t processVersion,flags,kind;uint64_t windowID,generation,ownerID;
 bool active;char title[128];
} RHGHostWineWindow;
 typedef void (*RHGHostWineWindowsChangedCallback)(void *context);
uint32_t RHGHostCopyWineWindows(RHGHostRef host,RHGHostWineWindow *windows,uint32_t capacity);
bool RHGHostFocusWineWindow(RHGHostRef host,int32_t pid,uint32_t processVersion,uint64_t windowID,uint64_t generation);
void RHGHostSetWineCardPresentation(RHGHostRef host,bool enabled);
bool RHGHostWineCardsActive(RHGHostRef host);
bool RHGHostMoveWineCard(RHGHostRef host,int32_t direction);
void RHGHostSetWineWindowsChangedCallback(RHGHostRef host,void *context,RHGHostWineWindowsChangedCallback callback);
void *RHGHostGetView(RHGHostRef host);
const char *RHGHostService(RHGHostRef host);
const char *RHGHostNonce(RHGHostRef host);
void RHGHostSetFirstFrameCallback(RHGHostRef host, void *context, RHGHostFirstFrameCallback callback);
/* Remote-layer mode: whether the guest's layer is attached to the view. */
bool RHGHostRemoteLayerAttached(RHGHostRef host);
/* Remote-layer mode, attached, first frame not yet announced: hand over to the
 * game now (the first-frame callback runs, as for a native presentation).
 * For an engine whose own presentation layer reports frames it drew into the
 * attached layer while the native presentation time stays zero. */
bool RHGHostAnnounceEngineFirstFrame(RHGHostRef host);
/* Physical pointer ownership remains in Ready. Enable only for the active
 * hosted session; focus/Space/console loss releases independently of guest IPC. */
void RHGHostSetPointerEnabled(RHGHostRef host, bool enabled);
/* In-window overlay gates guest input and releases only this host's pointer. */
void RHGHostSetOverlayVisible(RHGHostRef host, bool visible);
void RHGHostSetOverlayGPUBlurEnabled(RHGHostRef host, bool enabled);
void RHGHostSetOverlayBlurReadyCallback(RHGHostRef host, void *context, RHGHostOverlayBlurReadyCallback callback);
void RHGHostSetOverlayBlurUnavailableCallback(RHGHostRef host, void *context, RHGHostOverlayBlurReadyCallback callback);
void RHGHostSetOverlayBlurPlaceholderView(RHGHostRef host, void *view);
void RHGHostSetOverlayUIReady(RHGHostRef host, bool ready);
void RHGHostRequestOverlayTransition(RHGHostRef host, bool visible);
bool RHGHostGetOverlayTransition(RHGHostRef host, RHGOverlayTransition *transition, uint64_t *epoch);
bool RHGHostPointerCaptured(RHGHostRef host);
void RHGHostStop(RHGHostRef host);
void RHGHostDestroy(RHGHostRef host);
void RHGHostResize(RHGHostRef host);
/* Successful direct-surface present calls, independent of asynchronous
 * diagnostic output and display timestamps. Zero for remote layers. */
uint64_t RHGHostSurfacePresentCount(RHGHostRef host);
uint32_t RHGHostWindowNumber(RHGHostRef host);
int32_t RHGHostGuestPID(RHGHostRef host);
#ifdef __cplusplus
}
#endif
#ifdef __OBJC__
// Expose the pinned uploader owner through the SwiftPM ReadyHostedView module.
// This header reimports ReadyHostedView.h under its guard and adds no C-only
// dependency for native C consumers.
#import "ReadyIOSurfaceUploadClient.h"
#import "ReadyLinuxGameView.h"
#endif
#endif
