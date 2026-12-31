// SPDX-License-Identifier: GPL-3.0-only
#ifndef READY_NATIVE_VULKAN_ENVIRONMENT_H
#define READY_NATIVE_VULKAN_ENVIRONMENT_H

#include <stdlib.h>
#include <string.h>
#include <crt_externs.h>

/* The packaged native tools resolve the drivers themselves. Remove inherited
 * loader overrides and variables from retired remote Vulkan launchers. */
static inline void ready_native_vulkan_environment(void)
{
    unsetenv("VK_DRIVER_FILES");
    unsetenv("VK_ICD_FILENAMES");
    unsetenv("VK_ADD_DRIVER_FILES");
    for (size_t i = 0; (*_NSGetEnviron())[i];) {
        const char *entry = (*_NSGetEnviron())[i];
        if (strncmp(entry, "VIRTGPU_", 8) && strncmp(entry, "READY_GFXSTREAM_", 16) &&
            strncmp(entry, "READY_TEST_IPC_", 15)) {
            ++i;
            continue;
        }
        const char *equals = strchr(entry, '=');
        if (!equals) { ++i; continue; }
        char *key = strndup(entry, (size_t)(equals - entry));
        if (!key) { ++i; continue; }
        if (unsetenv(key)) ++i;
        free(key);
    }
}

#endif
