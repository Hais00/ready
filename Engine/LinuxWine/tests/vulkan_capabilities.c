/* SPDX-License-Identifier: GPL-3.0-only */
#include <vulkan/vulkan_core.h>
#include "ReadyWindowsHost.h"
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int has(VkExtensionProperties *extensions, uint32_t n, const char *name)
{
    for (uint32_t i = 0; i < n; ++i)
        if (!strcmp(extensions[i].extensionName, name)) return 1;
    return 0;
}

#define PROC(fn)                                                                                             \
    PFN_##fn fn = (PFN_##fn)get(instance, #fn);                                                              \
    if (!fn) return 4
#define VK(call)                                                                                             \
    do {                                                                                                     \
        VkResult result = (call);                                                                            \
        if (result != VK_SUCCESS) {                                                                          \
            fprintf(stderr, "Vulkan check failed line=%d result=%d\n", __LINE__, result);                    \
            return 5;                                                                                        \
        }                                                                                                    \
    } while (0)
#define LINK(node)                                                                                           \
    do {                                                                                                     \
        node.pNext = features.pNext;                                                                         \
        features.pNext = &node;                                                                              \
    } while (0)

int main(int argc, const char *argv[])
{
    if (argc != 2 || ready_prepare_windows_host(argv[0], argv) || getpagesize() != 4096) return 1;
    void *lib = dlopen(argv[1], RTLD_LOCAL | RTLD_NOW | RTLD_FIRST);
    if (!lib) {
        fprintf(stderr, "library: %s\n", dlerror());
        return 2;
    }
    PFN_vkGetInstanceProcAddr get = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    if (!get) return 3;
    VkInstance instance = VK_NULL_HANDLE;
    PROC(vkEnumerateInstanceExtensionProperties);
    PROC(vkEnumerateInstanceVersion);
    PROC(vkCreateInstance);
    uint32_t maxAPI, count = 0;
    VK(vkEnumerateInstanceVersion(&maxAPI));
    VK(vkEnumerateInstanceExtensionProperties(NULL, &count, NULL));
    VkExtensionProperties ext[1024];
    if (count > 1024) return 6;
    VK(vkEnumerateInstanceExtensionProperties(NULL, &count, ext));
    const char *portability = VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME;
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
                             .pApplicationName = "Ready Vulkan survey",
                             .apiVersion = maxAPI};
    VkInstanceCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
    if (has(ext, count, portability)) {
        ci.ppEnabledExtensionNames = &portability;
        ci.enabledExtensionCount = 1;
        ci.flags = VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
    }
    VK(vkCreateInstance(&ci, NULL, &instance));
    PROC(vkDestroyInstance);
    PROC(vkEnumeratePhysicalDevices);
    PROC(vkEnumerateDeviceExtensionProperties);
    PROC(vkGetPhysicalDeviceProperties);
    PROC(vkGetPhysicalDeviceFeatures2);
    VkPhysicalDevice devices[16];
    uint32_t n = 16;
    VK(vkEnumeratePhysicalDevices(instance, &n, devices));
    for (uint32_t i = 0; i < n; ++i) {
        VkPhysicalDevice p = devices[i];
        VkPhysicalDeviceProperties props;
        vkGetPhysicalDeviceProperties(p, &props);
        count = 1024;
        VK(vkEnumerateDeviceExtensionProperties(p, NULL, &count, ext));
        int robustness = has(ext, count, VK_EXT_ROBUSTNESS_2_EXTENSION_NAME) ||
                         has(ext, count, VK_KHR_ROBUSTNESS_2_EXTENSION_NAME);
        int m5 = has(ext, count, VK_KHR_MAINTENANCE_5_EXTENSION_NAME),
            m6 = has(ext, count, VK_KHR_MAINTENANCE_6_EXTENSION_NAME);
        VkPhysicalDeviceFeatures2 features = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        VkPhysicalDeviceVulkan11Features v11 = {.sType =
                                                    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
        VkPhysicalDeviceVulkan12Features v12 = {.sType =
                                                    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
        VkPhysicalDeviceVulkan13Features v13 = {.sType =
                                                    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
        VkPhysicalDeviceRobustness2FeaturesEXT r2 = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT};
        VkPhysicalDeviceMaintenance5FeaturesKHR f5 = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES_KHR};
        VkPhysicalDeviceMaintenance6FeaturesKHR f6 = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_6_FEATURES_KHR};
        if (props.apiVersion >= VK_API_VERSION_1_2) {
            LINK(v11);
            LINK(v12);
        }
        if (props.apiVersion >= VK_API_VERSION_1_3) LINK(v13);
        if (robustness) LINK(r2);
        if (m5 || props.apiVersion >= VK_API_VERSION_1_4) LINK(f5);
        if (m6 || props.apiVersion >= VK_API_VERSION_1_4) LINK(f6);
        vkGetPhysicalDeviceFeatures2(p, &features);
        printf("READY_VK_CAPS page=%d name=%.120s vendor=%04x device=%04x api=%u.%u.%u\n", getpagesize(),
               props.deviceName, props.vendorID, props.deviceID, VK_API_VERSION_MAJOR(props.apiVersion),
               VK_API_VERSION_MINOR(props.apiVersion), VK_API_VERSION_PATCH(props.apiVersion));
        printf(
            "READY_VK_CAPS robustness2=%d robustBufferAccess2=%u robustImageAccess2=%u nullDescriptor=%u\n",
            robustness, r2.robustBufferAccess2, r2.robustImageAccess2, r2.nullDescriptor);
        printf("READY_VK_CAPS maintenance5=%u maintenance6=%u pushDescriptor=%d shaderDrawParameters=%u "
               "samplerMirrorClampToEdge=%u\n",
               f5.maintenance5, f6.maintenance6, has(ext, count, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME),
               v11.shaderDrawParameters, v12.samplerMirrorClampToEdge);
        printf("READY_VK_CAPS dynamicRendering=%u synchronization2=%u bufferDeviceAddress=%u "
               "timelineSemaphore=%u\n",
               v13.dynamicRendering, v13.synchronization2, v12.bufferDeviceAddress, v12.timelineSemaphore);
    }
    vkDestroyInstance(instance, NULL);
    return n ? 0 : 7;
}
