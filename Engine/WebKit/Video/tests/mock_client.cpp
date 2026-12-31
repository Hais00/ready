// SPDX-License-Identifier: GPL-3.0-only
// Only linked into the test driver with LinuxWine/tests/video/card_icd.cpp.
// The SDK loader still receives the exclusive driver list used by Ready.
#include "ReadyDirectVulkanLibraryProbe.h"

extern "C" __attribute__((visibility("default")))
VkResult ready_direct_vulkan_acquire_backend_v1(ReadyDirectVulkanBackendV1 *backend)
{
    if (!backend || backend->version != READY_DIRECT_VULKAN_BACKEND_VERSION ||
        backend->size != sizeof(*backend)) return VK_ERROR_INITIALIZATION_FAILED;
    backend->icd_resolver = vk_icdGetInstanceProcAddr;
    backend->vendor_id = 0x1ae0; // SwiftShader
    backend->device_id = 0xc0de;
    backend->release = [](void *) {};
    return VK_SUCCESS;
}
