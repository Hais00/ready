// SPDX-License-Identifier: GPL-3.0-only
// Only the owner-admitted helper receives the two absolute library paths.
// Web content supplies WGSL and bounded inputs, never a driver or native handles.
#include "ReadyDirectVulkanLibraryProbe.h"
#include <csignal>
#include <cstdio>
#include <dlfcn.h>
#include <unistd.h>
#include <vector>

extern "C" int ready_wgpu_run(PFN_vkGetInstanceProcAddr, PFN_vk_icdGetInstanceProcAddr, uint32_t, uint32_t, int);

int main(int argc, char **argv)
{
    if (argc != 3) return 2;
    std::signal(SIGPIPE, SIG_IGN);
    const int replies = dup(STDOUT_FILENO);
    if (replies < 0 || dup2(STDERR_FILENO, STDOUT_FILENO) < 0) return 1;
    auto loader = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL | RTLD_FIRST);
    auto client = dlopen(argv[2], RTLD_NOW | RTLD_LOCAL | RTLD_FIRST);
    if (!loader || !client) return 1;
    auto resolver = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(loader, "vkGetInstanceProcAddr"));
    auto open = reinterpret_cast<ReadyDirectVulkanAcquireBackendV1>(dlsym(client, READY_DIRECT_VULKAN_ACQUIRE_SYMBOL));
    ReadyDirectVulkanBackendV1 card{};
    card.version = READY_DIRECT_VULKAN_BACKEND_VERSION;
    card.size = sizeof(card);
    if (!resolver || !open || open(&card) != VK_SUCCESS || !card.icd_resolver || !card.release
        || card.version != READY_DIRECT_VULKAN_BACKEND_VERSION || card.size != sizeof(card)) return 1;
    int status = ready_wgpu_run(resolver, card.icd_resolver, card.vendor_id, card.device_id, replies);
    card.release(card.context);
    return status;
}
