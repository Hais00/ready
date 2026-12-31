// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
#ifndef READY_DIRECT_VULKAN_HANDOFF_H
#define READY_DIRECT_VULKAN_HANDOFF_H

#include "ReadyDirectVulkanReadback.h"

#ifdef __cplusplus
extern "C" {
#endif

enum { READY_DIRECT_VULKAN_BACKEND_VERSION = 1 };

typedef struct {
    uint32_t version;
    uint32_t size;
    uint32_t vendor_id;
    uint32_t device_id;
    ReadyDirectVulkanPCIAddress pci_address;
    PFN_vk_icdGetInstanceProcAddr icd_resolver;
    void *context;
    void (*release)(void *context);
} ReadyDirectVulkanBackendV1;

typedef struct ReadyDirectVulkanHandoff ReadyDirectVulkanHandoff;

/* Pass the trusted native Khronos loader and a descriptor that owns a
 * trusted, Darwin-callable NVIDIA ICD. The backend supplies its exact
 * physical PCI address and a release callback that remains callable until
 * it runs. Driver dispatch functions must also be Darwin-callable. The
 * caller keeps the loader alive and serializes calls on a thread that the
 * backend supports.
 *
 * Initialize *handoff to NULL. Bad arguments, an unsupported descriptor
 * layout, or a missing callback/resolver leave the descriptor with the caller.
 * Otherwise begin clears the descriptor and takes ownership even on failure.
 * Once Vulkan resources are no longer in use, the callback runs exactly once.
 * A successful begin queues the readback and does not attest its result.
 */
VkResult ready_direct_vulkan_handoff_begin(PFN_vkGetInstanceProcAddr loader_resolver,
                                           ReadyDirectVulkanBackendV1 *backend,
                                           ReadyDirectVulkanHandoff **handoff);

/* Poll the submitted readback. A timeout or unconfirmed completion retains
 * the handoff and every dependency. A terminal failure cleans up and clears
 * *handoff. VK_SUCCESS means the device passed readback verification. */
VkResult ready_direct_vulkan_handoff_finish(ReadyDirectVulkanHandoff **handoff, uint64_t timeout_ns,
                                            ReadyDirectVulkanReadbackReport *report);

/* Borrow the verified binding until close. Release objects created from this
 * binding before closing it. The accessor returns NULL during readback. */
const ReadyDirectVulkanBinding *ready_direct_vulkan_handoff_binding(const ReadyDirectVulkanHandoff *handoff);

/* Return VK_NOT_READY while readback owns a submission. Otherwise destroy
 * the instance before releasing the backend. A NULL *handoff is already closed. */
VkResult ready_direct_vulkan_handoff_close(ReadyDirectVulkanHandoff **handoff);

#ifdef __cplusplus
}
#endif

#endif
