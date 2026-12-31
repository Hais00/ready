/* SPDX-License-Identifier: MIT
 * CPU-only fixture. All driver responses below are local test data. */
#include "ready_gpu_sensors.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define B(name) READY_SENSOR(READY_GPU_##name)
#define V(name) r.data.values[READY_GPU_##name]
static int opens, closes, loads, powers, utilization_status;
static unsigned board;
static int init(void) { ++opens; return 0; }
static int close_nv(void) { ++closes; return 0; }
static int gpu(unsigned index, void **out) { assert(index == 0); *out = &board; return 0; }
static int version(char *out, unsigned n) { snprintf(out, n, "620.73.04"); return 0; }
static int speed(void *g, unsigned *n) { assert(g == &board); *n = 0; return 0; }
static int fans(void *g, unsigned *n) { assert(g == &board); *n = board == 1 ? 3 : 0; return 0; }
static int fan(void *g, unsigned i, unsigned *n) { assert(g == &board && i < 3); *n = 50 + i; return i == 2 ? 3 : 0; }
static int rpm(void *g, unsigned *v) {
    assert(g == &board && v[0] == (12 | 1 << 24)); v[2] = v[1] == 2 ? 1900 : 0;
    return v[1] == 1 ? 3 : 0;
}
static int util(void *g, unsigned *v) { assert(g == &board); ++loads; v[0] = 0; v[1] = 35; return utilization_status; }
static int power(void *g, unsigned *v) { assert(g == &board); ++powers; *v = 0; return 3; }
static int pstate(void *g, int *v) { assert(g == &board); *v = 0; return 0; }
static int clock_info(void *g, int channel, unsigned *n) {
    assert(g == &board); *n = channel == 2 ? 7500 : 2040; return channel == 1 ? 4 : 0;
}
static int memory(void *g, unsigned long long *bytes) {
    assert(g == &board); bytes[0] = 8192ull << 20; bytes[2] = 1024ull << 20; return 0;
}
static int field(void *g, int n, void *ptr) {
    assert(g == &board && n == 1);
    unsigned *v = ptr;
    assert(v[0] == 82);
    v[6] = 1; v[7] = board == 1 ? 3 : 0; v[8] = 65;
    return 0;
}
static void *resolve(const char *s)
{
#define SYM(key,fn) if (!strcmp(s,"nvml" key)) return (void *)(fn)
    SYM("Init_v2", init);
    SYM("Shutdown", close_nv);
    SYM("SystemGetDriverVersion", version);
    SYM("DeviceGetHandleByIndex_v2", gpu);
    SYM("DeviceGetUtilizationRates", util);
    SYM("DeviceGetPowerUsage", power);
    SYM("DeviceGetPerformanceState", pstate);
    SYM("DeviceGetMemoryInfo", memory);
    SYM("DeviceGetFanSpeed", speed);
    if (board != 3) { SYM("DeviceGetNumFans", fans); }
    SYM("DeviceGetFanSpeed_v2", fan);
    SYM("DeviceGetFanSpeedRPM", rpm);
    SYM("DeviceGetFieldValues", field);
    SYM("DeviceGetClockInfo", clock_info);
    return NULL; /* including temperature */
#undef SYM
}

