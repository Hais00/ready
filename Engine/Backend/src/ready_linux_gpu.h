/* SPDX-License-Identifier: MIT
 * Linux GPU subsystem for one PCI GPU, inside the calling Darwin process.
 *
 * OpenPCI hands the process the device's BARs, DMA and interrupts; LKL runs
 * a stock Linux kernel (MMU, 64 KiB pages) whose PCI host is that device;
 * stock kernel modules drive it. Linux user code reaches the device through
 * the kernel's own device nodes, mmap and ioctl. No VM is involved.
 *
 * Everything vendor-specific is in the configuration: which modules to
 * load, which firmware to stage, and how to create device nodes that
 * Linux userspace (udev, nvidia-modprobe) would normally create.
 *
 * One kernel serves every vendor: drivers built into it (DRM, amdgpu) bind
 * when the device is attached after boot; out-of-tree modules (nvidia.ko)
 * load after that. devtmpfs provides the nodes of in-tree drivers, and a
 * host thread answers the kernel's firmware requests from host directories
 * (the job of udev's firmware helper), so no firmware is copied up front.
 */
#ifndef READY_LINUX_GPU_H
#define READY_LINUX_GPU_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

typedef struct {
    const char *path;  /* stock .ko built against this LKL tree */
    const char *name;  /* name for delete_module */
    const char *parameters;
} ready_linux_module;

typedef struct {
    uint16_t vendor_id;                 /* PCI vendor to claim through OpenPCI; 0: first GPU */
    const char *kernel_command_line;    /* NULL: default. Otherwise one matching mem= token is required. */
    const char *extra_command_line;     /* appended to the default (driver parameters) */
    /* Host directories that stand for /lib/firmware (searched in order). */
    const char *const *firmware_dirs;
    size_t firmware_dir_count;
    const char *nvidia_firmware_dir;    /* staged at /lib/firmware/nvidia/<version> */
    const ready_linux_module *modules;  /* loaded in order, unloaded in reverse */
    size_t module_count;
    /* After the modules load: create the device nodes userspace expects. */
    int (*create_nodes)(void *context);
    void *node_context;
} ready_linux_gpu_config;

typedef struct ready_linux_gpu ready_linux_gpu;

/* Returns 0 and a running subsystem, or nonzero with everything released. */
int ready_linux_gpu_start(const ready_linux_gpu_config *config, ready_linux_gpu **gpu);

/* Which GPU OpenPCI offers (no claim, nothing changes): 0 when none. */
int ready_linux_gpu_detect(uint16_t *vendor, uint16_t *device, bool *simulated);

/* PCI identity as Linux sees it (domain 0, bus 0, device 0, function 0). */
uint16_t ready_linux_gpu_vendor(const ready_linux_gpu *gpu);
uint16_t ready_linux_gpu_device(const ready_linux_gpu *gpu);

/* Linux userspace must have closed every fd and mapping on the device.
 * Returns 0 when Linux halted and OpenPCI acknowledged the release. Any other
 * result means OpenPCI ownership is deliberately retained (never forced). */
int ready_linux_gpu_stop(ready_linux_gpu **gpu);

/* The NVIDIA open kernel modules have no udev rules: their nodes come from
 * nvidia-modprobe. This does the same from /proc/driver/nvidia/gpus. */
int ready_linux_gpu_nvidia_nodes(void *context);

/* In-tree DRM drivers get their nodes from devtmpfs: check the render node
 * exists (context: const char * node path, NULL for /dev/dri/renderD128). */
int ready_linux_gpu_drm_nodes(void *context);

/* Called first by the emergency release (e.g. to stop threads that would
 * still enter the driver once the device is reset). */
void ready_linux_gpu_set_emergency_hook(void (*hook)(void));

/* Memory seen from Linux and the bridge: kernel RAM (the main DMA window),
 * extra DMA regions registered on demand, BAR accesses through safe copies. */
typedef struct {
    unsigned long long ram_total_kb, ram_free_kb, ram_available_kb;
    unsigned long long dma_window_bytes, dma_regions, dma_region_bytes, dma_maps_total;
    unsigned long long dma_idle_bytes, dma_idle_regions, dma_retire_pending;
    unsigned long long dma_trimmed_bytes, dma_trim_count;
    unsigned long long bar_memcpy_calls, bar_memset_calls;
} ready_linux_gpu_memory_stats;
int ready_linux_gpu_memory(ready_linux_gpu *gpu, ready_linux_gpu_memory_stats *out);

/* READY_AMD_SAMPLE_MS: amdgpu sysfs counters (PCIe traffic, VRAM/GTT, clocks) to stderr. */
struct ReadyTelemetryShared;
int ready_linux_gpu_amd_sensor_profile(ready_linux_gpu *gpu, char *out, size_t size);
void ready_linux_gpu_amd_sensor_reset(void);
bool ready_linux_gpu_amd_sampler_start(ready_linux_gpu *gpu, struct ReadyTelemetryShared *session);
void ready_linux_gpu_amd_sampler_stop(bool wait);

#endif
