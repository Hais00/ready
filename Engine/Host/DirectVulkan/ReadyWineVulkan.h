// SPDX-License-Identifier: GPL-3.0-only
#ifndef READY_WINE_VULKAN_H
#define READY_WINE_VULKAN_H

#include "ReadyDirectVulkanLoader.h"

#ifdef __cplusplus
extern "C" {
#endif

#define READY_WINE_VULKAN_SONAME "libReadyWineVulkan.dylib"
#define READY_WINE_VULKAN_INSTALL_SYMBOL "ready_wine_vulkan_install_v1"
#define READY_WINE_VULKAN_RETIRE_SYMBOL "ready_wine_vulkan_retire_v1"
#define READY_WINE_VULKAN_IDENTITY_SYMBOL "ready_wine_vulkan_identity_v1"
#define READY_WINE_GPU_IDENTITY_ENV "READY_WINE_GPU_IDENTITY"

typedef VkResult (*ReadyWineVulkanInstallV1)(PFN_vkGetInstanceProcAddr loader_resolver,
                                           PFN_vkGetDeviceProcAddr device_resolver,
                                           PFN_vk_icdGetInstanceProcAddr icd_resolver,
                                           const ReadyDirectVulkanSelector *selector);
typedef VkResult (*ReadyWineVulkanRetireV1)(VkBool32 wine_threads_quiesced);

/* Install trusted Darwin entry points and an exact NVIDIA PCI selector
 * before Wine initializes its host Vulkan table. A successful install is
 * process-wide. The caller retains the adapter, Khronos loader, and NVIDIA
 * backend until successful retirement because Wine caches resolver results.
 * The selector and its address are copied on success.
 */
__attribute__((visibility("default")))
VkResult ready_wine_vulkan_install_v1(PFN_vkGetInstanceProcAddr loader_resolver,
                                      PFN_vkGetDeviceProcAddr device_resolver,
                                      PFN_vk_icdGetInstanceProcAddr icd_resolver,
                                      const ReadyDirectVulkanSelector *selector);

/* Passing VK_TRUE attests that Wine's Vulkan threads are quiesced and that
 * no caller will use cached native Vulkan command pointers again. Destroy all
 * child devices before their owning instances. Live instances or in-flight
 * adapter calls return VK_NOT_READY with dispatch and ownership intact.
 * On success cached facade wrappers fail and the owner may release the native
 * libraries. It must keep the facade itself loaded until its cached wrapper
 * pointers are also discarded. Retirement is permanent for this loaded
 * facade. */
__attribute__((visibility("default")))
VkResult ready_wine_vulkan_retire_v1(VkBool32 wine_threads_quiesced);

/* The installed GPU's identity, hexadecimal, NUL-terminated (capacity 8192
 * suffices), for READY_WINE_GPU_IDENTITY. With that variable set and no
 * install, the facade exposes the same physical device for enumeration and
 * queries only (vkCreateDevice fails): Windows processes that do not own the
 * GPU describe the real adapter too. */
__attribute__((visibility("default")))
VkResult ready_wine_vulkan_identity_v1(char *hex, size_t capacity);
typedef VkResult (*ReadyWineVulkanIdentityV1)(char *hex, size_t capacity);

/* The monitor attached to the installed GPU, as the value of READY_WINE_SCREEN
 * ("WxH@Hz;WxH,WxH,..."; capacity 1024 suffices): Wine's Mac driver then describes
 * that monitor to Windows programs instead of the Mac desktop. */
#define READY_WINE_VULKAN_SCREEN_SYMBOL "ready_wine_vulkan_screen_v1"
#define READY_WINE_SCREEN_ENV "READY_WINE_SCREEN"
__attribute__((visibility("default")))
VkResult ready_wine_vulkan_screen_v1(char *text, size_t capacity);
typedef VkResult (*ReadyWineVulkanScreenV1)(char *text, size_t capacity);

#ifdef __cplusplus
}
#endif

#endif
