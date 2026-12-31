// SPDX-License-Identifier: GPL-3.0-only
#include "ReadyLinuxGuest.h"
#include "ReadyLinuxTransfer.hpp"
#include <atomic>
#include <cstdio>
#include <dlfcn.h>
#include <unistd.h>
#include <vector>

static pid_t owner;
static std::atomic_uint callbacks;
static uint32_t before;
static ReadyLinuxTransfer gpu{};

static int32_t query(uint32_t *version) {
    if (getpid() != owner || callbacks.fetch_add(1) != 0) return VK_ERROR_INITIALIZATION_FAILED;
    return gpu.roundTrip(before, *version);
}

int main(int argc, char **argv) {
    if (argc < 4) return 64;
    owner = getpid();
    void *vk = dlopen(argv[1], RTLD_LOCAL | RTLD_NOW);
    if (!vk) { puts(dlerror()); return 2; }
    const auto get = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(vk, "vkGetInstanceProcAddr"));
    if (!get) return 3;
    VkInstance instance = VK_NULL_HANDLE;
#define PROC(name) const auto name = reinterpret_cast<PFN_##name>(get(instance, #name)); if (!name) return 4
    PROC(vkEnumerateInstanceVersion);
    PROC(vkCreateInstance);
    if (vkEnumerateInstanceVersion(&before) || !before) return 5;
    VkInstanceCreateInfo info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    if (vkCreateInstance(&info, nullptr, &instance)) return 6;
    PROC(vkEnumeratePhysicalDevices);
    PROC(vkGetPhysicalDeviceQueueFamilyProperties);
    PROC(vkGetPhysicalDeviceMemoryProperties);
    PROC(vkGetPhysicalDeviceProperties);
    PROC(vkCreateDevice);
    PROC(vkGetDeviceProcAddr);
    PROC(vkGetDeviceQueue);
    PROC(vkDestroyDevice);
    PROC(vkDestroyInstance);
#undef PROC
    uint32_t count = 0;
    if (vkEnumeratePhysicalDevices(instance, &count, nullptr) || !count) return 7;
    std::vector<VkPhysicalDevice> devices(count);
    if (vkEnumeratePhysicalDevices(instance, &count, devices.data())) return 8;
    VkPhysicalDevice physical = devices[0];
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, nullptr);
    std::vector<VkQueueFamilyProperties> families(count);
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, families.data());
    while (gpu.family < count && !(families[gpu.family].queueFlags & VK_QUEUE_GRAPHICS_BIT)) ++gpu.family;
    if (gpu.family == count) return 9;
    float priority = 1;
    VkDeviceQueueCreateInfo queue{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    queue.queueFamilyIndex = gpu.family;
    queue.queueCount = 1;
    queue.pQueuePriorities = &priority;
    VkDeviceCreateInfo deviceInfo{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    deviceInfo.queueCreateInfoCount = 1;
    deviceInfo.pQueueCreateInfos = &queue;
    if (vkCreateDevice(physical, &deviceInfo, nullptr, &gpu.device)) return 10;
    gpu.resolve = vkGetDeviceProcAddr;
    vkGetDeviceQueue(gpu.device, gpu.family, 0, &gpu.queue);
    vkGetPhysicalDeviceMemoryProperties(physical, &gpu.memory);
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(physical, &props);
    printf("READY_LINUX_DEVICE=%s\n", props.deviceName);
    fflush(stdout);

    void *module = dlopen(argv[2], RTLD_LOCAL | RTLD_NOW);
    if (!module) { puts(dlerror()); return 11; }
    auto run = reinterpret_cast<ReadyLinuxRun>(dlsym(module, "ready_linux_guest_v1"));
    if (!run) return 12;
    int result = run(argc - 2, argv + 2, query);
    uint32_t after = 0, readback = 0;
    if (getpid() != owner || result != 37 || callbacks.load() != 1 || vkEnumerateInstanceVersion(&after) ||
        before != after || run(argc - 2, argv + 2, query) != 69 ||
        gpu.roundTrip(~before, readback) != VK_SUCCESS || readback != ~before) return 13;
    vkDestroyDevice(gpu.device, nullptr);
    vkDestroyInstance(instance, nullptr);
    printf("READY_LINUX_RETURN pid=%d page=%d exit=%d callbacks=%u version=%u gpu=verified\n",
           owner, getpagesize(), result, callbacks.load(), after);
    return 0;
}
