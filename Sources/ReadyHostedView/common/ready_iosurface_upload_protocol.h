/* SPDX-License-Identifier: GPL-3.0-only */
#pragma once

#include <mach/mach.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define READY_IOSURFACE_UPLOAD_MAGIC UINT32_C(0x52554931) /* RUI1 */
#define READY_IOSURFACE_UPLOAD_VERSION 1u
#define READY_IOSURFACE_UPLOAD_NONCE_BYTES 32u
#define READY_IOSURFACE_UPLOAD_SESSION_BYTES 16u
#define READY_IOSURFACE_UPLOAD_UUID_BYTES 16u
#define READY_IOSURFACE_UPLOAD_COLOR_BYTES 128u
#define READY_IOSURFACE_UPLOAD_PATH_BYTES 1024u
#define READY_IOSURFACE_UPLOAD_SERVICE_NAME_BYTES 256u
#define READY_IOSURFACE_UPLOAD_MAX_INFLIGHT 2u
#define READY_IOSURFACE_UPLOAD_MAX_FRAME_BYTES (64ull * 1024ull * 1024ull)

typedef enum ReadyIOSurfaceUploadMode {
  READY_IOSURFACE_UPLOAD_MODE_INVALID = 0,
  READY_IOSURFACE_UPLOAD_MODE_PHYSICAL_EXTERNAL_GPU = 1,
  READY_IOSURFACE_UPLOAD_MODE_EXPLICIT_CPU_DIAGNOSTIC = 2,
} ReadyIOSurfaceUploadMode;

typedef enum ReadyIOSurfaceUploadPixelFormat {
  READY_IOSURFACE_UPLOAD_FORMAT_INVALID = 0,
  READY_IOSURFACE_UPLOAD_FORMAT_RGBA8_UNORM = 1,
  READY_IOSURFACE_UPLOAD_FORMAT_RGBA8_SRGB = 2,
  READY_IOSURFACE_UPLOAD_FORMAT_BGRA8_UNORM = 3,
  READY_IOSURFACE_UPLOAD_FORMAT_BGRA8_SRGB = 4,
} ReadyIOSurfaceUploadPixelFormat;

/* Stable core VkPhysicalDeviceType wire values. The ARM64 callback module
 * needs only these identities and does not link a Vulkan SDK/loader. */
enum {
  READY_IOSURFACE_UPLOAD_VK_DEVICE_TYPE_OTHER = 0u,
  READY_IOSURFACE_UPLOAD_VK_DEVICE_TYPE_CPU = 4u,
};

typedef enum ReadyIOSurfaceUploadStatus {
  READY_IOSURFACE_UPLOAD_OK = 0,
  READY_IOSURFACE_UPLOAD_RETRY = 1,
  READY_IOSURFACE_UPLOAD_STOPPED = 2,
  READY_IOSURFACE_UPLOAD_INVALID = 3,
  READY_IOSURFACE_UPLOAD_UNAUTHORIZED = 4,
  READY_IOSURFACE_UPLOAD_STALE = 5,
  READY_IOSURFACE_UPLOAD_UNSUPPORTED = 6,
  READY_IOSURFACE_UPLOAD_BUSY = 7,
  READY_IOSURFACE_UPLOAD_TOO_LARGE = 8,
  READY_IOSURFACE_UPLOAD_RECEIVER_FAILED = 9,
  READY_IOSURFACE_UPLOAD_QUARANTINED = 10,
} ReadyIOSurfaceUploadStatus;

typedef enum ReadyIOSurfaceUploadOperation {
  READY_IOSURFACE_UPLOAD_HELLO = 1,
  READY_IOSURFACE_UPLOAD_FRAME = 2,
  READY_IOSURFACE_UPLOAD_STOP_DRAIN = 3,
} ReadyIOSurfaceUploadOperation;

enum {
  READY_IOSURFACE_UPLOAD_FLAG_COLOR_SPACE_KNOWN = 1u << 0,
  READY_IOSURFACE_UPLOAD_FLAG_EXTENDED_DYNAMIC_RANGE = 1u << 1,
  READY_IOSURFACE_UPLOAD_KNOWN_FLAGS = READY_IOSURFACE_UPLOAD_FLAG_COLOR_SPACE_KNOWN |
                                       READY_IOSURFACE_UPLOAD_FLAG_EXTENDED_DYNAMIC_RANGE,
  READY_IOSURFACE_UPLOAD_CAP_PHYSICAL_ADMISSION_VERIFIED = 1u << 0,
  READY_IOSURFACE_UPLOAD_CAP_EXTERNAL_ONLY_PRESENTATION_VERIFIED = 1u << 1,
  READY_IOSURFACE_UPLOAD_CAP_PHYSICAL_OUTPUT_PRESENT = 1u << 2,
};

