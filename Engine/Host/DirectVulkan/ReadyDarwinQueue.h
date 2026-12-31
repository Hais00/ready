// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "ReadyPresentationPolicy.h"
#include <dispatch/dispatch.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <vulkan/vulkan.h>

/* One externally synchronized WSI producer, one serial worker. A pending
 * mailbox ticket owns one permit until claimed or replaced. Replacement
 * transfers that same permit to the newer image. Retire skipped images on
 * the worker in submission order so external waits and IDs still complete.
 * Each image index is unique until its own worker signals image_free. */
typedef struct {
    void *permits;
    unsigned depth, peak;
    _Atomic unsigned pending, occupied;
    uint64_t accepted, replaced;
} ReadyDarwinQueue;

static inline VkPresentModeKHR ready_arm_mode(ReadyPresentationPolicy p, VkPresentModeKHR requested)
{
    switch (p.mode) {
        case READY_MODE_IMMEDIATE: return VK_PRESENT_MODE_IMMEDIATE_KHR;
        case READY_MODE_FIFO: return VK_PRESENT_MODE_FIFO_KHR;
        case READY_MODE_MAILBOX: return VK_PRESENT_MODE_MAILBOX_KHR;
        default: return requested;
    }
}

static inline unsigned ready_arm_depth(ReadyPresentationPolicy p, unsigned images)
{
    return p.flight && p.flight < images ? p.flight : images;
}

static inline bool ready_arm_submit(ReadyDarwinQueue *q, unsigned image, bool mailbox, dispatch_time_t deadline)
{
    if (mailbox && atomic_exchange(&q->pending, image + 1)) {
        ++q->accepted;
        ++q->replaced;
        return true;
    }
    dispatch_semaphore_t permits = (__bridge dispatch_semaphore_t)q->permits;
    if (dispatch_semaphore_wait(permits, deadline)) {
        if (mailbox) atomic_store(&q->pending, 0);
        return false;
    }
    unsigned occupied = atomic_fetch_add(&q->occupied, 1) + 1;
    if (occupied > q->peak) q->peak = occupied;
    ++q->accepted;
    return true;
}

static inline bool ready_arm_claim(ReadyDarwinQueue *q, unsigned image)
{
    unsigned expected = image + 1;
    return atomic_compare_exchange_strong(&q->pending, &expected, 0);
}

static inline void ready_arm_release(ReadyDarwinQueue *q)
{
    atomic_fetch_sub(&q->occupied, 1);
    dispatch_semaphore_signal((__bridge dispatch_semaphore_t)q->permits);
}
