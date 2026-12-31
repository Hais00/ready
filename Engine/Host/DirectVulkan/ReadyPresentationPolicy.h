// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <stdlib.h>
#include <string.h>

/* Native policy for the lifetime of a resident owner. Never parse settings
 * supplied by a guest process. Zero leaves the corresponding choice alone. */
enum { READY_MODE_AUTO, READY_MODE_FIFO, READY_MODE_IMMEDIATE, READY_MODE_MAILBOX };
enum { READY_ASYNC_AUTO, READY_ASYNC_ON, READY_ASYNC_OFF };
typedef struct ReadyPresentationPolicy {
    unsigned images, queue, flight, mode, async_mode;
} ReadyPresentationPolicy;

static inline unsigned ready_policy_number(const char *key, unsigned minimum, unsigned maximum)
{
    const char *s = getenv(key);
    if (!s || !s[0] || s[1] || s[0] < '0' || s[0] > '9') return 0;
    unsigned n = (unsigned)(s[0] - '0');
    return n >= minimum && n <= maximum ? n : 0;
}

static inline ReadyPresentationPolicy ready_presentation_policy(void)
{
    const char *mode = getenv("READY_PRESENT_MODE");
    const char *worker = getenv("READY_PRESENT_ASYNC");
    ReadyPresentationPolicy p = {
        ready_policy_number("READY_SWAPCHAIN_IMAGES", 2, 8),
        ready_policy_number("READY_RENDER_QUEUE", 1, 8),
        ready_policy_number("READY_FRAMES_IN_FLIGHT", 1, 3),
        READY_MODE_AUTO, READY_ASYNC_AUTO
    };
    if (mode && !strcmp(mode, "fifo")) p.mode = READY_MODE_FIFO;
    if (mode && !strcmp(mode, "immediate")) p.mode = READY_MODE_IMMEDIATE;
    if (mode && !strcmp(mode, "mailbox")) p.mode = READY_MODE_MAILBOX;
    if (worker && !strcmp(worker, "on")) p.async_mode = READY_ASYNC_ON;
    if (worker && !strcmp(worker, "off")) p.async_mode = READY_ASYNC_OFF;
    return p;
}

/* The Linux Vulkan renderer can use KMS on any driver providing the
 * required display, export and synchronization operations. The game still
 * chooses its sync interval. An explicit compatibility switch always wins. */
static inline int ready_linux_default_on(const char *key)
{
    const char *value = getenv(key);
    return !value || !*value || !strcmp(value, "1");
}

static inline ReadyPresentationPolicy ready_linux_kms_policy(void)
{
    ReadyPresentationPolicy p = ready_presentation_policy();
    // Resolve each Auto field independently. Selecting only a present
    // mode must not lose the default worker or the spare image.
    if (!p.images) p.images = 4;
    if (!p.queue) p.queue = 1;
    if (!p.flight) p.flight = 3;
    if (!p.async_mode) p.async_mode = READY_ASYNC_ON;
    if (!ready_linux_default_on("READY_DISPLAY_LIBRARY_LINUX_KMS_ASYNC")) p.async_mode = READY_ASYNC_OFF;
    return p;
}

static inline int ready_linux_defer_scanout(ReadyPresentationPolicy p, unsigned images)
{
    return images >= 3 && p.flight != 1 && p.async_mode != READY_ASYNC_OFF;
}

static inline unsigned ready_policy_images(ReadyPresentationPolicy p, unsigned minimum)
{
    unsigned count = p.images > minimum ? p.images : minimum;
    return count < 2 ? 2 : count;
}

static inline const char *ready_policy_mode_name(unsigned mode)
{
    switch (mode) {
        case READY_MODE_FIFO: return "fifo";
        case READY_MODE_IMMEDIATE: return "immediate";
        case READY_MODE_MAILBOX: return "mailbox";
        default: return "auto";
    }
}
