/* SPDX-License-Identifier: GPL-3.0-only */
#pragma once

#include <ReadyHostedView.h>
#include "../common/ready_iosurface_upload_protocol.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ReadyIOSurfaceUploadClientOpaque *ReadyIOSurfaceUploadClientRef;

typedef struct ReadyIOSurfaceUploadClientConfig {
    uint32_t struct_size;
    char service_binary_path[READY_IOSURFACE_UPLOAD_PATH_BYTES];
    char service_binary_sha256[65];
    ReadyIOSurfaceUploadBootstrapConfig service;
    uint32_t rpc_send_timeout_ms;
    uint32_t rpc_reply_timeout_ms;
    uint32_t stop_timeout_ms;
} ReadyIOSurfaceUploadClientConfig;

typedef struct ReadyIOSurfaceUploadClientStats {
    uint32_t struct_size;
    uint32_t state;
    uint64_t callbacks_started;
    uint64_t accepted_after_owned_copy;
    uint64_t retry_no_copy;
    uint64_t stopped_or_rejected;
    uint64_t bytes_acknowledged_copied;
    uint64_t last_frame_id;
    uint32_t last_status;
    uint32_t physical_output_proven;
} ReadyIOSurfaceUploadClientStats;

// Starts the x86_64 uploader as a separate child with a sanitized private
// Vulkan environment. The app/game process never dlopens the private ICD.
ReadyIOSurfaceUploadStatus ready_iosurface_upload_client_create(
    const ReadyIOSurfaceUploadClientConfig *config,
    ReadyIOSurfaceUploadClientRef *out_client);

// ABI-compatible callback for attempt09's actual RHGHostExternalFrameHandoffCallback.
// It forwards a local IOSurface Mach right and fixed metadata only. The receiver
// copies into owned bounded slots before this callback returns ACCEPTED.
uint32_t ready_iosurface_upload_client_frame_handoff_callback(
    void *context, void *iosurface,
    const RHGExternalFrameMetadata *metadata);

ReadyIOSurfaceUploadStatus ready_iosurface_upload_client_get_stats(
    ReadyIOSurfaceUploadClientRef client,
    ReadyIOSurfaceUploadClientStats *stats);

// Attachment means one authenticated Wine callback reached the remote receiver
// and returned only after its pixels were copied into a bounded owned slot.
// It is not Vulkan fence completion, present completion, or physical scanout.
ReadyIOSurfaceUploadStatus ready_iosurface_upload_client_wait_for_first_owned_copy(
    ReadyIOSurfaceUploadClientRef client, uint32_t timeout_milliseconds);

// Call only after RHGHostStopAndWaitExternalFrames succeeded. It closes client
// admission, drains helper callbacks/receiver fences, then waits for exact child
// reap. Pending/quarantine retains the handle; it never releases callback context.
ReadyIOSurfaceUploadStatus ready_iosurface_upload_client_stop_and_drain(
    ReadyIOSurfaceUploadClientRef client, uint32_t timeout_milliseconds);

ReadyIOSurfaceUploadStatus ready_iosurface_upload_client_destroy(
    ReadyIOSurfaceUploadClientRef *client);

#ifdef __cplusplus
}
#endif
