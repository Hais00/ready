// SPDX-License-Identifier: GPL-3.0-only
#include "ReadyDirectVulkanHandoff.h"

#include <stdlib.h>

struct ReadyDirectVulkanHandoff {
    ReadyDirectVulkanBinding binding;
    ReadyDirectVulkanReadback *readback;
    void *backend_context;
    void (*release_backend)(void *context);
};

static void release_handoff(ReadyDirectVulkanHandoff **handoff)
{
    ReadyDirectVulkanHandoff *value = *handoff;
    *handoff = NULL;
    ready_direct_vulkan_close(&value->binding);
    void *context = value->backend_context;
    void (*release)(void *) = value->release_backend;
    free(value);
    release(context);
}

VkResult ready_direct_vulkan_handoff_begin(PFN_vkGetInstanceProcAddr loader_resolver,
                                           ReadyDirectVulkanBackendV1 *backend,
                                           ReadyDirectVulkanHandoff **handoff)
{
    if (loader_resolver == NULL || backend == NULL || handoff == NULL || *handoff != NULL) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (backend->version != READY_DIRECT_VULKAN_BACKEND_VERSION || backend->size < sizeof(*backend) ||
        backend->icd_resolver == NULL || backend->release == NULL) {
        return VK_ERROR_INCOMPATIBLE_DRIVER;
    }
    const ReadyDirectVulkanBackendV1 owner = *backend;
    *backend = (ReadyDirectVulkanBackendV1){0};
    if (owner.device_id == 0 || owner.device_id >= UINT16_MAX) {
        owner.release(owner.context);
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    ReadyDirectVulkanHandoff *value = calloc(1, sizeof(*value));
    if (value == NULL) {
        owner.release(owner.context);
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    value->backend_context = owner.context;
    value->release_backend = owner.release;
    const ReadyDirectVulkanSelector selector = {
        .vendor_id = owner.vendor_id,
        .device_id = owner.device_id,
        .pci_address = &owner.pci_address,
    };
    VkResult result = ready_direct_vulkan_open(loader_resolver, owner.icd_resolver, &selector, &value->binding);
    if (result == VK_SUCCESS) {
        result = ready_direct_vulkan_readback_start(&value->binding, &value->readback);
    }
    if (result == VK_SUCCESS) {
        *handoff = value;
    } else {
        release_handoff(&value);
    }
    return result;
}

VkResult ready_direct_vulkan_handoff_finish(ReadyDirectVulkanHandoff **handoff, uint64_t timeout_ns,
                                            ReadyDirectVulkanReadbackReport *report)
{
    if (handoff == NULL || *handoff == NULL || (*handoff)->readback == NULL || report == NULL) {
        if (report != NULL) {
            *report = (ReadyDirectVulkanReadbackReport){0};
        }
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    ReadyDirectVulkanHandoff *value = *handoff;
    const VkResult result = ready_direct_vulkan_readback_finish(&value->readback, timeout_ns, report);
    if (result != VK_SUCCESS && value->readback == NULL) {
        release_handoff(handoff);
    }
    return result;
}

const ReadyDirectVulkanBinding *ready_direct_vulkan_handoff_binding(const ReadyDirectVulkanHandoff *handoff)
{
    return handoff != NULL && handoff->readback == NULL ? &handoff->binding : NULL;
}

VkResult ready_direct_vulkan_handoff_close(ReadyDirectVulkanHandoff **handoff)
{
    if (handoff == NULL) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (*handoff == NULL) {
        return VK_SUCCESS;
    }
    if ((*handoff)->readback != NULL) {
        return VK_NOT_READY;
    }
    release_handoff(handoff);
    return VK_SUCCESS;
}
