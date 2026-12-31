// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
#ifndef READY_DIRECT_VULKAN_LIBRARY_PROBE_H
#define READY_DIRECT_VULKAN_LIBRARY_PROBE_H

#include "ReadyDirectVulkanHandoff.h"

#ifdef __cplusplus
extern "C" {
#endif

#define READY_DIRECT_VULKAN_ACQUIRE_SYMBOL "ready_direct_vulkan_acquire_backend_v1"

/* The backend dylib exports READY_DIRECT_VULKAN_ACQUIRE_SYMBOL with this
 * signature. Ready supplies the v1 version and size. The backend preserves
 * both fields. Every non-NULL release callback transfers a cleanup obligation
 * to Ready, including on failure. Otherwise the backend has already cleaned
 * up its partial work. VK_SUCCESS requires an owned ICD descriptor. After
 * release returns, no remaining worker or callback may call into the image.
 */
typedef VkResult (*ReadyDirectVulkanAcquireBackendV1)(ReadyDirectVulkanBackendV1 *backend);
VkResult ready_direct_vulkan_acquire_backend_v1(ReadyDirectVulkanBackendV1 *backend);

typedef enum {
    READY_DIRECT_VULKAN_OFFLINE_FIXTURE = 1,
    READY_DIRECT_VULKAN_NVIDIA_OPENPCI = 2,
} ReadyDirectVulkanLibraryProvenance;

typedef struct {
    const char *trusted_loader_path;
    const char *trusted_backend_path;
    ReadyDirectVulkanLibraryProvenance provenance;
} ReadyDirectVulkanLibraryProbeRequest;

typedef enum {
    READY_DIRECT_VULKAN_PROBE_ARGUMENTS,
    READY_DIRECT_VULKAN_PROBE_LOADER,
    READY_DIRECT_VULKAN_PROBE_BACKEND,
    READY_DIRECT_VULKAN_PROBE_ACQUIRE,
    READY_DIRECT_VULKAN_PROBE_SUBMIT,
    READY_DIRECT_VULKAN_PROBE_READBACK,
    READY_DIRECT_VULKAN_PROBE_WINE_INSTALL,
    READY_DIRECT_VULKAN_PROBE_WINE_RETIRE,
} ReadyDirectVulkanLibraryProbeStage;

typedef struct {
    ReadyDirectVulkanLibraryProbeStage stage;
    ReadyDirectVulkanLibraryProvenance provenance;
    VkBool32 pending;
    VkBool32 readback_verified;
    uint32_t vendor_id;
    uint32_t device_id;
    ReadyDirectVulkanPCIAddress pci_address;
    ReadyDirectVulkanReadbackReport readback;
    char library_error[256];
} ReadyDirectVulkanLibraryProbeReport;

typedef struct ReadyDirectVulkanLibraryProbe ReadyDirectVulkanLibraryProbe;
typedef struct ReadyDirectVulkanWineSession ReadyDirectVulkanWineSession;

/* Supply absolute paths to trusted native images. Opening a dylib can run its
 * constructors. The caller supplies trustworthy provenance for the backend.
 * Initialize *probe to NULL. VK_SUCCESS queues the verification and returns
 * a probe that the caller must keep polling. It does not report a verification.
 * Serialize calls on a thread supported by the backend.
 */
VkResult ready_direct_vulkan_library_probe_begin(const ReadyDirectVulkanLibraryProbeRequest *request,
                                                 ReadyDirectVulkanLibraryProbe **probe,
                                                 ReadyDirectVulkanLibraryProbeReport *report);

/* Bounded wait. An unfinished submission retains the probe and both images.
 * A completed attempt retires the device and driver, unloads both images and
 * clears *probe. Readback and the caller's provenance are reported separately
 * from API status. Physical ownership requires independent verification.
 */
VkResult ready_direct_vulkan_library_probe_finish(ReadyDirectVulkanLibraryProbe **probe,
                                                  uint64_t timeout_ns, ReadyDirectVulkanLibraryProbeReport *report);

/* Poll a readback and install the trusted packaged Wine facade only upon
 * verification. Supply its absolute path and initialize *session to NULL.
 * A pending readback keeps *probe and opens no facade. A terminal attempt
 * clears *probe. Success transfers both trusted libraries and the completed
 * handoff to *session. An offline fixture remains offline provenance. */
VkResult ready_direct_vulkan_library_probe_finish_for_wine(ReadyDirectVulkanLibraryProbe **probe,
                                                           uint64_t timeout_ns, const char *trusted_wine_path,
                                                           ReadyDirectVulkanWineSession **session,
                                                           ReadyDirectVulkanLibraryProbeReport *report);

/* Retire only after all Wine Vulkan threads are quiesced, all devices and
 * instances are destroyed, and Wine will no longer use cached resolver or
 * native command pointers. VK_NOT_READY retains the entire session. Upon
 * success the facade is deactivated before any native owner is released. */
VkResult ready_direct_vulkan_library_wine_retire(ReadyDirectVulkanWineSession **session, VkBool32 wine_threads_quiesced,
                                               ReadyDirectVulkanLibraryProbeReport *report);

#ifdef __cplusplus
}
#endif

#endif
