// SPDX-License-Identifier: GPL-3.0-only
// PyroWave transport for ReadyVulkanPresent: the GPU encodes the swapchain
// image (wavelet codec, compute shaders), the CPU moves one compressed packet,
// and Metal decodes it for the window. Same codec and settings as the VM
// profile's frame return.
#ifndef READY_VULKAN_PRESENT_PYROWAVE_H
#define READY_VULKAN_PRESENT_PYROWAVE_H

#include <vulkan/vulkan.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Device features PyroWave needs; filled by prepare, kept with the device. */
typedef struct ReadyPyroWaveFeatures ReadyPyroWaveFeatures;

/* Enable the features in *info (temporarily rewriting the caller's chain).
 * Returns NULL when the device or the library cannot encode; *info unchanged. */
ReadyPyroWaveFeatures *ready_pyrowave_prepare_device(VkDeviceCreateInfo *info, VkPhysicalDevice physical,
                                                     PFN_vkGetInstanceProcAddr gipa, VkInstance instance);
/* Undo the temporary rewrite after vkCreateDevice. */
void ready_pyrowave_restore_device(ReadyPyroWaveFeatures *features, VkDeviceCreateInfo *info);
void ready_pyrowave_release_features(ReadyPyroWaveFeatures *features);

typedef struct {
    PFN_vkGetInstanceProcAddr gipa;   /* reaches the native driver, not the present layer */
    VkInstance instance;
    VkPhysicalDevice physical;
    VkDevice device;
    const ReadyPyroWaveFeatures *features;
    const VkDeviceQueueCreateInfo *queues;
    uint32_t queue_count;
    const char *const *device_extensions;
    uint32_t device_extension_count;
    /* The queues the codec may use, all of them the caller's own: the encode
     * queue (where the caller submits the command buffer the codec records
     * into) and a graphics-capable queue for the codec's own housekeeping
     * (the same queue unless the encode runs on a separate one). The codec
     * never sees the device's other queues. lock/unlock must serialize
     * access to both. */
    VkQueue queue;
    uint32_t queue_family;
    uint32_t queue_index;
    VkQueueFlags queue_type;          /* VK_QUEUE_GRAPHICS_BIT or VK_QUEUE_COMPUTE_BIT (async compute) */
    VkQueue graphics_queue;
    uint32_t graphics_family;
    void (*lock)(void *);
    void (*unlock)(void *);
    void *lock_context;
    void *metal_device;               /* id<MTLDevice> */
} ReadyPyroWaveNative;

typedef struct ReadyPyroWave ReadyPyroWave;

ReadyPyroWave *ready_pyrowave_create(const ReadyPyroWaveNative *native);
void ready_pyrowave_set_chroma(ReadyPyroWave *codec, unsigned chroma);
/* The image is SHADER_READ_ONLY_OPTIMAL and visible to compute reads. */
/* Encodes extent's image scaled to output (the displayed size), within
 * budget bytes per frame. */
bool ready_pyrowave_record(ReadyPyroWave *codec, VkCommandBuffer cmd, VkImage image, VkFormat format,
                           VkExtent2D extent, VkExtent2D output, size_t budget);
/* Copy the finished Vulkan bitstream into the serial decoder worker's
 * packet. The encoder may run again as soon as this returns. */
size_t ready_pyrowave_packetize(ReadyPyroWave *codec);
/* Consume the packet before the next packetize call. Returns a retained
 * id<MTLTexture> (BGRA8Unorm). If it is the requested CAMetalDrawable's
 * texture, the decoder has already scheduled presentation. AT is zero
 * or a target Mach time in seconds. */
void *ready_pyrowave_decode(ReadyPyroWave *codec, size_t packet_bytes, void *drawable, double at);
void ready_pyrowave_destroy(ReadyPyroWave *codec);

#ifdef __cplusplus
}
#endif

#endif
