// SPDX-License-Identifier: GPL-3.0-only
// Test-only Vulkan client. Its commands go to a decoder in the same process
// through the endpoint, which belongs to this exec for its entire lifetime.
#include "../bridge/ReadyLocalVulkan.h"
#include "../vulkan/ReadyVkCommands.h"
#include <vulkan/vulkan_core.h>
#include <vulkan/vulkan_metal.h>
#include <errno.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static _Atomic(const ReadyLocalEndpoint *) endpoint;
static _Atomic pid_t localPid;

static int localRead(uint64_t a, void *target, size_t count)
{
    mach_vm_size_t done = 0;
    if (!a || a > UINT64_MAX - count ||
        mach_vm_read_overwrite(mach_task_self(), a, count, (mach_vm_address_t)target, &done) ||
        done != count) return -EFAULT;
    return 0;
}

static int localWrite(uint64_t a, const void *input, size_t count)
{
    if (!a || count > UINT32_MAX || a > UINT64_MAX - count) return -EFAULT;
    return mach_vm_write(mach_task_self(), a, (vm_offset_t)input, (mach_msg_type_number_t)count) ? -EFAULT : 0;
}

static int64_t localString(uint64_t a, char *out, size_t length)
{
    if (!a || !length || a > UINT64_MAX - length) return -EFAULT;
    size_t i = 0;
    while (i < length) {
        size_t n = vm_page_size - (a + i) % vm_page_size;
        if (n > length - i) n = length - i;
        if (localRead(a + i, out + i, n)) return -EFAULT;
        const char *end = memchr(out + i, 0, n);
        if (end) return end - out;
        i += n;
    }
    return -EFAULT;
}

__attribute__((visibility("default")))
int ready_local_darwin_bind_v1(const ReadyLocalEndpoint *e)
{
    if (!e || e->version != READY_LOCAL_ABI || e->size != sizeof(*e) || !e->context || !e->dispatch) return EINVAL;
    pid_t unused = 0;
    if (!atomic_compare_exchange_strong(&localPid, &unused, getpid())) return EBUSY;
    atomic_store_explicit(&endpoint, e, memory_order_release);
    return 0;
}

static int32_t runLocal(struct ReadyLinuxMessage *call)
{
    const ReadyLocalEndpoint *e = atomic_load_explicit(&endpoint, memory_order_acquire);
    if (!e || atomic_load_explicit(&localPid, memory_order_relaxed) != getpid()) return VK_ERROR_DEVICE_LOST;
    static const struct ReadyLinuxMemory access = {localRead, localWrite, localString};
    return e->dispatch(e->context, call, &access);
}

static int32_t invoke(struct ReadyLinuxMessage *call, enum ReadyVkCommand command)
{
    call->size = sizeof(*call);
    call->operation = READY_LINUX_VULKAN;
    call->value = command;
    call->status = VK_ERROR_DEVICE_LOST;
    return runLocal(call);
}

__attribute__((visibility("default")))
int32_t ready_local_frame_v1(const void *rgba, uint32_t width, uint32_t height, uint32_t stride, uint64_t frame)
{
    struct ReadyLinuxMessage call = {.size = sizeof(call), .operation = READY_LOCAL_FRAME, .args = {
        (uintptr_t)rgba, width, height, stride, frame}};
    return runLocal(&call);
}

// Keep the real native layer on the Ready side. Wine's mac driver asks for
// a Metal surface. The shared decoder uses virtual, sampleable swapchains.
// Wine 12.0-rc1 macdrv_VulkanInit probes this *export* with dlsym
// before mapping VK_EXT_metal_surface to VK_KHR_win32_surface.
__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL vkCreateMetalSurfaceEXT(VkInstance instance, const VkMetalSurfaceCreateInfoEXT *info,
                                                      const VkAllocationCallbacks *allocator, VkSurfaceKHR *surface)
{
    if (!info || info->sType != VK_STRUCTURE_TYPE_METAL_SURFACE_CREATE_INFO_EXT || info->flags || info->pNext)
        return VK_ERROR_INITIALIZATION_FAILED;
    const VkHeadlessSurfaceCreateInfoEXT headless = {.sType = VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT};
    return vkCreateHeadlessSurfaceEXT(instance, &headless, allocator, surface);
}

static VkResult instanceExtensions(const char *layer, uint32_t *count, VkExtensionProperties *out)
{
    VkResult result = vkEnumerateInstanceExtensionProperties(layer, count, out);
    if (out && (result == VK_SUCCESS || result == VK_INCOMPLETE))
        for (uint32_t i = 0; i < *count; i++)
            if (!strcmp(out[i].extensionName, VK_EXT_HEADLESS_SURFACE_EXTENSION_NAME))
                strlcpy(out[i].extensionName, "VK_EXT_metal_surface", sizeof(out[i].extensionName));
    return result;
}

