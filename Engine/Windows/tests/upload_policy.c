/* SPDX-License-Identifier: GPL-3.0-only */
/* Compile against the patched vkd3d-proton tree. No adapter or Vulkan loader is needed. */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan_core.h>

#define STATIC_ASSERT(expr) _Static_assert(expr, #expr)
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define vkd3d_popcount(x) __builtin_popcount(x)
#include "config_flags.h"
#include "ready_upload.h"

union vkd3d_config_flags vkd3d_config_flags;
static unsigned checks;

#define CHECK(expr) do { \
    ++checks; \
    if (!(expr)) { fprintf(stderr, "UPLOAD policy failed at %d: %s\n", __LINE__, #expr); exit(1); } \
} while (0)

static void check_driver(VkDriverId driver)
{
    const VkPhysicalDeviceType discrete = VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU;
    const bool nvidia = driver == VK_DRIVER_ID_NVIDIA_PROPRIETARY;
    const enum vkd3d_upload_mode legacy = nvidia ? VKD3D_UPLOAD_DIRECT : VKD3D_UPLOAD_STAGED;

    vkd3d_config_flags = (union vkd3d_config_flags){0};
    CHECK(vkd3d_select_upload_mode(driver, discrete) == VKD3D_UPLOAD_CACHED);
    CHECK(vkd3d_use_upload_ranges(vkd3d_select_upload_mode(driver, discrete)));
    CHECK(!vkd3d_use_upload_ranges(VKD3D_UPLOAD_DIRECT));
    CHECK(!vkd3d_use_upload_ranges(VKD3D_UPLOAD_STAGED));
    CHECK(vkd3d_select_upload_mode(driver, VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) == legacy);
    CHECK(vkd3d_select_upload_mode(driver, VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU) == legacy);
    vkd3d_config_flags = VKD3D_CONFIG_FLAG(NO_UPLOAD_RANGES);
    CHECK(vkd3d_select_upload_mode(driver, discrete) == VKD3D_UPLOAD_CACHED);
    CHECK(!vkd3d_use_upload_ranges(vkd3d_select_upload_mode(driver, discrete)));

    vkd3d_config_flags = VKD3D_CONFIG_FLAG(NV_UPLOAD_STAGING);
    CHECK(vkd3d_select_upload_mode(driver, discrete) ==
            (nvidia ? VKD3D_UPLOAD_STAGED : VKD3D_UPLOAD_CACHED));
    vkd3d_config_flag_global_add(VKD3D_CONFIG_FLAG(NV_UPLOAD_STAGING_CACHED));
    CHECK(vkd3d_select_upload_mode(driver, discrete) == VKD3D_UPLOAD_CACHED);
    vkd3d_config_flag_global_add(VKD3D_CONFIG_FLAG(UPLOAD_STAGING));
    CHECK(vkd3d_select_upload_mode(driver, discrete) == VKD3D_UPLOAD_STAGED);
    vkd3d_config_flag_global_add(VKD3D_CONFIG_FLAG(NO_UPLOAD_STAGING));
    CHECK(vkd3d_select_upload_mode(driver, discrete) == VKD3D_UPLOAD_DIRECT);
    CHECK(vkd3d_select_upload_mode(driver, VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) == VKD3D_UPLOAD_DIRECT);
}

static void check_heaps(void)
{
    const VkMemoryPropertyFlags local = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    const VkMemoryPropertyFlags cpu = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    VkPhysicalDeviceMemoryProperties props = {
        .memoryHeapCount = 2,
        .memoryHeaps = {{8ull << 30, VK_MEMORY_HEAP_DEVICE_LOCAL_BIT}, {2ull << 30, 0}},
        .memoryTypeCount = 4,
        .memoryTypes = {{local, 0}, {cpu, 1}, {local | cpu, 0}, {local | VK_MEMORY_PROPERTY_PROTECTED_BIT, 0}},
    };

    CHECK(vkd3d_upload_memory_types(&props, 0) == 0);
    CHECK(vkd3d_upload_memory_types(&props, 1) == 0); /* no compatible host memory */
    CHECK(vkd3d_upload_memory_types(&props, 2) == 0); /* no private VRAM */
    CHECK(vkd3d_upload_memory_types(&props, 3) == 1); /* inclusive 2 GiB limit */
    CHECK(vkd3d_upload_memory_types(&props, 7) == 0); /* host-visible BAR */
    CHECK(vkd3d_upload_memory_types(&props, 11) == 1); /* skip protected types */
    ++props.memoryHeaps[1].size;
    CHECK(vkd3d_upload_memory_types(&props, 3) == 0);
    props.memoryHeaps[1].size = 1530ull << 20;
    props.memoryTypeCount = 32;
    props.memoryTypes[31] = props.memoryTypes[0];
    CHECK(vkd3d_upload_memory_types(&props, 0x80000003u) == 0x80000001u);
    props.memoryHeaps[1].flags = VK_MEMORY_HEAP_DEVICE_LOCAL_BIT;
    CHECK(vkd3d_upload_memory_types(&props, 0x80000003u) == 0);
}

int main(void)
{
    check_driver(VK_DRIVER_ID_MESA_RADV);
    check_driver(VK_DRIVER_ID_NVIDIA_PROPRIETARY);
    vkd3d_config_flags = VKD3D_CONFIG_FLAG(UPLOAD_STAGING);
    CHECK(vkd3d_select_upload_mode(VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA,
            VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) == VKD3D_UPLOAD_DIRECT);
    check_heaps();
    printf("UPLOAD policy passed, %u checks\n", checks);
    return 0;
}
