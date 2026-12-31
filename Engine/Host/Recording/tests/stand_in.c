// SPDX-License-Identifier: GPL-3.0-only
// For test_recording.py: the recorder's Vulkan loader and driver library over the driver
// READY_TEST_ICD. On Linux that is the real RADV, which believes in a card of Mesa's
// amdgpu_noop_drm_shim: it finishes every command and writes nothing, so the feedback of an
// encoding is answered here (READY_TEST_NOOP=1). Beside it the real libva and radeonsi VA
// driver, in the same way (radv_card.c answers for theirs).
#define VK_NO_PROTOTYPES
#include "ReadyDirectVulkanHandoff.h"
#include "ReadyScanoutPort.h"
#include <dlfcn.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static PFN_vkGetInstanceProcAddr driver(void)
{
    static PFN_vkGetInstanceProcAddr get;
    if (!get) {
        void *image = dlopen(getenv("READY_TEST_ICD"), RTLD_NOW | RTLD_LOCAL);
        if (!image) { fprintf(stderr, "%s\n", dlerror()); exit(2); }
        get = (PFN_vkGetInstanceProcAddr)dlsym(image, "vk_icdGetInstanceProcAddr");
    }
    return get;
}

static VkResult create_instance(const VkInstanceCreateInfo *info, const VkAllocationCallbacks *a, VkInstance *out)
{
    VkInstanceCreateInfo plain = *info; // the loader's own extension
    plain.pNext = NULL;
    plain.enabledExtensionCount = 0;
    return ((PFN_vkCreateInstance)driver()(NULL, "vkCreateInstance"))(&plain, a, out);
}
static VkResult results(VkDevice d, VkQueryPool p, uint32_t first, uint32_t count, size_t size, void *data, VkDeviceSize stride, VkQueryResultFlags f)
{
    (void)d; (void)p; (void)first; (void)count; (void)stride;
    const uint32_t told[] = {0, 64, VK_QUERY_RESULT_STATUS_COMPLETE_KHR};
    if (size != sizeof(told) || f != VK_QUERY_RESULT_WITH_STATUS_BIT_KHR) return VK_ERROR_UNKNOWN;
    memcpy(data, told, sizeof(told));
    return VK_SUCCESS;
}
static PFN_vkGetDeviceProcAddr device_proc;
static PFN_vkVoidFunction get_device_proc(VkDevice d, const char *name)
{
    return !getenv("READY_TEST_NOOP") || strcmp(name, "vkGetQueryPoolResults") ? device_proc(d, name) : (PFN_vkVoidFunction)results;
}
__attribute__((visibility("default"))) PFN_vkVoidFunction vkGetInstanceProcAddr(VkInstance instance, const char *name)
{
    if (!strcmp(name, "vkCreateInstance")) return (PFN_vkVoidFunction)create_instance;
    const PFN_vkVoidFunction found = driver()(instance, name);
    if (strcmp(name, "vkGetDeviceProcAddr")) return found;
    device_proc = (PFN_vkGetDeviceProcAddr)found;
    return (PFN_vkVoidFunction)get_device_proc;
}

__attribute__((visibility("default"))) int ready_scanout_port_v1(ReadyScanoutPort *port) { port->extension_count = 0; return 0; }
__attribute__((visibility("default"))) VkResult ready_direct_vulkan_acquire_backend_v1(ReadyDirectVulkanBackendV1 *out)
{
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3};
    VkInstanceCreateInfo info = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
    VkInstance instance;
    VkResult result = create_instance(&info, NULL, &instance);
    if (result) return result;
    VkPhysicalDevice card;
    uint32_t count = 1;
    result = ((PFN_vkEnumeratePhysicalDevices)driver()(instance, "vkEnumeratePhysicalDevices"))(instance, &count, &card);
    if (!count) return VK_ERROR_INITIALIZATION_FAILED;
    VkPhysicalDeviceProperties of;
    ((PFN_vkGetPhysicalDeviceProperties)driver()(instance, "vkGetPhysicalDeviceProperties"))(card, &of);
    out->vendor_id = of.vendorID;
    out->device_id = of.deviceID;
    out->icd_resolver = vkGetInstanceProcAddr;
    ((PFN_vkDestroyInstance)driver()(instance, "vkDestroyInstance"))(instance, NULL);
    return result == VK_INCOMPLETE ? VK_SUCCESS : result;
}

static void *va(const char *name)
{
    static void *libraries[2];
    if (!libraries[0]) {
        const char *const directory = getenv("LIBVA_DRIVERS_PATH");
        char path[256];
        for (int i = 0; i < 2 && directory; ++i) {
            snprintf(path, sizeof(path), "%s/%s", directory, i ? "libva-drm.so.2" : "libva.so.2");
            libraries[i] = dlopen(path, RTLD_NOW | RTLD_GLOBAL);
            if (!libraries[i]) { fprintf(stderr, "%s\n", dlerror()); return NULL; }
        }
        if (!libraries[0]) return NULL;
    }
    void *found = dlsym(libraries[0], name);
    return found ? found : dlsym(libraries[1], name);
}
__attribute__((visibility("default"))) int ready_linux_va_open_v1(void) { return va("vaInitialize") ? 0 : -1; }
__attribute__((visibility("default"))) void *ready_linux_va_symbol_v1(const char *name) { return va(name); }
__attribute__((visibility("default"))) void *ready_linux_va_display_v1(int *file)
{
    *file = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
    return *file < 0 ? NULL : ((void *(*)(int))va("vaGetDisplayDRM"))(*file);
}
__attribute__((visibility("default"))) int ready_linux_va_display_close_v1(int file) { return close(file); }
