// SPDX-License-Identifier: GPL-3.0-only
// The monitor mode that READY_DISPLAY_MODE=WIDTHxHEIGHT[@HERTZ] asks for. 119.880 is
// one exact rate, 120 is any that rounds to it.
#ifndef READY_DISPLAY_MODE_H
#define READY_DISPLAY_MODE_H
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <vulkan/vulkan_core.h>

static inline bool ready_display_mode_matches(const char *pinned, const VkDisplayModeParametersKHR *mode)
{
    unsigned width = 0, height = 0;
    double hertz = 0;
    if (sscanf(pinned, "%ux%u@%lf", &width, &height, &hertz) < 2 || mode->visibleRegion.width != width ||
        mode->visibleRegion.height != height) return false;
    if (!(hertz > 0)) return true;
    return strchr(pinned, '.') ? fabs(mode->refreshRate - hertz * 1000) < 1 : (mode->refreshRate + 500) / 1000 == hertz;
}

/* The largest mode with the highest rate, among the pinned ones when the monitor has any, else
 * among those of the pinned size. */
static inline uint32_t ready_display_mode_pick(const char *pinned, const VkDisplayModePropertiesKHR *modes, uint32_t count)
{
    bool found = false;
    for (uint32_t i = 0; pinned && i < count; ++i) found |= ready_display_mode_matches(pinned, &modes[i].parameters);
    unsigned width = 0, height = 0;
    char size[24];
    if (pinned && !found && sscanf(pinned, "%ux%u", &width, &height) == 2) {
        snprintf(size, sizeof(size), "%ux%u", width, height);
        for (uint32_t i = 0; i < count; ++i) found |= ready_display_mode_matches(size, &modes[i].parameters);
        fprintf(stderr, "READY_DISPLAY_MODE=%s not offered by the monitor: using its %s mode\n", pinned, found ? size : "largest");
        pinned = size;
    }
    uint32_t best = UINT32_MAX;
    for (uint32_t i = 0; i < count; ++i) {
        const VkDisplayModeParametersKHR *m = &modes[i].parameters;
        if (found && !ready_display_mode_matches(pinned, m)) continue;
        if (best != UINT32_MAX) {
            const VkDisplayModeParametersKHR *b = &modes[best].parameters;
            const uint64_t area = (uint64_t)m->visibleRegion.width * m->visibleRegion.height;
            const uint64_t former = (uint64_t)b->visibleRegion.width * b->visibleRegion.height;
            if (area < former || (area == former && m->refreshRate <= b->refreshRate)) continue;
        }
        best = i;
    }
    return count ? best : 0;
}
#endif
