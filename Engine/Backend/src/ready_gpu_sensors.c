/* SPDX-License-Identifier: MIT */
#include "ready_gpu_sensors.h"
#include "ready_host_format.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define BIT(name) READY_SENSOR(READY_GPU_##name)
#define NEED(name) ((mask & BIT(name)) != 0)
#define MIB 1048576.0

/* These are properties of a running driver, not a graphics API or a PCI ID.
 * Keep frequency limits separate from the current clock. Power limits can
 * change during play, so they are not in the constant set. */
static const uint64_t fixed = BIT(CORE_CLOCK_MAX_MHZ) | BIT(MEMORY_CLOCK_MAX_MHZ) |
    BIT(SHADER_CLOCK_MAX_MHZ) | BIT(VIDEO_CLOCK_MAX_MHZ) | BIT(PCIE_GENERATION_MAX) |
    BIT(PCIE_WIDTH_MAX) | BIT(SLOWDOWN_C) | BIT(SHUTDOWN_C) | BIT(CORE_LIMIT_C) |
    BIT(MEMORY_LIMIT_C) | BIT(FAN_COUNT) | BIT(GTT_TOTAL_MIB) | BIT(VISIBLE_VRAM_TOTAL_MIB);

static void driver_name(char *out, const char *family, const char *version)
{
    size_t i = 0;
    while (*family && i < 31) out[i++] = *family++;
    if (version && *version && i < 30) {
        const size_t start = i;
        out[i++] = '-';
        while (*version && i < 31) {
            char c = *version++;
            if ((c < '0' || c > '9') && c != '.') break;
            out[i++] = c;
        }
        if (i == start + 1) i = start;
    }
    out[i] = 0;
}

void ready_sensors_init(ready_gpu_readings *r, const char *driver)
{
    memset(r, 0, sizeof(*r));
    r->data.schema = READY_GPU_CATALOG_V1;
    for (unsigned i = 0; i < READY_GPU_SENSOR_COUNT; ++i) r->data.values[i] = NAN;
    ready_host_snprintf(r->driver, sizeof(r->driver), "%s", driver);
}

static void record(ready_gpu_readings *r, unsigned slot, double value, bool temporary)
{
    uint64_t flag = READY_SENSOR(slot);
    if (isfinite(value)) {
        r->data.values[slot] = value;
        r->data.supported |= flag;
        r->data.retry &= ~flag;
        r->data.valid |= flag;
    } else {
        r->data.values[slot] = NAN;
        r->data.valid &= ~flag;
        if (temporary) r->data.retry |= flag;
        else {
            r->data.retry &= ~flag;
            r->data.supported &= ~flag;
        }
    }
}

void ready_sensors_select(ready_gpu_readings *r, uint64_t request)
{
    uint64_t stale = r->data.valid & ~(request | fixed);
    while (stale) {
        r->data.values[__builtin_ctzll(stale)] = NAN;
        stale &= stale - 1;
    }
    r->data.valid &= request | fixed;
}

void ready_sensors_begin_title(ready_gpu_readings *r)
{
    /* A scan may have happened minutes ago. Only its static properties
     * and capabilities carry over, not readings or per-game counters. */
    ready_sensors_select(r, 0);
    r->data.queries = 0;
}

void ready_sensors_publish(ReadyTelemetryShared *t, const ready_gpu_readings *r, uint64_t now)
{
    if (!t) return;
    ready_telemetry_gpu_begin(t);
    memcpy(&t->gpu_block, &r->data, offsetof(ReadyTelemetryGPUBlock, request));
    memcpy(t->gpu_driver, r->driver, sizeof(t->gpu_driver));
    ready_telemetry_gpu_end(t, now);
}

int ready_sensors_description(const ready_gpu_readings *r, unsigned vendor, unsigned device, char *out, size_t size)
{
    if (!out || !size || r->data.schema != READY_GPU_CATALOG_V1) return 0;
    int n = ready_host_snprintf(out, size, "v1 %u %u %s %llu %llu", vendor, device, r->driver,
        (unsigned long long)r->data.supported, (unsigned long long)r->data.retry);
    return n > 0 && (size_t)n < size;
}

uint64_t ready_sensors_wanted(const ReadyTelemetryShared *t)
{
    if (!t) return 0;
    const uint64_t request = __atomic_load_n(&t->gpu_block.request, __ATOMIC_ACQUIRE);
    if ((request & ~READY_GPU_ALL) == READY_GPU_REQUEST_V1) return request & READY_GPU_ALL;
    switch (__atomic_load_n(&t->sensor_mode, __ATOMIC_ACQUIRE)) {
        case 1: return 0;
        case 2: return BIT(LOAD_PERCENT) | BIT(MEMORY_CONTROLLER_PERCENT) | BIT(TEMPERATURE_C) |
                       BIT(CORE_CLOCK_MHZ) | BIT(VRAM_USED_MIB) | BIT(VRAM_TOTAL_MIB) | BIT(POWER_W);
        default: return READY_GPU_ALL;
    }
}

uint64_t ready_sensors_dynamic(const ready_gpu_readings *r, uint64_t request)
{
    return request & ((r->data.supported & ~fixed) | r->data.retry);
}

/* NVML is relatively expensive on an external bus. Group outputs of one
 * call, then spread groups across a ~2 s sweep (400 ms for the default
 * five). Never run the whole extended catalogue just to add one counter.
 * PENDING holds what was just asked for and has no value yet. Each of its
 * groups gets one early turn, 50 ms after the one before: nobody waits a
 * whole sweep in front of a dash, and the calls still do not pile up. */
uint64_t ready_sensors_next(uint64_t wanted, uint64_t *pending, unsigned *cursor, unsigned *delay)
{
    static const uint64_t groups[] = {
        BIT(LOAD_PERCENT) | BIT(MEMORY_CONTROLLER_PERCENT), BIT(TEMPERATURE_C), BIT(CORE_CLOCK_MHZ),
        BIT(VRAM_USED_MIB) | BIT(VRAM_TOTAL_MIB) | BIT(VRAM_RESERVED_MIB), BIT(POWER_W),
        BIT(BAR1_USED_MIB) | BIT(BAR1_TOTAL_MIB), BIT(PCIE_GENERATION) | BIT(PCIE_WIDTH)
    };
    uint64_t ordered[READY_GPU_SENSOR_COUNT];
    unsigned count = 0;
    wanted &= READY_GPU_ALL;
    for (unsigned i = 0; i < sizeof(groups) / sizeof(*groups); ++i) {
        if (wanted & groups[i]) ordered[count++] = wanted & groups[i];
        wanted &= ~groups[i];
    }
    while (wanted) {
        ordered[count++] = READY_SENSOR(__builtin_ctzll(wanted));
        wanted &= wanted - 1;
    }
    if (!count) { *delay = 1000; *cursor = 0; *pending = 0; return 0; }
    *delay = count <= 2 ? 1000 : 2000 / count;
    if (*delay < 50) *delay = 50;
    for (unsigned i = 0; i < count; ++i) {
        if (!(*pending & ordered[i])) continue;
        *pending &= ~ordered[i];
        for (unsigned j = i + 1; j < count; ++j)
            if (*pending & ordered[j]) *delay = 50;
        return ordered[i];
    }
    unsigned current = *cursor % count;
    *cursor = (current + 1) % count;
    return ordered[current];
}

#include "ready_nvml_sensors.inc"
#include "ready_amd_sensors.inc"
