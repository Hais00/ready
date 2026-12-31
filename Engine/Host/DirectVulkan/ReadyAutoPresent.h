// SPDX-License-Identifier: GPL-3.0-only
#pragma once
/* Automatic presentation (Impostazioni › Latenza di presentazione: Automatico).
 *
 * The game's own VSync decides, in every Wine and on every output. Ready offers the
 * game FIFO, IMMEDIATE and MAILBOX; D3D translators pick the mode from the game's sync
 * interval (vkd3d-proton and DXVK prefer IMMEDIATE with VSync off) and change it when
 * the game does, per present (VK_KHR_swapchain_maintenance1) or with a new swapchain.
 *
 *   VSync on  (FIFO, FIFO_RELAXED) -> every frame waits for the display.
 *   VSync off (IMMEDIATE, MAILBOX) -> MAILBOX: the newest frame replaces the waiting one,
 *                                     no tearing;
 *                                     IMMEDIATE with low latency (Prestazioni › Latenza)
 *                                     where the output can tear.
 *
 * A mode chosen in the settings (FIFO, IMMEDIATE, MAILBOX) is not automatic: it wins. */
#include "ReadyPresentationPolicy.h"
#include <dlfcn.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <vulkan/vulkan.h>

static inline int ready_low_latency_parse(const char *value)
{
    if (!value || !*value) return -1;
    if (!strcmp(value, "ultra") || !strcmp(value, "2")) return 2;
    if (!strcmp(value, "on") || !strcmp(value, "1")) return 1;
    return 0;
}

/* 0 off, 1 on, 2 ultra. READY_LOW_LATENCY wins over latency.mode in the profile Ready
 * publishes for the game being started (ReadyTelemetry). Read once per module. */
static inline int ready_low_latency_mode(void)
{
    static int mode = -1;
    if (mode >= 0) return mode;
    int found = ready_low_latency_parse(getenv("READY_LOW_LATENCY"));
    if (found < 0) {
        found = 0;
        typedef void *(*Shared)(void);
        typedef bool (*Take)(void *, uint64_t *, char *, size_t);
        const Shared shared = (Shared)dlsym(RTLD_DEFAULT, "ready_telemetry_shared");
        const Take take = (Take)dlsym(RTLD_DEFAULT, "ready_telemetry_take_tuning");
        void *telemetry = shared ? shared() : NULL;
        static char text[4096];
        uint64_t seen = 0;
        if (telemetry && take && take(telemetry, &seen, text, sizeof(text))) {
            const char *line = strstr(text, "latency.mode=");
            if (line) {
                char value[16];
                size_t length = strcspn(line + 13, "\r\n");
                if (length >= sizeof(value)) length = sizeof(value) - 1;
                memcpy(value, line + 13, length);
                value[length] = 0;
                const int parsed = ready_low_latency_parse(value);
                found = parsed > 0 ? parsed : 0;
            }
        }
    }
    mode = found;
    return mode;
}

static inline bool ready_present_mode_waits(VkPresentModeKHR mode)
{
    return mode == VK_PRESENT_MODE_FIFO_KHR || mode == VK_PRESENT_MODE_FIFO_RELAXED_KHR;
}

/* The mode Ready uses for what the game asked, with the settings' mode POLICY_MODE.
 * CAN_TEAR: the output can show a frame before the display's refresh. */
static inline VkPresentModeKHR ready_auto_present_mode(unsigned policy_mode, VkPresentModeKHR game,
                                                       int low_latency, bool can_tear)
{
    if (policy_mode != READY_MODE_AUTO) return game;
    if (game != VK_PRESENT_MODE_IMMEDIATE_KHR && game != VK_PRESENT_MODE_MAILBOX_KHR) return game;
    return low_latency && can_tear ? VK_PRESENT_MODE_IMMEDIATE_KHR : VK_PRESENT_MODE_MAILBOX_KHR;
}

static inline const char *ready_present_mode_name(VkPresentModeKHR mode)
{
    switch (mode) {
        case VK_PRESENT_MODE_IMMEDIATE_KHR: return "immediate";
        case VK_PRESENT_MODE_MAILBOX_KHR: return "mailbox";
        case VK_PRESENT_MODE_FIFO_KHR: return "fifo";
        case VK_PRESENT_MODE_FIFO_RELAXED_KHR: return "fifo_relaxed";
        default: return "other";
    }
}