static void nvidia(void)
{
    ready_nv_sensors nv;
    ready_gpu_readings r;
    board = 1;
    assert(!ready_nv_open(&nv, resolve));
    ready_sensors_init(&r, nv.driver);
    ready_nv_read(&nv, &r, READY_GPU_ALL);
    assert(!strcmp(r.driver, "nvidia-620.73.04") && !isfinite(V(TEMPERATURE_C)));
    assert(V(FAN_COUNT) == 3 && V(FAN_RPM) == 0 && V(FAN_PERCENT) == 50);
    assert(!isfinite(r.data.values[READY_GPU_FAN_RPM+1]) && r.data.values[READY_GPU_FAN_PERCENT+1] == 51);
    assert(r.data.values[READY_GPU_FAN_RPM+2] == 1900 && !isfinite(r.data.values[READY_GPU_FAN_PERCENT+2]));
    assert(!isfinite(V(MEMORY_TEMPERATURE_C)) && !isfinite(V(POWER_W)) && powers == 1);
    assert(V(LOAD_PERCENT) == 0 && V(PERFORMANCE_STATE) == 0 && V(MEMORY_CONTROLLER_PERCENT) == 35);
    assert(V(MEMORY_CLOCK_MHZ) == 7500 && !isfinite(V(SHADER_CLOCK_MHZ)));
    assert(V(VRAM_USED_MIB) == 1024 && V(VRAM_TOTAL_MIB) == 8192 && !isfinite(V(VRAM_RESERVED_MIB)));
    uint64_t supported = r.data.supported;
    ready_sensors_begin_title(&r);
    assert(!isfinite(V(LOAD_PERCENT)) && r.data.queries == 0 && r.data.supported == supported);
    uint64_t requested = B(LOAD_PERCENT) | B(POWER_W);
    ready_nv_read(&nv, &r, ready_sensors_dynamic(&r, requested));
    assert(loads == 2 && powers == 1 && r.data.queries == 1);
    utilization_status = 10; /* transient timeout */
    ready_nv_read(&nv, &r, requested & r.data.supported);
    assert(r.data.supported == supported && (r.data.retry & B(LOAD_PERCENT)) && !isfinite(V(LOAD_PERCENT)));
    utilization_status = 0;
    ready_nv_read(&nv, &r, B(LOAD_PERCENT));
    assert(!(r.data.retry & B(LOAD_PERCENT)) && V(LOAD_PERCENT) == 0);
    ready_sensors_select(&r, 0);
    assert(!isfinite(V(LOAD_PERCENT)));
    utilization_status = 15; /* lost GPU */
    ready_nv_read(&nv, &r, READY_GPU_ALL);
    assert(nv.stopped && !r.data.valid && !r.data.supported && powers == 1);
    ready_nv_close(&nv);
    utilization_status = 0;
    board = 2; /* same vendor, no fans, valid memory temperature */
    assert(!ready_nv_open(&nv, resolve));
    ready_sensors_init(&r, nv.driver);
    ready_nv_read(&nv, &r, READY_GPU_ALL);
    assert(V(FAN_COUNT) == 0 && !isfinite(V(FAN_PERCENT)) && V(MEMORY_TEMPERATURE_C) == 65);
    ready_nv_close(&nv);
    board = 3; /* legacy aggregate fan with no enumeration */
    assert(!ready_nv_open(&nv, resolve));
    ready_sensors_init(&r, nv.driver);
    ready_nv_read(&nv, &r, READY_GPU_ALL);
    assert(V(FAN_COUNT) == 1 && V(FAN_PERCENT) == 0);
    ready_nv_close(&nv);
    assert(opens == 3 && closes == 3);
}

static unsigned bw_reads, files_read;
static long read_amd(const char *path, char *out, size_t size)
{
    ++files_read;
    const char *name = strrchr(path, '/') + 1;
#define FILE_VALUE(key,value) if (!strcmp(name, key)) return snprintf(out, size, "%s", value)
    FILE_VALUE("osrelease", "6.17.1-ready\n");
    FILE_VALUE("gpu_busy_percent", "0\n");
    FILE_VALUE("mem_busy_percent", "72\n");
    FILE_VALUE("mem_info_gtt_used", "134217728\n");
    FILE_VALUE("mem_info_vram_total", "8589934592\n");
    FILE_VALUE("pp_dpm_sclk", "0: 90Mhz\n1: 1264Mhz *\n2: 1900Mhz\n");
    FILE_VALUE("current_link_speed", "16.0 GT/s PCIe\n");
    FILE_VALUE("current_link_width", "4\n");
    if (!strcmp(name, "pcie_bw")) { ++bw_reads; return snprintf(out, size, "4096 8192 256\n"); }
    if (board == 1) {
        FILE_VALUE("temp1_label", "edge\n");
        FILE_VALUE("temp2_label", "mem\n");
        FILE_VALUE("temp3_label", "junction\n");
        FILE_VALUE("temp1_input", "65000\n");
        FILE_VALUE("temp2_input", "71000\n");
        FILE_VALUE("temp3_input", "77000\n");
        FILE_VALUE("temp3_crit", "99000\n");
        FILE_VALUE("power1_average", "0\n");
        FILE_VALUE("power1_input", "124500000\n");
        FILE_VALUE("fan1_input", "0\n");
        FILE_VALUE("fan2_input", "955\n");
        FILE_VALUE("pwm1", "51\n");
        FILE_VALUE("in0_input", "1000oops\n");
    } else {
        FILE_VALUE("power1_input", "25000000\n");
        FILE_VALUE("temp1_label", "vrm\n");
        FILE_VALUE("temp1_input", "85000\n");
    }
#undef FILE_VALUE
    return -2;
}

