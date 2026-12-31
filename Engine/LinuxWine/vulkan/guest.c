// SPDX-License-Identifier: GPL-3.0-only
// Private Linux Vulkan entry points for Ready's guests.
#include "ReadyLinuxResident.h"
#include "ReadyVkCommands.h"
#include <vulkan/vulkan_core.h>
#include <string.h>
#include <sys/mman.h>

extern void ready_vk_enter(struct ReadyLinuxMessage *);
#ifndef READY_VULKAN_NATIVE // The CPU test calls the decoder directly.
#include "ReadyResidentThunk.h"
asm(".text\n.globl ready_vk_enter\n.hidden ready_vk_enter\nready_vk_enter:\n.byte 0x0f,0x3f\n.byte " READY_RESIDENT_ASM "\n");
#endif

_Static_assert(sizeof(void *) == 8 && sizeof(struct ReadyLinuxMessage) == 288, "Linux 64-bit wire layout");

static int32_t invoke(struct ReadyLinuxMessage *call, uint32_t command)
{
    call->size = sizeof(*call);
    call->operation = READY_LINUX_VULKAN;
    call->value = command;
    call->status = VK_ERROR_DEVICE_LOST;
    ready_vk_enter(call);
    return call->status;
}

VKAPI_ATTR VkResult VKAPI_CALL vkAllocateMemory(VkDevice device, const VkMemoryAllocateInfo *info,
        const VkAllocationCallbacks *allocator, VkDeviceMemory *memory)
{
    struct ReadyLinuxMessage call = {.args = {(uintptr_t)device, (uintptr_t)info, (uintptr_t)allocator, (uintptr_t)memory}};
    return (VkResult)invoke(&call, RVK_AllocateMemory);
}

// A placed map uses Wine's own committed Linux pages as the shadow.
// The decoder still validates the guest range and maps the ICD at its own
// address. A failed map cannot free the caller's reservation.
static VkResult mapMemory(VkDevice device, VkDeviceMemory memory, VkDeviceSize offset,
        VkDeviceSize size, VkMemoryMapFlags flags, void *placed, void **mapped)
{
    if (!mapped) return VK_ERROR_MEMORY_MAP_FAILED;
    struct ReadyLinuxMessage call = {.args = {(uintptr_t)device, (uintptr_t)memory, offset,
                                              placed ? VK_WHOLE_SIZE : size, flags}};
    if (invoke(&call, RVK_AllocationSize) != VK_SUCCESS || !call.args[3]) return VK_ERROR_MEMORY_MAP_FAILED;
    void *view = placed;
    if (placed) {
        if ((size != VK_WHOLE_SIZE && size != call.args[3]) || (uintptr_t)placed > UINTPTR_MAX - call.args[3] ||
            mprotect(placed, call.args[3], PROT_READ | PROT_WRITE)) return VK_ERROR_MEMORY_MAP_FAILED;
    } else {
        view = mmap(NULL, call.args[3], PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (view == MAP_FAILED) return VK_ERROR_MEMORY_MAP_FAILED;
    }
    call.args[5] = (uintptr_t)view;
    const VkResult result = (VkResult)invoke(&call, RVK_MapMemory);
    if (result == VK_SUCCESS) *mapped = view;
    else if (!placed) munmap(view, call.args[3]);
    return result;
}

static VkResult unmapMemory(VkDevice device, VkDeviceMemory memory, VkMemoryUnmapFlags flags)
{
    struct ReadyLinuxMessage call = {.args = {(uintptr_t)device, (uintptr_t)memory}};
    const VkResult result = (VkResult)invoke(&call, RVK_UnmapMemory);
    if (result != VK_SUCCESS || !call.args[2] || !call.args[3]) return result;
    void *view = (void *)(uintptr_t)call.args[2];
    if (flags & VK_MEMORY_UNMAP_RESERVE_BIT_EXT)
        return mprotect(view, call.args[3], PROT_NONE) ? VK_ERROR_MEMORY_MAP_FAILED : VK_SUCCESS;
    munmap(view, call.args[3]);
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL vkMapMemory(VkDevice device, VkDeviceMemory memory,
        VkDeviceSize offset, VkDeviceSize size, VkMemoryMapFlags flags, void **mapped)
{
    return mapMemory(device, memory, offset, size, flags, NULL, mapped);
}

VKAPI_ATTR void VKAPI_CALL vkUnmapMemory(VkDevice device, VkDeviceMemory memory)
{
    (void)unmapMemory(device, memory, 0);
}

VKAPI_ATTR VkResult VKAPI_CALL vkMapMemory2KHR(VkDevice device, const VkMemoryMapInfoKHR *info, void **mapped)
{
    if (!info || info->sType != VK_STRUCTURE_TYPE_MEMORY_MAP_INFO_KHR) return VK_ERROR_MEMORY_MAP_FAILED;
    if (!info->flags && !info->pNext) return vkMapMemory(device, info->memory, info->offset, info->size, 0, mapped);
    const VkMemoryMapPlacedInfoEXT *place = info->pNext;
    if (info->flags != VK_MEMORY_MAP_PLACED_BIT_EXT || info->offset || !place ||
        place->sType != VK_STRUCTURE_TYPE_MEMORY_MAP_PLACED_INFO_EXT || place->pNext ||
        !place->pPlacedAddress || ((uintptr_t)place->pPlacedAddress & 4095)) return VK_ERROR_MEMORY_MAP_FAILED;
    return mapMemory(device, info->memory, 0, info->size, 0, place->pPlacedAddress, mapped);
}

VKAPI_ATTR VkResult VKAPI_CALL vkUnmapMemory2KHR(VkDevice device, const VkMemoryUnmapInfoKHR *info)
{
    if (!info || info->sType != VK_STRUCTURE_TYPE_MEMORY_UNMAP_INFO_KHR || info->pNext ||
        (info->flags & ~VK_MEMORY_UNMAP_RESERVE_BIT_EXT)) return VK_ERROR_MEMORY_MAP_FAILED;
    return unmapMemory(device, info->memory, info->flags);
}

static PFN_vkVoidFunction memoryProc(const char *name)
{
    if (!strcmp(name, "vkMapMemory2KHR") || !strcmp(name, "vkMapMemory2")) return (PFN_vkVoidFunction)vkMapMemory2KHR;
    if (!strcmp(name, "vkUnmapMemory2KHR") || !strcmp(name, "vkUnmapMemory2")) return (PFN_vkVoidFunction)vkUnmapMemory2KHR;
    return NULL;
}

// vkFreeMemory implicitly unmaps a still-mapped allocation. The driver
// mapping and Linux shadow are owned by opposite sides of the bridge.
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

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance instance, const char *name)
{
    if (!name) return NULL;
    if (!strcmp(name, "vkGetInstanceProcAddr")) return (PFN_vkVoidFunction)vkGetInstanceProcAddr;
    if (instance && !strcmp(name, "vkGetDeviceProcAddr")) return (PFN_vkVoidFunction)vkGetDeviceProcAddr;
    PFN_vkVoidFunction fn = instance ? memoryProc(name) : NULL;
    if (fn) return fn;
    return lookup(name, instance ? 2 : 0, 0);
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(VkDevice device, const char *name)
{
    if (!device || !name) return NULL;
    if (!strcmp(name, "vkGetDeviceProcAddr")) return (PFN_vkVoidFunction)vkGetDeviceProcAddr;
    PFN_vkVoidFunction fn = memoryProc(name);
    if (fn) return fn;
    return lookup(name, 2, 2);
}
