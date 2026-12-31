/* SPDX-License-Identifier: MIT */
#pragma once
#include "ReadyTelemetry.h"

/* Only the GPU owner calls these functions. Driver calls run during
 * discovery or on the existing sampler thread, never from a present. */
#define READY_SENSOR(index) (UINT64_C(1) << (index))
#define READY_AMDGPU_DEVICE "/sys/bus/pci/devices/0000:00:00.0/"

typedef struct {
    ReadyTelemetryGPUBlock data;
    char driver[32];
} ready_gpu_readings;

typedef void *(*ready_sensor_resolve)(const char *);
typedef int (*ready_nv_uint)(void *, unsigned *);
typedef int (*ready_nv_fan)(void *, unsigned, unsigned *);
typedef struct {
    void *gpu;
    int (*shutdown)(void);
    int (*clock)(void *, int, unsigned *);
    int (*max_clock)(void *, int, unsigned *);
    int (*temperature)(void *, int, unsigned *);
    int (*threshold)(void *, int, unsigned *);
    ready_nv_uint power, fan, pcie_gen, pcie_width, power_limit, pcie_gen_max, pcie_width_max, replay;
    int (*pstate)(void *, int *);
    int (*utilization)(void *, unsigned *);
    int (*reasons)(void *, unsigned long long *);
    int (*memory)(void *, unsigned long long *);
    int (*memory_v2)(void *, void *);
    int (*bar1)(void *, unsigned long long *);
    int (*throughput)(void *, int, unsigned *);
    int (*energy)(void *, unsigned long long *);
    int (*encoder)(void *, unsigned *, unsigned *);
    int (*decoder)(void *, unsigned *, unsigned *);
    int (*field)(void *, int, void *);
    ready_nv_uint num_fans;
    ready_nv_fan fan_v2, fan_target, fan_policy;
    int (*fan_min_max)(void *, unsigned *, unsigned *);
    int (*fan_rpm)(void *, unsigned *);
    unsigned fans;
    bool legacy_fan, stopped;
    int tx_status, rx_status;
    char driver[32];
} ready_nv_sensors;

typedef long (*ready_sensor_file)(const char *, char *, size_t);
typedef struct {
    ready_sensor_file read;
    char hwmon[160];
    unsigned temperature[3]; /* edge, junction, VRAM, from channel labels */
    unsigned core_clock, memory_clock;
    bool dpm_core, dpm_memory, use_power_input;
    char driver[32];
} ready_amd_sensors;

void ready_sensors_init(ready_gpu_readings *r, const char *driver);
void ready_sensors_begin_title(ready_gpu_readings *r);
void ready_sensors_publish(ReadyTelemetryShared *t, const ready_gpu_readings *r, uint64_t now);
uint64_t ready_sensors_wanted(const ReadyTelemetryShared *t);
uint64_t ready_sensors_dynamic(const ready_gpu_readings *r, uint64_t request);
uint64_t ready_sensors_next(uint64_t wanted, uint64_t *pending, unsigned *cursor, unsigned *delay);
void ready_sensors_select(ready_gpu_readings *r, uint64_t request);
int ready_sensors_description(const ready_gpu_readings *r, unsigned vendor, unsigned device, char *out, size_t size);

int ready_nv_open(ready_nv_sensors *nv, ready_sensor_resolve resolve);
void ready_nv_close(ready_nv_sensors *nv);
void ready_nv_read(ready_nv_sensors *nv, ready_gpu_readings *r, uint64_t mask);
void ready_amd_open(ready_amd_sensors *amd, ready_sensor_file read, const char *hwmon);
void ready_amd_read(ready_amd_sensors *amd, ready_gpu_readings *r, uint64_t mask);