static VkResult instanceCreate(const VkInstanceCreateInfo *input, const VkAllocationCallbacks *alloc, VkInstance *out)
{
    if (!input || input->enabledExtensionCount > 128) return VK_ERROR_INITIALIZATION_FAILED;
    VkInstanceCreateInfo info = *input;
    const char *names[128];
    for (unsigned i = 0; i < info.enabledExtensionCount; ++i) {
        const char *name = info.ppEnabledExtensionNames[i];
        names[i] = !strcmp(name, "VK_EXT_metal_surface") || !strcmp(name, "VK_MVK_macos_surface")
            ? VK_EXT_HEADLESS_SURFACE_EXTENSION_NAME : name;
    }
    info.ppEnabledExtensionNames = names;
    VkResult result = vkCreateInstance(&info, alloc, out);
    if (result != VK_SUCCESS) fprintf(stderr, "READY_LOCAL_VULKAN instance status=%d\n", result);
    return result;
}

// Map staging memory in the Wine process. Even for a coherent allocation the native
// mapping stays private. Synchronization copies bytes through the client.
VKAPI_ATTR VkResult VKAPI_CALL vkMapMemory(VkDevice device, VkDeviceMemory memory,
        VkDeviceSize offset, VkDeviceSize size, VkMemoryMapFlags flags, void **mapped)
{
    if (!mapped) return VK_ERROR_MEMORY_MAP_FAILED;
    struct ReadyLinuxMessage call = {.args = {(uintptr_t)device, (uintptr_t)memory, offset, size, flags}};
    if (invoke(&call, RVK_AllocationSize) != VK_SUCCESS) return VK_ERROR_MEMORY_MAP_FAILED;
    size = call.args[3];
    if (!size) return VK_ERROR_MEMORY_MAP_FAILED;
    void *view = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (view == MAP_FAILED) return VK_ERROR_MEMORY_MAP_FAILED;
    call.args[5] = (uintptr_t)view;
    int32_t result = invoke(&call, RVK_MapMemory);
    if (result != VK_SUCCESS || call.args[5] != (uintptr_t)view) munmap(view, size);
    if (result == VK_SUCCESS) *mapped = (void *)(uintptr_t)call.args[5];
    return (VkResult)result;
}

VKAPI_ATTR void VKAPI_CALL vkUnmapMemory(VkDevice device, VkDeviceMemory memory)
{
    struct ReadyLinuxMessage call = {.args = {(uintptr_t)device, (uintptr_t)memory}};
    if (invoke(&call, RVK_UnmapMemory) == VK_SUCCESS && call.args[2] && call.args[3])
        munmap((void *)(uintptr_t)call.args[2], call.args[3]);
}

// vkFreeMemory implicitly unmaps a still-mapped allocation. The driver
// mapping and client shadow are owned by opposite sides of the bridge.
VKAPI_ATTR void VKAPI_CALL vkFreeMemory(VkDevice device, VkDeviceMemory memory, const VkAllocationCallbacks *allocator)
{
    struct ReadyLinuxMessage call = {.args = {(uintptr_t)device, (uintptr_t)memory, (uintptr_t)allocator}};
    if (invoke(&call, RVK_FreeMemory) == VK_SUCCESS && call.args[3] && call.args[4])
        munmap((void *)(uintptr_t)call.args[3], call.args[4]);
}

static uint64_t float_bits(float value)
{
    uint32_t bits;
    memcpy(&bits, &value, sizeof(bits));
    return bits;
}
#include "ReadyVkGuest.inc"

__attribute__((visibility("default")))
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(VkDevice device, const char *name)
{
    return device && name ? lookup(name, 2, 2) : NULL;
}
__attribute__((visibility("default")))
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance instance, const char *name)
{
    if (!name) return NULL;
    if (!strcmp(name, "vkGetInstanceProcAddr")) return (PFN_vkVoidFunction)vkGetInstanceProcAddr;
    if (!strcmp(name, "vkEnumerateInstanceExtensionProperties")) return (PFN_vkVoidFunction)instanceExtensions;
    if (!strcmp(name, "vkCreateInstance")) return (PFN_vkVoidFunction)instanceCreate;
    if (instance && !strcmp(name, "vkGetDeviceProcAddr")) return (PFN_vkVoidFunction)vkGetDeviceProcAddr;
    if (instance && !strcmp(name, "vkCreateMetalSurfaceEXT"))
        return (PFN_vkVoidFunction)vkCreateMetalSurfaceEXT;
    return lookup(name, instance ? 2 : 0, 0);
}
