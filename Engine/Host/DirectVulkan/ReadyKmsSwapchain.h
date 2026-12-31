// SPDX-License-Identifier: GPL-3.0-only
#ifndef READY_KMS_SWAPCHAIN_H
#define READY_KMS_SWAPCHAIN_H

#include "ReadyKmsOutput.h"
#include <vulkan/vulkan.h>

#ifdef __cplusplus
extern "C" {
#endif

#define READY_KMS_API __attribute__((visibility("default")))

typedef struct ReadyKmsPresenter ReadyKmsPresenter;
typedef struct ReadyKmsSwapchain ReadyKmsSwapchain;

READY_KMS_API void ready_kms_swapchain_configure(ReadyKmsSwapchain *, ReadyKmsImmediate);

/* Private to the presenter. Called under the presenter lock, only for
 * successful direct flips from this chain. */
typedef void (*ReadyKmsObserved)(void *, uint64_t, uint64_t);
void ready_kms_observe(ReadyKmsSwapchain *, void *, ReadyKmsObserved);

// Only the native presenter registers this callback. The layer owner
// outlives presentation on this swapchain. There is no guest ABI change.
typedef struct {
    void *context;
    VkCommandBuffer (*record)(void *, uint32_t, VkFence *);
    void (*submitted)(void *);
} ReadyKmsHUD;
void ready_kms_attach_hud(ReadyKmsSwapchain *, ReadyKmsHUD);

READY_KMS_API ReadyKmsPresenter *ready_kms_presenter_create(const ReadyKmsOutput *output);
READY_KMS_API void ready_kms_presenter_destroy(ReadyKmsPresenter *presenter);

READY_KMS_API VkResult ready_kms_swapchain_create(ReadyKmsPresenter *presenter, VkPhysicalDevice physical, VkDevice device,
    VkInstance instance, PFN_vkGetInstanceProcAddr gipa, PFN_vkGetDeviceProcAddr gdpa,
    const VkSwapchainCreateInfoKHR *info, ReadyKmsSwapchain **value);
READY_KMS_API void ready_kms_swapchain_set_immediate(ReadyKmsSwapchain *swapchain, ReadyKmsImmediate submit);
READY_KMS_API void ready_kms_swapchain_destroy(ReadyKmsSwapchain *swapchain);
READY_KMS_API VkResult ready_kms_swapchain_images(ReadyKmsSwapchain *swapchain, uint32_t *count, VkImage *images);
READY_KMS_API VkResult ready_kms_swapchain_acquire(ReadyKmsSwapchain *swapchain, uint64_t timeout, uint32_t *index);
READY_KMS_API void ready_kms_swapchain_release_image(ReadyKmsSwapchain *swapchain, uint32_t index);
/* The Linux WSI already owns an image index. Claim that exact image only
 * after the preceding flip, then wait for its own scanout completion. */
READY_KMS_API VkResult ready_kms_swapchain_complete(ReadyKmsSwapchain *swapchain);
READY_KMS_API VkResult ready_kms_swapchain_present_selected(ReadyKmsSwapchain *swapchain, VkQueue queue, uint32_t index);
READY_KMS_API VkResult ready_kms_swapchain_present(ReadyKmsSwapchain *swapchain, VkQueue queue, uint32_t index);

#ifdef __cplusplus
}
#endif
#endif