/* Local spawn-only configuration. The ARM64 launcher writes this exact,
 * bounded record to an inherited pipe; the service never reads configuration
 * or Vulkan paths from the game/Wine environment. Paths are NUL terminated. */
typedef struct ReadyIOSurfaceUploadBootstrapConfig {
  uint32_t struct_size;
  uint32_t version;
  uint32_t mode;
  uint32_t capability_flags;
  uint8_t session_id[READY_IOSURFACE_UPLOAD_SESSION_BYTES];
  uint64_t context_generation;
  uint64_t connection_generation;
  uint64_t control_session_id;
  uint64_t server_generation;
  uint64_t output_generation;
  uint8_t expected_device_uuid[READY_IOSURFACE_UPLOAD_UUID_BYTES];
  uint32_t expected_vendor_id;
  uint32_t expected_device_type; /* Vulkan device type; exact match. */
  uint32_t queue_family_index;
  uint32_t width;
  uint32_t height;
  uint32_t pixel_format;
  uint32_t iosurface_pixel_format;
  uint32_t presentation_export;
  uint32_t maximum_inflight;
  uint64_t maximum_frame_bytes;
  uint64_t expected_source_metal_registry_id;
  int32_t parent_pid;
  uint32_t parent_euid;
  uint64_t parent_start_time_sec;
  uint64_t parent_start_time_usec;
  uint8_t nonce[READY_IOSURFACE_UPLOAD_NONCE_BYTES];
  char bootstrap_service_name[READY_IOSURFACE_UPLOAD_SERVICE_NAME_BYTES];
  char private_loader_path[READY_IOSURFACE_UPLOAD_PATH_BYTES];
  char private_loader_sha256[65];
  char private_icd_path[READY_IOSURFACE_UPLOAD_PATH_BYTES];
  char private_icd_sha256[65];
  char private_icd_manifest_path[READY_IOSURFACE_UPLOAD_PATH_BYTES];
  char private_icd_manifest_sha256[65];
  char data_socket_path[READY_IOSURFACE_UPLOAD_PATH_BYTES];
  char memory_lease_socket_path[READY_IOSURFACE_UPLOAD_PATH_BYTES];
  char memory_lease_descriptor_path[READY_IOSURFACE_UPLOAD_PATH_BYTES];
} ReadyIOSurfaceUploadBootstrapConfig;

/* Exact per-frame metadata. IOSurface is carried by a Mach port descriptor;
 * neither an IOSurface pointer nor CPU address appears in this wire record. */
typedef struct ReadyIOSurfaceUploadFrameMetadata {
  uint8_t session_id[READY_IOSURFACE_UPLOAD_SESSION_BYTES];
  uint64_t context_generation;
  uint64_t connection_generation;
  uint64_t control_session_id;
  uint64_t server_generation;
  uint64_t output_generation;
  uint64_t frame_id;
  uint64_t window_id;
  uint64_t window_generation;
  uint64_t source_metal_registry_id;
  uint64_t producer_process_start_sec;
  uint64_t producer_process_start_usec;
  int32_t producer_pid;
  uint32_t producer_pid_version;
  uint32_t context_id;
  uint32_t surface_id;
  uint32_t width;
  uint32_t height;
  uint32_t bytes_per_row;
  uint32_t pixel_format;
  uint32_t iosurface_pixel_format;
  uint32_t flags;
  uint32_t color_space_name_bytes;
  char color_space_name[READY_IOSURFACE_UPLOAD_COLOR_BYTES];
  uint64_t byte_length;
} ReadyIOSurfaceUploadFrameMetadata;

/* Mach RPC message. Each client call allocates a fresh reply receive right;
 * FRAME requests carry exactly one IOSurface send-right descriptor. */
typedef struct ReadyIOSurfaceUploadMachRequest {
  mach_msg_header_t header;
  mach_msg_body_t body;
  mach_msg_port_descriptor_t surface;
  uint32_t magic;
  uint32_t version;
  uint32_t operation;
  uint32_t reserved;
  uint64_t request_id;
  uint8_t nonce[READY_IOSURFACE_UPLOAD_NONCE_BYTES];
  ReadyIOSurfaceUploadFrameMetadata frame;
} ReadyIOSurfaceUploadMachRequest;

typedef struct ReadyIOSurfaceUploadMachReply {
  mach_msg_header_t header;
  uint32_t magic;
  uint32_t version;
  uint32_t operation;
  uint32_t status;
  uint64_t request_id;
  uint64_t frame_id;
  uint64_t bytes_copied_into_owned_slots;
  uint64_t connection_generation;
  uint64_t control_session_id;
  uint64_t server_generation;
  uint64_t output_generation;
} ReadyIOSurfaceUploadMachReply;

#ifdef __cplusplus
}
#endif
