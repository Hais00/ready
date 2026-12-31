/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only */
#include "ready_display_state.h"

#include <lkl.h>
#include <lkl/linux/fcntl.h>
#include <lkl/linux/mman.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void ready_display_library_link(int enabled);
__attribute__((visibility("default"))) void ready_display_library_link(int enabled)
{
    if (enabled) ready_display_state_start();
    else ready_display_state_stop();
}


uint32_t ready_display_nvidia_connector_id(const char *name);

uint32_t ready_display_library_nvidia_connector(const char *name);
__attribute__((visibility("default"))) uint32_t ready_display_library_nvidia_connector(const char *name)
{
    return ready_display_nvidia_connector_id(name);
}

int ready_display_library_drm_connector_id(const char *connector, uint32_t *id);
int ready_display_library_drm_connector_id(const char *connector, uint32_t *id)
{
    if (!connector || !id || !*connector ||
        strspn(connector, "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-") != strlen(connector)) return -1;
    char path[128], value[32] = {0};
    if (snprintf(path, sizeof(path), "/sys/class/drm/card0-%s/connector_id", connector) >= (int)sizeof(path)) return -1;
    const long attr = lkl_sys_open(path, LKL_O_RDONLY, 0);
    if (attr < 0) return (int)attr;
    const long count = lkl_sys_read((unsigned)attr, value, sizeof(value) - 1);
    lkl_sys_close((unsigned)attr);
    if (count < 1) return -1;
    const unsigned long connector_id = strtoul(value, NULL, 10);
    if (!connector_id || connector_id > UINT32_MAX) return -1;
    *id = (uint32_t)connector_id;
    return 0;
}

int ready_display_library_open_drm_connector(const char *connector, uint32_t *id);
__attribute__((visibility("default"))) int ready_display_library_open_drm_connector(const char *connector, uint32_t *id)
{
    const int result = ready_display_library_drm_connector_id(connector, id);
    if (result < 0) return result;
    return (int)lkl_sys_open("/dev/dri/card0", LKL_O_RDWR, 0);
}

/* 1 when the GPU's driver offers DRM/KMS (amdgpu; NVIDIA with nvidia-drm). */
int ready_display_library_drm_available(void);
__attribute__((visibility("default"))) int ready_display_library_drm_available(void)
{
    const long fd = lkl_sys_open("/dev/dri/card0", LKL_O_RDWR, 0);
    if (fd < 0) return 0;
    lkl_sys_close((unsigned)fd);
    return 1;
}

void ready_display_library_close_drm(int fd);
__attribute__((visibility("default"))) void ready_display_library_close_drm(int fd)
{
    if (fd >= 0) (void)lkl_sys_close((unsigned)fd);
}

/* The resident Vulkan transport exports these pages to its Wine clients.
 * The Linux driver must pin the allocation through its own LKL address space. */
void *ready_probe_lkl_allocate(size_t size);
__attribute__((visibility("default"))) void *ready_probe_lkl_allocate(size_t size)
{
    const long result = lkl_sys_mmap_pgoff(0, size, LKL_PROT_READ | LKL_PROT_WRITE,
        LKL_MAP_PRIVATE | LKL_MAP_ANONYMOUS | LKL_MAP_POPULATE, -1, 0);
    return result < 0 && result >= -4095 ? NULL : (void *)(uintptr_t)result;
}

void ready_probe_lkl_release(void *pointer, size_t size);
__attribute__((visibility("default"))) void ready_probe_lkl_release(void *pointer, size_t size)
{
    lkl_sys_munmap((long)pointer, size);
}
