// SPDX-License-Identifier: GPL-3.0-only
// A game's swapchains on the card's monitor, for a process that does not own the
// card. The pictures go through ReadyScanoutPort.h: the owner flips them, or hands
// them to the library behind its menu. Shared by the two Wine profiles.
//
// A swapchain of the monitor's size in BGRA8 UNORM gets the port's own images: what
// the game draws is what the plane reads. Any other one has images of its own, and
// each present copies or scales the picture into a port image on the GPU.
#ifndef READY_PORT_PRESENT_H
#define READY_PORT_PRESENT_H

#include "ReadyPresentationPolicy.h"
#include "ReadyScanoutPort.h"
#include <stdbool.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ReadyPort ReadyPort;
typedef struct ReadyPortChain ReadyPortChain;

typedef struct {
    VkInstance instance;
    VkPhysicalDevice physical;
    VkDevice device;
    PFN_vkGetInstanceProcAddr instance_proc;
    PFN_vkGetDeviceProcAddr device_proc;
    VkQueue queue; /* graphics, for every submission of the port */
    uint32_t family;
    /* Around each use of the queue. NULL when the callers of present() share a thread. */
    void *context;
    void (*lock)(void *), (*unlock)(void *);
} ReadyPortDevice;

/* drawn and ended run on threads of the port, without a lock, in this order for an
 * image. The image is not acquired again before ended has returned. */
typedef struct {
    void *context;
    /* Before and after the port's own commands, for a picture presented with `record`. */
    void (*record)(void *, VkCommandBuffer, uint32_t image, bool after);
    /* The GPU has finished. The picture is not shown before this returns. */
    void (*drawn)(void *, uint32_t image, uint64_t tag, VkResult);
    /* The picture reached the monitor at `flip_ns` (CLOCK_UPTIME_RAW), or never will: 0. */
    void (*ended)(void *, uint32_t image, uint64_t tag, uint64_t flip_ns);
} ReadyPortEvents;

typedef struct {
    ReadyPort *(*create)(ReadyOpenScanoutPort);
    void (*destroy)(ReadyPort *); /* no swapchain is left */
    /* 0, or -19 while there is no monitor. `mode` is then the last one, if any. */
    int (*mode)(ReadyPort *, unsigned wait_ms, ReadyScanoutMode *, ReadyScanoutOutputs *);
    /* Device extensions, for those the driver has. */
    const char *const *(*extensions)(ReadyPort *, uint32_t *count);
    /* The layers that Ready paints over the game (ReadyPresentLayers.h). */
    void (*hud)(ReadyPort *, const char *path);
    void (*device_gone)(ReadyPort *, VkDevice);

    VkResult (*swapchain)(ReadyPort *, const ReadyPortDevice *, const VkSwapchainCreateInfoKHR *, ReadyPresentationPolicy,
                          const ReadyPortEvents *, ReadyPortChain **);
    void (*release)(ReadyPortChain *);
    uint32_t (*images)(ReadyPortChain *, const VkImage **);
    /* An image can be acquired. Any thread. */
    VkResult (*wait)(ReadyPortChain *, uint64_t timeout);
    VkResult (*acquire)(ReadyPortChain *, uint64_t timeout, uint32_t *index);
    void (*cancel)(ReadyPortChain *, uint32_t index);
    /* Returns before the GPU has finished, unless the policy is synchronous. */
    VkResult (*present)(ReadyPortChain *, uint32_t index, VkPresentModeKHR, uint32_t wait_count, const VkSemaphore *waits,
                        uint64_t tag, bool record);
} ReadyPortAPI;

__attribute__((visibility("default"))) const ReadyPortAPI *ready_port_api_v1(void);

/* The largest rectangle with the game's aspect ratio, centered. */
static inline VkRect2D ready_port_fit(VkExtent2D game, VkExtent2D monitor)
{
    if (!game.width || !game.height) return (VkRect2D){{0, 0}, monitor};
    uint64_t width = monitor.width, height = (uint64_t)monitor.width * game.height / game.width;
    if (height > monitor.height) { height = monitor.height; width = (uint64_t)monitor.height * game.width / game.height; }
    if (width + 1 >= monitor.width) width = monitor.width; /* rounding: no one-pixel borders */
    if (height + 1 >= monitor.height) height = monitor.height;
    return (VkRect2D){{(int32_t)((monitor.width - width) / 2), (int32_t)((monitor.height - height) / 2)},
                      {(uint32_t)width, (uint32_t)height}};
}

/* The monitor as READY_WINE_SCREEN, "WxH@Hz;WxH,WxH,...": its mode, then every size it has. */
static inline void ready_port_screen(const ReadyScanoutMode *mode, const ReadyScanoutOutputs *outputs, char *text, size_t capacity)
{
    size_t used = (size_t)snprintf(text, capacity, "%ux%u@%u;%ux%u", mode->width, mode->height, (mode->refresh_millihz + 500) / 1000,
                                   mode->width, mode->height);
    for (uint32_t i = 0; i < outputs->mode_count && i < 128 && used + 16 < capacity; ++i) {
        const uint32_t *m = outputs->modes[i];
        bool seen = m[0] == mode->width && m[1] == mode->height;
        for (uint32_t k = 0; k < i; ++k) seen = seen || (outputs->modes[k][0] == m[0] && outputs->modes[k][1] == m[1]);
        if (!seen) used += (size_t)snprintf(text + used, capacity - used, ",%ux%u", m[0], m[1]);
    }
}

#ifdef __cplusplus
}
#endif
#endif