static void amd(void)
{
    ready_amd_sensors state;
    ready_gpu_readings r;
    for (board = 1; board <= 3; ++board) {
        ready_amd_open(&state, read_amd, board == 3 ? "" : READY_AMDGPU_DEVICE "hwmon/hwmon21/");
        ready_sensors_init(&r, state.driver);
        ready_amd_read(&state, &r, READY_GPU_ALL);
        assert(!strcmp(r.driver, "amdgpu-6.17.1"));
        assert(V(LOAD_PERCENT) == 0 && V(GTT_USED_MIB) == 128 && !isfinite(V(GTT_TOTAL_MIB)));
        assert(V(CORE_CLOCK_MHZ) == 1264 && V(CORE_CLOCK_MAX_MHZ) == 1900);
        assert(V(PCIE_RX_MIB_S) == 1 && V(PCIE_TX_MIB_S) == 2);
        assert(V(PCIE_GENERATION) == 4 && V(PCIE_WIDTH) == 4);
        if (board == 1) {
            assert(V(TEMPERATURE_C) == 65 && V(HOTSPOT_C) == 77 && V(MEMORY_TEMPERATURE_C) == 71);
            assert(V(SLOWDOWN_C) == 99 && V(POWER_W) == 0 && V(POWER_INSTANT_W) == 124.5);
            assert(V(FAN_COUNT) == 2 && V(FAN_RPM) == 0 && V(FAN_PERCENT) == 20);
            assert(!isfinite(V(CORE_VOLTAGE_MV)));
        } else {
            assert(!isfinite(V(HOTSPOT_C)) && !isfinite(V(FAN_COUNT)) && !isfinite(V(TEMPERATURE_C)));
            if (board == 2) assert(V(POWER_W) == 25 && !isfinite(V(POWER_INSTANT_W)));
            if (board == 3) assert(!isfinite(V(POWER_W)));
        }
        ready_sensors_begin_title(&r);
        unsigned prior = files_read;
        ready_amd_read(&state, &r, ready_sensors_dynamic(&r, 0));
        assert(files_read == prior);
        ready_amd_read(&state, &r, ready_sensors_dynamic(&r, B(LOAD_PERCENT)));
        assert(files_read == prior + 1 && bw_reads == board);
    }
}

static void telemetry(void)
{
    _Static_assert(sizeof(ReadyTelemetryShared) == 340704, "do not change the v4 file size");
    _Static_assert(offsetof(ReadyTelemetryShared, frame_count) == 616, "do not move frame ring");
    char path[1024];
    snprintf(path, sizeof(path), "%s/ready-sensors-XXXXXX", getenv("TMPDIR") ?: "/tmp");
    int fd = mkstemp(path);
    assert(fd >= 0);
    close(fd);
    assert(ready_telemetry_create(path));
    ReadyTelemetryReader *reader = ready_telemetry_reader_open(path);
    ReadyTelemetryShared *t = ready_telemetry_writer_open(path);
    assert(reader && t && ready_sensors_wanted(t) == READY_GPU_ALL);
    ready_telemetry_set_sensor_mode(reader, 2);
    uint64_t wanted = ready_sensors_wanted(t), seen = 0, pending = 0;
    unsigned cursor = 0, delay = 0;
    for (int i = 0; i < 5; ++i) {
        uint64_t batch = ready_sensors_next(wanted, &pending, &cursor, &delay);
        assert(batch && !(batch & seen) && delay == 400);
        seen |= batch;
    }
    assert(seen == wanted && cursor == 0 && ready_sensors_next(0, &pending, &cursor, &delay) == 0);
    /* Four of the five were just asked for: an early turn each, 50 ms apart,
     * without the load that was there already. Then the usual sweep. */
    pending = wanted & ~(B(LOAD_PERCENT) | B(MEMORY_CONTROLLER_PERCENT));
    seen = 0;
    for (int i = 0; i < 4; ++i) {
        uint64_t batch = ready_sensors_next(wanted, &pending, &cursor, &delay);
        assert(batch && !(batch & seen) && !(batch & B(LOAD_PERCENT)) && delay == (i < 3 ? 50 : 400));
        seen |= batch;
    }
    assert(!pending && cursor == 0);
    assert(ready_sensors_next(wanted, &pending, &cursor, &delay) & B(LOAD_PERCENT) && delay == 400 && cursor == 1);
    /* What the card does not offer is not waited for. */
    pending = B(FAN_RPM);
    assert(ready_sensors_next(wanted, &pending, &cursor, &delay) & B(TEMPERATURE_C) && delay == 400);
    pending = B(FAN_RPM);
    assert(!ready_sensors_next(0, &pending, &cursor, &delay) && !pending && delay == 1000);
    ready_telemetry_request_sensors(reader, B(FAN_TARGET_RPM) | B(LOAD_PERCENT));
    ready_gpu_readings r;
    ready_sensors_init(&r, "probe");
    r.data.supported = r.data.valid = B(LOAD_PERCENT);
    V(LOAD_PERCENT) = 0;
    ready_sensors_publish(t, &r, 12345);
    ReadyTelemetryGPU gpu;
    assert(ready_telemetry_read_gpu(reader, &gpu) && gpu.updated_ns == 12345 && gpu.sensor[READY_GPU_LOAD_PERCENT] == 0);
    assert(gpu.block.supported == B(LOAD_PERCENT) && gpu.block.schema == READY_GPU_CATALOG_V1);
    assert(ready_sensors_wanted(t) == (B(FAN_TARGET_RPM) | B(LOAD_PERCENT)));
    ready_telemetry_request_sensors(reader, 0);
    assert(ready_sensors_wanted(t) == 0);
    ready_telemetry_writer_close(t);
    ready_telemetry_reader_close(reader);
    unlink(path);
}

int main(void)
{
    nvidia();
    amd();
    telemetry();
    puts("GPU sensor tests passed: partial NVML, three AMD layouts, scheduling, recovery and v4 ABI");
}
