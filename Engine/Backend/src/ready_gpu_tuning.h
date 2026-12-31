/* SPDX-License-Identifier: MIT
 * Card tuning requested by Ready (fans, power and temperature limits, clock
 * offsets or the clock/voltage curve, lighting), applied through the stock
 * driver's own interfaces: NVML on NVIDIA, amdgpu sysfs/hwmon on AMD.
 *
 * Ready writes the wanted state in the session's shared file (see
 * ReadyTelemetry.h); the GPU sampler thread calls ready_gpu_tuning_tick about
 * once a second, which applies a new request, runs the fan curve and keeps a
 * temperature floor under any manual fan setting. The normal release puts
 * every setting back to the card's default; the emergency release does not
 * touch the device (it is about to be reset). Keys: Docs/GPU_TUNING.md. */
#ifndef READY_GPU_TUNING_H
#define READY_GPU_TUNING_H
#include <stdbool.h>
#include <stddef.h>

/* NVIDIA: the NVML device handle the sampler opened. */
void ready_gpu_tuning_start_nvidia(void *nvml_device);
/* AMD: amdgpu's PCI device directory and hwmon directory, both ending in '/'. */
void ready_gpu_tuning_start_amd(const char *device_dir, const char *hwmon_dir);
/* Sampler thread. TEMPERATURE_C: the core/edge temperature just read, or NaN. */
void ready_gpu_tuning_tick(double temperature_c);
/* A live tuning owner retains its independent temperature guard. */
bool ready_gpu_tuning_monitors_temperature(void);
/* Back to the card's defaults (normal release, sampler thread stopped). */
void ready_gpu_tuning_restore(void);
/* Before the kernel starts: whether Ready's request edits the AMD clock and
 * voltage table (needs amdgpu's OverDrive feature bit at boot). */
bool ready_gpu_tuning_wants_overdrive(void);
const char *ready_gpu_tuning_amd_cmdline(const char *profile);

/* From ready_linux_gpu.c: sysfs inside the Linux kernel. */
long ready_linux_sysfs_read(const char *path, char *text, size_t size);
long ready_linux_sysfs_write(const char *path, const char *text);

#endif
