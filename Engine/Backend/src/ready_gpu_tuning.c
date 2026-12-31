/* SPDX-License-Identifier: MIT
 * Card tuning: see ready_gpu_tuning.h and Docs/GPU_TUNING.md. */
#include "ready_gpu_tuning.h"
#include <stdatomic.h>
#include "ready_display_probe.h"
#include "ready_display_state.h"
#include "ready_gpu_led.h"
#include "ready_host_format.h"
#include "ReadyTelemetry.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern void *linux_elf_nvml_symbol(const char *name);

#define FAN_POINTS 16
#define OD_POINTS 16

enum { VENDOR_NONE, VENDOR_NVIDIA, VENDOR_AMD };
enum { FAN_AUTO, FAN_FIXED, FAN_CURVE };

typedef struct { int temperature, percent; } fan_point;
typedef struct { int index, mhz, mv; } od_point;

/* One request: the whole wanted state. Absent values mean "card default". */
typedef struct {
    int fan_mode, fan_percent;
    fan_point curve[FAN_POINTS];
    int curve_count;
    int power_percent;           /* of the default limit; 0 = default */
    int temperature_limit;       /* degrees C; 0 = default */
    int core_offset, memory_offset, core_max; /* NVIDIA, MHz; core_max 0 = no cap */
    bool overdrive;              /* AMD clock/voltage table */
    bool library_idle;           /* no game, firmware controls the stock card */
    int low_latency;             /* latency.mode: 0 off, 1 on, 2 ultra (read at game start) */
    od_point sclk[OD_POINTS], mclk[OD_POINTS];
    int sclk_count, mclk_count;
    ready_gpu_led_request led;
} request;

typedef int (*nvml_set_u)(void *, unsigned);
static struct {
    int vendor;
    ReadyTelemetryShared *telemetry;
    uint64_t seen;
    bool have_request, dirty;
    request want;
    char capabilities[READY_TELEMETRY_TEXT];
    char status[READY_TELEMETRY_TEXT];

    /* Fans */
    unsigned fans, fan_min, fan_max;
    bool fan_control, fan_manual;
    int fan_set;                 /* last percent written, -1 none */
    double fan_temperature;      /* curve input with hysteresis */
    double emergency_c;          /* full speed from here, whatever the request */

    /* Power and temperature */
    bool power_control;
    double power_default, power_min, power_max; /* watts */
    double power_set;
    bool temperature_control;
    int temperature_default, temperature_min, temperature_max, temperature_set;

    /* NVIDIA clocks */
    bool offsets_v2, offsets_legacy;
    int core_offset_min, core_offset_max, memory_offset_min, memory_offset_max;
    int core_offset_set, memory_offset_set;
    bool lock_control;
    unsigned clock_floor, clock_ceiling;
    int core_max_set;

    /* AMD OverDrive */
    bool od_available, od_set;
    od_point od_sclk[OD_POINTS], od_mclk[OD_POINTS];
    int od_sclk_count, od_mclk_count;
    int od_sclk_min, od_sclk_max, od_mclk_min, od_mclk_max, od_mv_min, od_mv_max;

    /* NVML */
    void *gpu;
    int (*get_threshold)(void *, int, unsigned *);
    int (*set_threshold)(void *, int, int *);
    int (*num_fans)(void *, unsigned *);
    int (*fan_min_max)(void *, unsigned *, unsigned *);
    int (*set_fan)(void *, unsigned, unsigned);
    int (*set_fan_default)(void *, unsigned);
    int (*set_fan_policy)(void *, unsigned, unsigned);
    int (*power_constraints)(void *, unsigned *, unsigned *);
    int (*power_default_limit)(void *, unsigned *);
    nvml_set_u set_power;
    int (*get_offsets)(void *, void *);
    int (*set_offsets)(void *, void *);
    int (*gpc_range)(void *, int *, int *);
    int (*mem_range)(void *, int *, int *);
    int (*set_gpc)(void *, int);
    int (*set_mem)(void *, int);
    int (*set_locked)(void *, unsigned, unsigned);
    int (*reset_locked)(void *);
    int (*max_clock)(void *, int, unsigned *);
    int (*pstates)(void *, int *, unsigned);
    int (*pstate_clocks)(void *, int, int, unsigned *, unsigned *);
    const char *(*error_string)(int);

    /* amdgpu */
    char device_dir[96], hwmon[160];
} tuning = {.fan_set = -1, .fan_temperature = NAN};

/* --- text ------------------------------------------------------------------ */

static void append(char *buffer, const char *format, ...) __attribute__((format(printf, 2, 3)));
static void append(char *buffer, const char *format, ...)
{
    const size_t used = strlen(buffer);
    if (used + 1 >= READY_TELEMETRY_TEXT) return;
    va_list args;
    va_start(args, format);
    (void)ready_host_vsnprintf(buffer + used, READY_TELEMETRY_TEXT - used, format, args);
    va_end(args);
}

static const char *nvml_error(int status)
{
    static char text[32];
    if (tuning.error_string) {
        const char *s = tuning.error_string(status);
        if (s) return s;
    }
    ready_host_snprintf(text, sizeof(text), "NVML %d", status);
    return text;
}

static int clampi(int value, int low, int high) { return value < low ? low : value > high ? high : value; }

/* "40:30,60:45" into points sorted by the first number. */
static int parse_pairs(const char *text, fan_point *out, int capacity)
{
    int count = 0;
    for (const char *p = text; p && *p && count < capacity;) {
        char *end = NULL;
        const long a = strtol(p, &end, 10);
        if (end == p || *end != ':') break;
        const char *q = end + 1;
        const long b = strtol(q, &end, 10);
        if (end == q) break;
        out[count++] = (fan_point){(int)a, (int)b};
        p = *end == ',' || *end == ';' ? end + 1 : NULL;
    }
    for (int i = 1; i < count; ++i)
        for (int j = i; j > 0 && out[j - 1].temperature > out[j].temperature; --j) {
            const fan_point t = out[j]; out[j] = out[j - 1]; out[j - 1] = t;
        }
    return count;
}

/* "0:852:800;1:991:900" (level:MHz:mV). */
static int parse_od(const char *text, od_point *out, int capacity)
{
    int count = 0;
    for (const char *p = text; p && *p && count < capacity;) {
        char *end = NULL;
        long v[3];
        int n = 0;
        for (; n < 3; ++n) {
            v[n] = strtol(p, &end, 10);
            if (end == p) break;
            p = end;
            if (n < 2) { if (*p != ':') break; ++p; }
        }
        if (n < 2) break;
        out[count++] = (od_point){(int)v[0], (int)v[1], n == 3 ? (int)v[2] : 0};
        p = *p == ',' || *p == ';' ? p + 1 : NULL;
    }
    return count;
}

static void parse_request(const char *text, request *r)
{
    memset(r, 0, sizeof(*r));
    r->fan_mode = FAN_AUTO;
    ready_gpu_led_request_defaults(&r->led);
    char line[512];
    for (const char *p = text; p && *p;) {
        const char *nl = strchr(p, '\n');
        size_t n = nl ? (size_t)(nl - p) : strlen(p);
        if (n >= sizeof(line)) n = sizeof(line) - 1;
        memcpy(line, p, n);
        line[n] = 0;
        p = nl ? nl + 1 : NULL;
        char *eq = strchr(line, '=');
        if (!eq || line[0] == '#') continue;
        *eq = 0;
        const char *key = line, *value = eq + 1;
        const int number = (int)strtol(value, NULL, 10);
        if (!strcmp(key, "fan.mode")) r->fan_mode = !strcmp(value, "fixed") ? FAN_FIXED : !strcmp(value, "curve") ? FAN_CURVE : FAN_AUTO;
        else if (!strcmp(key, "fan.percent")) r->fan_percent = clampi(number, 0, 100);
        else if (!strcmp(key, "fan.curve")) r->curve_count = parse_pairs(value, r->curve, FAN_POINTS);
        else if (!strcmp(key, "power.percent")) r->power_percent = number > 0 ? clampi(number, 10, 300) : 0;
        else if (!strcmp(key, "temperature.limit")) r->temperature_limit = number > 0 ? number : 0;
        else if (!strcmp(key, "clock.core_offset")) r->core_offset = number;
        else if (!strcmp(key, "clock.memory_offset")) r->memory_offset = number;
        else if (!strcmp(key, "clock.core_max")) r->core_max = number > 0 ? number : 0;
        else if (!strcmp(key, "amd.overdrive")) r->overdrive = number != 0;
        else if (!strcmp(key, "library.idle")) r->library_idle = number != 0;
        else if (!strcmp(key, "latency.mode")) r->low_latency = !strcmp(value, "ultra") ? 2 : !strcmp(value, "on") ? 1 : 0;
        else if (!strcmp(key, "amd.sclk")) r->sclk_count = parse_od(value, r->sclk, OD_POINTS);
        else if (!strcmp(key, "amd.mclk")) r->mclk_count = parse_od(value, r->mclk, OD_POINTS);
        else (void)ready_gpu_led_parse(&r->led, key, value);
    }
}

/* --- fans ------------------------------------------------------------------ */

static int curve_percent(const request *r, double temperature)
{
    if (r->curve_count <= 0 || isnan(temperature)) return -1;
    const fan_point *c = r->curve;
    if (temperature <= c[0].temperature) return c[0].percent;
    for (int i = 1; i < r->curve_count; ++i)
        if (temperature <= c[i].temperature) {
            const double span = c[i].temperature - c[i - 1].temperature;
            const double f = span > 0 ? (temperature - c[i - 1].temperature) / span : 1.0;
            return (int)lround(c[i - 1].percent + f * (c[i].percent - c[i - 1].percent));
        }
    return c[r->curve_count - 1].percent;
}

/* Never let a manual setting cook the card: from ten degrees under the
 * emergency point the speed ramps to 100%, whatever the profile says. */
static int floor_percent(double temperature)
{
    if (isnan(temperature)) return 0;
    const double start = tuning.emergency_c - 10.0;
    if (temperature <= start) return 0;
    if (temperature >= tuning.emergency_c) return 100;
    return (int)ceil((temperature - start) * 10.0);
}

static bool fan_write(int percent)
{
    if (tuning.vendor == VENDOR_NVIDIA) {
        bool ok = true;
        for (unsigned i = 0; i < tuning.fans; ++i) {
            int s = tuning.set_fan(tuning.gpu, i, (unsigned)percent);
            if (s != 0 && tuning.set_fan_policy) {
                (void)tuning.set_fan_policy(tuning.gpu, i, 1); /* NVML_FAN_POLICY_MANUAL */
                s = tuning.set_fan(tuning.gpu, i, (unsigned)percent);
            }
            if (s != 0) {
                ok = false;
                fprintf(stderr, "READY_GPU_TUNING fan%u=%d%% failed: %s\n", i, percent, nvml_error(s));
            }
        }
        return ok;
    }
    char path[200], value[16];
    if (!tuning.fan_manual) {
        ready_host_snprintf(path, sizeof(path), "%spwm1_enable", tuning.hwmon);
        if (ready_linux_sysfs_write(path, "1") < 0) return false;
    }
    ready_host_snprintf(path, sizeof(path), "%spwm1", tuning.hwmon);
    ready_host_snprintf(value, sizeof(value), "%d", (percent * 255 + 50) / 100);
    return ready_linux_sysfs_write(path, value) > 0;
}

static void fan_automatic(void)
{
    if (!tuning.fan_manual) return;
    if (tuning.vendor == VENDOR_NVIDIA) {
        for (unsigned i = 0; i < tuning.fans; ++i) {
            const int s = tuning.set_fan_default ? tuning.set_fan_default(tuning.gpu, i) : -1;
            if (s != 0 && tuning.set_fan_policy) (void)tuning.set_fan_policy(tuning.gpu, i, 0);
        }
    } else {
        char path[200];
        ready_host_snprintf(path, sizeof(path), "%spwm1_enable", tuning.hwmon);
        (void)ready_linux_sysfs_write(path, "2");
    }
    tuning.fan_manual = false;
    tuning.fan_set = -1;
}

static void fan_step(double temperature)
{
    if (!tuning.fan_control) return;
    const request *r = &tuning.want;
    int target = -1;
    if (r->fan_mode == FAN_FIXED) target = r->fan_percent;
    else if (r->fan_mode == FAN_CURVE) {
        /* Hysteresis: follow rises at once, falls only past 3 degrees. */
        if (isnan(tuning.fan_temperature) || temperature >= tuning.fan_temperature || temperature <= tuning.fan_temperature - 3.0)
            tuning.fan_temperature = temperature;
        target = curve_percent(r, tuning.fan_temperature);
    }
    const int floor = floor_percent(temperature);
    if (target < 0) {
        /* Automatic: the firmware's own curve, unless the card runs hot. */
        if (floor <= 0 || isnan(temperature) || temperature < tuning.emergency_c) { fan_automatic(); return; }
        target = 100;
    }
    if (target < floor) target = floor;
    target = clampi(target, (int)tuning.fan_min, (int)tuning.fan_max);
    if (target == tuning.fan_set) return;
    if (fan_write(target)) {
        tuning.fan_manual = true;
        tuning.fan_set = target;
    }
}

/* --- capabilities ---------------------------------------------------------- */

static void nvidia_capabilities(void)
{
    char *c = tuning.capabilities;
    c[0] = 0;
    append(c, "vendor=nvidia\n");
    unsigned fans = 0;
    if (tuning.num_fans && tuning.num_fans(tuning.gpu, &fans) == 0) tuning.fans = fans > 8 ? 8 : fans;
    unsigned lo = 0, hi = 100;
    if (tuning.fan_min_max && tuning.fan_min_max(tuning.gpu, &lo, &hi) == 0 && hi >= lo) {
        tuning.fan_min = lo;
        tuning.fan_max = hi ? hi : 100;
    } else {
        tuning.fan_min = 0;
        tuning.fan_max = 100;
    }
    tuning.fan_control = tuning.fans && tuning.set_fan;
    append(c, "fan.count=%u\nfan.control=%d\nfan.min=%u\nfan.max=%u\n", tuning.fans, tuning.fan_control, tuning.fan_min,
           tuning.fan_max);

    unsigned slowdown = 0, shutdown = 0;
    if (tuning.get_threshold) {
        (void)tuning.get_threshold(tuning.gpu, 1, &slowdown);
        (void)tuning.get_threshold(tuning.gpu, 0, &shutdown);
    }
    tuning.emergency_c = slowdown ? slowdown - 3.0 : 85.0;
    if (slowdown) append(c, "temperature.slowdown=%u\n", slowdown);
    if (shutdown) append(c, "temperature.shutdown=%u\n", shutdown);
    append(c, "fan.emergency=%.0f\n", tuning.emergency_c);

    unsigned acoustic_min = 0, acoustic = 0, acoustic_max = 0;
    if (tuning.get_threshold && tuning.set_threshold && tuning.get_threshold(tuning.gpu, 5, &acoustic) == 0 && acoustic &&
        tuning.get_threshold(tuning.gpu, 4, &acoustic_min) == 0 && tuning.get_threshold(tuning.gpu, 6, &acoustic_max) == 0 &&
        acoustic_max > acoustic_min) {
        tuning.temperature_control = true;
        tuning.temperature_default = (int)acoustic;
        tuning.temperature_min = (int)acoustic_min;
        tuning.temperature_max = (int)acoustic_max;
        append(c, "temperature.control=1\ntemperature.default=%u\ntemperature.min=%u\ntemperature.max=%u\n", acoustic,
               acoustic_min, acoustic_max);
    } else append(c, "temperature.control=0\n");

    unsigned pmin = 0, pmax = 0, pdef = 0;
    if (tuning.set_power && tuning.power_constraints && tuning.power_default_limit &&
        tuning.power_constraints(tuning.gpu, &pmin, &pmax) == 0 && tuning.power_default_limit(tuning.gpu, &pdef) == 0 &&
        pmax > pmin && pdef) {
        tuning.power_control = true;
        tuning.power_default = pdef / 1000.0;
        tuning.power_min = pmin / 1000.0;
        tuning.power_max = pmax / 1000.0;
        append(c, "power.control=1\npower.default=%.0f\npower.min=%.0f\npower.max=%.0f\n", tuning.power_default,
               tuning.power_min, tuning.power_max);
    } else append(c, "power.control=0\n");

    /* Clock offsets of P0: nvmlClockOffset_v1_t, or the older GPC/MEM calls. */
    struct { unsigned version; int type, pstate, offset, min, max; } info = {24u | 1u << 24, 0, 0, 0, 0, 0};
    if (tuning.get_offsets && tuning.set_offsets && tuning.get_offsets(tuning.gpu, &info) == 0 && info.max > info.min) {
        tuning.offsets_v2 = true;
        tuning.core_offset_min = info.min;
        tuning.core_offset_max = info.max;
        tuning.core_offset_set = info.offset;
        info = (__typeof__(info)){24u | 1u << 24, 2, 0, 0, 0, 0};
        if (tuning.get_offsets(tuning.gpu, &info) == 0) {
            tuning.memory_offset_min = info.min;
            tuning.memory_offset_max = info.max;
            tuning.memory_offset_set = info.offset;
        }
    } else if (tuning.gpc_range && tuning.set_gpc &&
               tuning.gpc_range(tuning.gpu, &tuning.core_offset_min, &tuning.core_offset_max) == 0 &&
               tuning.core_offset_max > tuning.core_offset_min) {
        tuning.offsets_legacy = true;
        if (tuning.mem_range) (void)tuning.mem_range(tuning.gpu, &tuning.memory_offset_min, &tuning.memory_offset_max);
    }
    if (tuning.offsets_v2 || tuning.offsets_legacy)
        append(c, "clock.offset=1\nclock.core_offset.min=%d\nclock.core_offset.max=%d\nclock.memory_offset.min=%d\n"
               "clock.memory_offset.max=%d\n", tuning.core_offset_min, tuning.core_offset_max, tuning.memory_offset_min,
               tuning.memory_offset_max);
    else append(c, "clock.offset=0\n");

    /* Clock ceiling: the range of every P-state's graphics clock. */
    unsigned floor = 0, ceiling = 0;
    if (tuning.max_clock) (void)tuning.max_clock(tuning.gpu, 0, &ceiling);
    if (tuning.pstates && tuning.pstate_clocks) {
        int states[16];
        for (int i = 0; i < 16; ++i) states[i] = 32;
        if (tuning.pstates(tuning.gpu, states, 16) == 0)
            for (int i = 0; i < 16 && states[i] != 32; ++i) {
                unsigned lo2 = 0, hi2 = 0;
                if (tuning.pstate_clocks(tuning.gpu, 0, states[i], &lo2, &hi2) != 0) continue;
                if (lo2 && (!floor || lo2 < floor)) floor = lo2;
                if (hi2 > ceiling) ceiling = hi2;
            }
    }
    tuning.clock_floor = floor ? floor : 300;
    tuning.clock_ceiling = ceiling;
    tuning.lock_control = tuning.set_locked && tuning.reset_locked && ceiling > tuning.clock_floor;
    append(c, "clock.core_max.control=%d\nclock.core_max.min=%u\nclock.core_max.max=%u\n", tuning.lock_control,
           tuning.clock_floor, ceiling);
    append(c, "curve=offset\n");
}

static long sysfs_long(const char *path, long fallback)
{
    char text[64];
    if (ready_linux_sysfs_read(path, text, sizeof(text)) <= 0) return fallback;
    char *end = NULL;
    const long v = strtol(text, &end, 10);
    return end != text ? v : fallback;
}

static long hwmon_long(const char *name, long fallback)
{
    char path[200];
    ready_host_snprintf(path, sizeof(path), "%s%s", tuning.hwmon, name);
    return sysfs_long(path, fallback);
}

/* pp_od_clk_voltage: "OD_SCLK:\n0: 852Mhz 800mV\n...OD_RANGE:\nSCLK: 852MHz 2400MHz\n..." */
static void amd_read_od(void)
{
    char path[200], text[2048];
    ready_host_snprintf(path, sizeof(path), "%spp_od_clk_voltage", tuning.device_dir);
    tuning.od_available = false;
    tuning.od_sclk_count = tuning.od_mclk_count = 0;
    if (ready_linux_sysfs_read(path, text, sizeof(text)) <= 0) return;
    int section = 0; /* 1 sclk, 2 mclk, 3 range */
    for (char *line = text; line && *line;) {
        char *next = strchr(line, '\n');
        if (next) *next++ = 0;
        while (*line == ' ') ++line;
        if (!strncmp(line, "OD_SCLK", 7)) section = 1;
        else if (!strncmp(line, "OD_MCLK", 7)) section = 2;
        else if (!strncmp(line, "OD_RANGE", 8)) section = 3;
        else if (section == 1 || section == 2) {
            char *end = NULL;
            const long index = strtol(line, &end, 10);
            if (end != line && *end == ':') {
                const long mhz = strtol(end + 1, &end, 10);
                while (*end && (*end < '0' || *end > '9')) ++end;
                const long mv = strtol(end, NULL, 10);
                od_point *table = section == 1 ? tuning.od_sclk : tuning.od_mclk;
                int *count = section == 1 ? &tuning.od_sclk_count : &tuning.od_mclk_count;
                if (*count < OD_POINTS) table[(*count)++] = (od_point){(int)index, (int)mhz, (int)mv};
            }
        } else if (section == 3) {
            char *colon = strchr(line, ':');
            if (!colon) { line = next; continue; }
            char *end = NULL;
            const long a = strtol(colon + 1, &end, 10);
            while (*end && (*end < '0' || *end > '9')) ++end;
            const long b = strtol(end, NULL, 10);
            if (!strncmp(line, "SCLK", 4)) { tuning.od_sclk_min = (int)a; tuning.od_sclk_max = (int)b; }
            else if (!strncmp(line, "MCLK", 4)) { tuning.od_mclk_min = (int)a; tuning.od_mclk_max = (int)b; }
            else if (!strncmp(line, "VDDC", 4)) { tuning.od_mv_min = (int)a; tuning.od_mv_max = (int)b; }
        }
        line = next;
    }
    tuning.od_available = tuning.od_sclk_count > 0 && tuning.od_sclk_max > 0;
}

static void amd_capabilities(void)
{
    char *c = tuning.capabilities;
    c[0] = 0;
    append(c, "vendor=amdgpu\n");
    const long enable = hwmon_long("pwm1_enable", -1);
    tuning.fans = enable >= 0 ? 1 : 0;
    tuning.fan_min = 0;
    tuning.fan_max = 100;
    tuning.fan_control = enable >= 0;
    append(c, "fan.count=%u\nfan.control=%d\nfan.min=0\nfan.max=100\n", tuning.fans, tuning.fan_control);
    const long crit = hwmon_long("temp1_crit", 0), hot = hwmon_long("temp2_crit", 0), emergency = hwmon_long("temp2_emergency", 0);
    tuning.emergency_c = crit > 0 ? crit / 1000.0 - 3.0 : 85.0;
    if (crit > 0) append(c, "temperature.slowdown=%ld\n", crit / 1000);
    if (emergency > 0) append(c, "temperature.shutdown=%ld\n", emergency / 1000);
    if (hot > 0) append(c, "temperature.junction_slowdown=%ld\n", hot / 1000);
    append(c, "fan.emergency=%.0f\n", tuning.emergency_c);
    /* amdgpu has no writable temperature target on these cards. */
    tuning.temperature_control = false;
    append(c, "temperature.control=0\n");

    const long cap = hwmon_long("power1_cap", -1), cap_min = hwmon_long("power1_cap_min", -1),
               cap_max = hwmon_long("power1_cap_max", -1), cap_default = hwmon_long("power1_cap_default", cap);
    if (cap > 0 && cap_max > 0 && cap_max > cap_min) {
        tuning.power_control = true;
        tuning.power_default = cap_default / 1e6;
        tuning.power_min = (cap_min > 0 ? cap_min : 0) / 1e6;
        tuning.power_max = cap_max / 1e6;
        append(c, "power.control=1\npower.default=%.0f\npower.min=%.0f\npower.max=%.0f\n", tuning.power_default,
               tuning.power_min, tuning.power_max);
    } else append(c, "power.control=0\n");

    append(c, "clock.offset=0\nclock.core_max.control=0\n");
    amd_read_od();
    if (tuning.od_available) {
        append(c, "curve=points\namd.overdrive=1\namd.sclk.range=%d:%d\namd.mclk.range=%d:%d\namd.voltage.range=%d:%d\n",
               tuning.od_sclk_min, tuning.od_sclk_max, tuning.od_mclk_min, tuning.od_mclk_max, tuning.od_mv_min,
               tuning.od_mv_max);
        append(c, "amd.sclk=");
        for (int i = 0; i < tuning.od_sclk_count; ++i)
            append(c, "%s%d:%d:%d", i ? ";" : "", tuning.od_sclk[i].index, tuning.od_sclk[i].mhz, tuning.od_sclk[i].mv);
        append(c, "\namd.mclk=");
        for (int i = 0; i < tuning.od_mclk_count; ++i)
            append(c, "%s%d:%d:%d", i ? ";" : "", tuning.od_mclk[i].index, tuning.od_mclk[i].mhz, tuning.od_mclk[i].mv);
        append(c, "\n");
    } else {
        /* The table is there only when amdgpu booted with OverDrive. */
        char path[200], probe[16];
        ready_host_snprintf(path, sizeof(path), "%spp_dpm_sclk", tuning.device_dir);
        const bool dpm = ready_linux_sysfs_read(path, probe, sizeof(probe)) > 0;
        append(c, "curve=%s\namd.overdrive=0\n", dpm ? "restart" : "none");
    }
}

/* --- apply ----------------------------------------------------------------- */

static void status_line(const char *key, bool ok, const char *detail)
{
    append(tuning.status, "%s=%s%s%s\n", key, ok ? "ok" : "error", detail && *detail ? " " : "", detail ? detail : "");
}

static void apply_power(void)
{
    if (!tuning.power_control) {
        if (tuning.want.power_percent) status_line("power", false, "unsupported");
        return;
    }
    double watts = tuning.want.power_percent ? tuning.power_default * tuning.want.power_percent / 100.0 : tuning.power_default;
    if (watts < tuning.power_min) watts = tuning.power_min;
    if (watts > tuning.power_max) watts = tuning.power_max;
    if (!tuning.dirty && fabs(watts - tuning.power_set) < 0.5) return;
    char detail[64];
    bool ok;
    if (tuning.vendor == VENDOR_NVIDIA) {
        const int s = tuning.set_power(tuning.gpu, (unsigned)lround(watts * 1000.0));
        ok = s == 0;
        ready_host_snprintf(detail, sizeof(detail), ok ? "%.0fW" : "%.0fW %s", watts, ok ? "" : nvml_error(s));
    } else {
        char path[200], value[32];
        ready_host_snprintf(path, sizeof(path), "%spower1_cap", tuning.hwmon);
        ready_host_snprintf(value, sizeof(value), "%ld", (long)lround(watts * 1e6));
        const long r = ready_linux_sysfs_write(path, value);
        ok = r > 0;
        ready_host_snprintf(detail, sizeof(detail), ok ? "%.0fW" : "%.0fW errno %ld", watts, -r);
    }
    if (ok) tuning.power_set = watts;
    status_line("power", ok, detail);
}

static void apply_temperature(void)
{
    if (!tuning.temperature_control) {
        if (tuning.want.temperature_limit) status_line("temperature", false, "unsupported");
        return;
    }
    int t = tuning.want.temperature_limit ? tuning.want.temperature_limit : tuning.temperature_default;
    t = clampi(t, tuning.temperature_min, tuning.temperature_max);
    if (!tuning.dirty && t == tuning.temperature_set) return;
    const int s = tuning.set_threshold(tuning.gpu, 5, &t); /* NVML_TEMPERATURE_THRESHOLD_ACOUSTIC_CURR */
    char detail[64];
    ready_host_snprintf(detail, sizeof(detail), s == 0 ? "%dC" : "%dC %s", t, s == 0 ? "" : nvml_error(s));
    if (s == 0) tuning.temperature_set = t;
    status_line("temperature", s == 0, detail);
}

static int set_offset(int type, int mhz)
{
    if (tuning.offsets_v2) {
        struct { unsigned version; int type, pstate, offset, min, max; } info = {24u | 1u << 24, type, 0, mhz, 0, 0};
        return tuning.set_offsets(tuning.gpu, &info);
    }
    if (type == 0) return tuning.set_gpc(tuning.gpu, mhz);
    return tuning.set_mem ? tuning.set_mem(tuning.gpu, mhz) : -1;
}

static void apply_nvidia_clocks(void)
{
    const request *r = &tuning.want;
    char detail[96];
    if (tuning.offsets_v2 || tuning.offsets_legacy) {
        const int core = clampi(r->core_offset, tuning.core_offset_min, tuning.core_offset_max);
        if (tuning.dirty || core != tuning.core_offset_set) {
            const int s = set_offset(0, core);
            if (s == 0) tuning.core_offset_set = core;
            ready_host_snprintf(detail, sizeof(detail), s == 0 ? "%+dMHz" : "%+dMHz %s", core, s == 0 ? "" : nvml_error(s));
            status_line("clock.core_offset", s == 0, detail);
        }
        if (tuning.memory_offset_max > tuning.memory_offset_min) {
            const int memory = clampi(r->memory_offset, tuning.memory_offset_min, tuning.memory_offset_max);
            if (tuning.dirty || memory != tuning.memory_offset_set) {
                const int s = set_offset(2, memory);
                if (s == 0) tuning.memory_offset_set = memory;
                ready_host_snprintf(detail, sizeof(detail), s == 0 ? "%+dMHz" : "%+dMHz %s", memory, s == 0 ? "" : nvml_error(s));
                status_line("clock.memory_offset", s == 0, detail);
            }
        }
    } else if (r->core_offset || r->memory_offset) status_line("clock.offset", false, "unsupported");

    if (tuning.lock_control) {
        const int cap = r->core_max ? clampi(r->core_max, (int)tuning.clock_floor, (int)tuning.clock_ceiling) : 0;
        if (tuning.dirty || cap != tuning.core_max_set) {
            const int s = cap ? tuning.set_locked(tuning.gpu, tuning.clock_floor, (unsigned)cap) : tuning.reset_locked(tuning.gpu);
            if (s == 0) tuning.core_max_set = cap;
            ready_host_snprintf(detail, sizeof(detail), s == 0 ? "%dMHz" : "%dMHz %s", cap, s == 0 ? "" : nvml_error(s));
            status_line("clock.core_max", s == 0, detail);
        }
    } else if (r->core_max) status_line("clock.core_max", false, "unsupported");
}

static long od_write(const char *command)
{
    char path[200];
    ready_host_snprintf(path, sizeof(path), "%spp_od_clk_voltage", tuning.device_dir);
    return ready_linux_sysfs_write(path, command);
}

static void apply_amd_curve(void)
{
    const request *r = &tuning.want;
    const bool wanted = r->overdrive && (r->sclk_count || r->mclk_count);
    if (wanted && !tuning.od_available) { status_line("amd.overdrive", false, "restart"); return; }
    if (!tuning.od_available) return;
    if (!wanted) {
        if (!tuning.od_set && !tuning.dirty) return;
        const long a = od_write("r"), b = od_write("c");
        tuning.od_set = false;
        status_line("amd.overdrive", a > 0 && b > 0, "default");
        amd_read_od();
        return;
    }
    char command[64], detail[96];
    long failed = 0;
    int written = 0;
    for (int pass = 0; pass < 2; ++pass) {
        const od_point *points = pass ? r->mclk : r->sclk;
        const int count = pass ? r->mclk_count : r->sclk_count;
        for (int i = 0; i < count; ++i) {
            const od_point *p = &points[i];
            const int mv = clampi(p->mv, tuning.od_mv_min, tuning.od_mv_max);
            const int mhz = pass ? clampi(p->mhz, tuning.od_mclk_min, tuning.od_mclk_max)
                                 : clampi(p->mhz, tuning.od_sclk_min, tuning.od_sclk_max);
            ready_host_snprintf(command, sizeof(command), "%c %d %d %d", pass ? 'm' : 's', p->index, mhz, mv);
            const long w = od_write(command);
            if (w <= 0 && !failed) failed = w ? w : -1;
            else ++written;
        }
    }
    const long commit = od_write("c");
    tuning.od_set = true;
    ready_host_snprintf(detail, sizeof(detail), "points=%d write=%ld commit=%ld", written, failed, commit);
    status_line("amd.overdrive", !failed && commit > 0, detail);
    amd_read_od();
}

static void apply_request(void)
{
    tuning.status[0] = 0;
    apply_power();
    apply_temperature();
    if (tuning.vendor == VENDOR_NVIDIA) apply_nvidia_clocks();
    else apply_amd_curve();
    if (tuning.want.fan_mode != FAN_AUTO && !tuning.fan_control) status_line("fan", false, "unsupported");
    else if (tuning.want.fan_mode == FAN_CURVE && tuning.want.curve_count < 1) status_line("fan", false, "empty curve");
    else status_line("fan", true, tuning.want.fan_mode == FAN_FIXED ? "fixed" : tuning.want.fan_mode == FAN_CURVE ? "curve" : "auto");
    char detail[160] = {0};
    const bool led = ready_gpu_led_apply(&tuning.want.led, tuning.dirty, detail, sizeof(detail));
    if (detail[0]) status_line("led", led, detail);
    tuning.dirty = false;
    if (tuning.telemetry) ready_telemetry_publish_status(tuning.telemetry, tuning.seen, tuning.status);
    fprintf(stderr, "READY_GPU_TUNING applied request=%llu\n%s", (unsigned long long)tuning.seen, tuning.status);
}

/* --- entry points ---------------------------------------------------------- */

static void start_common(void)
{
    tuning.telemetry = ready_telemetry_shared();
    tuning.seen = 0;
    tuning.have_request = false;
    tuning.dirty = true;      /* the first request also clears whatever a crashed session left */
    tuning.fan_set = -1;
    tuning.fan_manual = false;
    tuning.fan_temperature = NAN;
    tuning.power_set = NAN;
    tuning.temperature_set = 0;
    tuning.core_max_set = -1;
    char led[512] = {0};
    ready_gpu_led_probe(led, sizeof(led));
    append(tuning.capabilities, "%s", led);
    fprintf(stderr, "READY_GPU_TUNING capabilities:\n%s", tuning.capabilities);
    if (tuning.telemetry) ready_telemetry_publish_capabilities(tuning.telemetry, tuning.capabilities);
}

void ready_gpu_tuning_start_nvidia(void *nvml_device)
{
    if (!ready_telemetry_shared() || !nvml_device) return;
    memset(&tuning, 0, sizeof(tuning));
    tuning.vendor = VENDOR_NVIDIA;
    tuning.gpu = nvml_device;
#define SYM(field, name) tuning.field = (__typeof__(tuning.field))linux_elf_nvml_symbol(name)
    SYM(get_threshold, "nvmlDeviceGetTemperatureThreshold");
    SYM(set_threshold, "nvmlDeviceSetTemperatureThreshold");
    SYM(num_fans, "nvmlDeviceGetNumFans");
    SYM(fan_min_max, "nvmlDeviceGetMinMaxFanSpeed");
    SYM(set_fan, "nvmlDeviceSetFanSpeed_v2");
    SYM(set_fan_default, "nvmlDeviceSetDefaultFanSpeed_v2");
    SYM(set_fan_policy, "nvmlDeviceSetFanControlPolicy");
    SYM(power_constraints, "nvmlDeviceGetPowerManagementLimitConstraints");
    SYM(power_default_limit, "nvmlDeviceGetPowerManagementDefaultLimit");
    SYM(set_power, "nvmlDeviceSetPowerManagementLimit");
    SYM(get_offsets, "nvmlDeviceGetClockOffsets");
    SYM(set_offsets, "nvmlDeviceSetClockOffsets");
    SYM(gpc_range, "nvmlDeviceGetGpcClkMinMaxVfOffset");
    SYM(mem_range, "nvmlDeviceGetMemClkMinMaxVfOffset");
    SYM(set_gpc, "nvmlDeviceSetGpcClkVfOffset");
    SYM(set_mem, "nvmlDeviceSetMemClkVfOffset");
    SYM(set_locked, "nvmlDeviceSetGpuLockedClocks");
    SYM(reset_locked, "nvmlDeviceResetGpuLockedClocks");
    SYM(max_clock, "nvmlDeviceGetMaxClockInfo");
    SYM(pstates, "nvmlDeviceGetSupportedPerformanceStates");
    SYM(pstate_clocks, "nvmlDeviceGetMinMaxClockOfPState");
    SYM(error_string, "nvmlErrorString");
#undef SYM
    nvidia_capabilities();
    ready_gpu_led_start(READY_GPU_LED_NVIDIA);
    ready_display_probe_start();
    ready_display_state_start();
    start_common();
}

void ready_gpu_tuning_start_amd(const char *device_dir, const char *hwmon_dir)
{
    if (!ready_telemetry_shared() || !device_dir || !hwmon_dir || !*hwmon_dir) return;
    memset(&tuning, 0, sizeof(tuning));
    tuning.vendor = VENDOR_AMD;
    ready_host_snprintf(tuning.device_dir, sizeof(tuning.device_dir), "%s", device_dir);
    ready_host_snprintf(tuning.hwmon, sizeof(tuning.hwmon), "%s", hwmon_dir);
    amd_capabilities();
    ready_gpu_led_start(READY_GPU_LED_AMD);
    ready_display_probe_start();
    ready_display_state_start();
    start_common();
}

/* Reflex Boost (VK_NV_low_latency2 lowLatencyBoost), asked by the present layer through the
 * exported ready_linux_gpu_low_latency_boost_v1: the GPU keeps its top clock even when it waits
 * for the CPU, as NVIDIA's driver does on Windows. NVIDIA: graphics clock locked at the ceiling
 * (or at the Performance menu's cap); AMD: power_dpm_force_performance_level=high. Applied on
 * the tuning tick; released when the game turns it off and when the session ends. */
static _Atomic int boost_wanted;
static int boost_applied;
__attribute__((visibility("default"))) void ready_linux_gpu_low_latency_boost_v1(int on);
__attribute__((visibility("default"))) void ready_linux_gpu_low_latency_boost_v1(int on) { atomic_store(&boost_wanted, on ? 1 : 0); }
static void boost_apply(int on)
{
    long result = -1;
    if (tuning.vendor == VENDOR_NVIDIA && tuning.lock_control) {
        const unsigned cap = tuning.core_max_set > 0 ? (unsigned)tuning.core_max_set : tuning.clock_ceiling;
        if (on) result = tuning.set_locked(tuning.gpu, cap, cap);
        else result = tuning.core_max_set > 0 ? tuning.set_locked(tuning.gpu, tuning.clock_floor, cap) : tuning.reset_locked(tuning.gpu);
    } else if (tuning.vendor == VENDOR_AMD && tuning.device_dir[0]) {
        char path[200];
        ready_host_snprintf(path, sizeof(path), "%spower_dpm_force_performance_level", tuning.device_dir);
        result = ready_linux_sysfs_write(path, on ? "high" : "manual");
    }
    boost_applied = on;
    fprintf(stderr, "READY_GPU_TUNING low_latency_boost=%d result=%ld\n", on, result);
}

bool ready_gpu_tuning_monitors_temperature(void)
{
    if (tuning.vendor == VENDOR_NONE || !tuning.telemetry || !tuning.fan_control) return false;
    /* A pending profile may need a fresh temperature on this very tick. */
    if (__atomic_load_n(&tuning.telemetry->tuning_sequence, __ATOMIC_ACQUIRE) != tuning.seen) return true;
    const request *r = &tuning.want;
    return !r->library_idle || r->fan_mode != FAN_AUTO || r->power_percent || r->temperature_limit ||
           r->core_offset || r->memory_offset || r->core_max || r->sclk_count || r->mclk_count || boost_applied;
}

void ready_gpu_tuning_tick(double temperature_c)
{
    if (tuning.vendor == VENDOR_NONE) return;
    const int boost = atomic_load(&boost_wanted);
    if (boost != boost_applied) boost_apply(boost);
    if (!tuning.telemetry) return;
    static char text[READY_TELEMETRY_TEXT];
    if (ready_telemetry_take_tuning(tuning.telemetry, &tuning.seen, text, sizeof(text))) {
        parse_request(text, &tuning.want);
        tuning.have_request = true;
        tuning.fan_temperature = NAN;
        apply_request();
    }
    if (!tuning.have_request) return;
    if (!ready_gpu_tuning_monitors_temperature()) {
        fan_automatic();
        return;
    }
    if (tuning.vendor == VENDOR_AMD && isnan(temperature_c)) {
        const long milli = hwmon_long("temp1_input", -1);
        temperature_c = milli >= 0 ? milli / 1000.0 : NAN;
    }
    /* A profile can arrive between checking for work and taking the
     * request. Never switch to a manual speed without a safety reading. */
    if (isnan(temperature_c)) fan_automatic();
    else fan_step(temperature_c);
}

void ready_gpu_tuning_restore(void)
{
    if (tuning.vendor == VENDOR_NONE) return;
    if (boost_applied) boost_apply(0);
    atomic_store(&boost_wanted, 0);
    if (tuning.have_request) {
        parse_request("", &tuning.want);
        tuning.dirty = false;
        tuning.status[0] = 0;
        if (tuning.power_control && !isnan(tuning.power_set) && fabs(tuning.power_set - tuning.power_default) >= 0.5) apply_power();
        if (tuning.temperature_control && tuning.temperature_set && tuning.temperature_set != tuning.temperature_default) apply_temperature();
        if (tuning.vendor == VENDOR_NVIDIA) {
            if (tuning.core_offset_set || tuning.memory_offset_set || tuning.core_max_set > 0) apply_nvidia_clocks();
        } else if (tuning.od_set) apply_amd_curve();
        fan_automatic();
        char detail[160] = {0};
        (void)ready_gpu_led_apply(&tuning.want.led, false, detail, sizeof(detail));
        fprintf(stderr, "READY_GPU_TUNING restored\n%s", tuning.status);
    }
    ready_display_probe_stop();
    ready_display_state_stop();
    ready_gpu_led_stop();
    tuning.vendor = VENDOR_NONE;
}

/* The profile's low latency mode for the game being started (latency.mode): 0 off, 1 on,
 * 2 ultra. The launcher asks before the game starts: the present layer and the D3D translators
 * take it from the environment (READY_LOW_LATENCY). */
__attribute__((visibility("default"))) int ready_linux_gpu_low_latency_v1(void);
int ready_linux_gpu_low_latency_v1(void)
{
    ReadyTelemetryShared *t = ready_telemetry_shared();
    if (!t) return 0;
    static char text[READY_TELEMETRY_TEXT];
    uint64_t seen = 0;
    if (!ready_telemetry_take_tuning(t, &seen, text, sizeof(text))) return 0;
    request r;
    parse_request(text, &r);
    return r.low_latency;
}

bool ready_gpu_tuning_wants_overdrive(void)
{
    ReadyTelemetryShared *t = ready_telemetry_shared();
    if (!t) return false;
    static char text[READY_TELEMETRY_TEXT];
    uint64_t seen = 0;
    if (!ready_telemetry_take_tuning(t, &seen, text, sizeof(text))) return false;
    request r;
    parse_request(text, &r);
    return r.overdrive;
}

/* Only change the generated defaults (Scripts/build_engine.py), including
 * older packages. In particular the current dcdebugmask suffix must not
 * turn the stock line into an unconditionally disabled OverDrive override. */
const char *ready_gpu_tuning_amd_cmdline(const char *profile)
{
#define AMD_PARAMETERS " amdgpu.runpm=0 amdgpu.aspm=0 amdgpu.pcie_gen_cap=0x70007 amdgpu.sched_hw_submission=8"
#define AMD_STOCK "amdgpu.ppfeaturemask=0xfff7bfff" AMD_PARAMETERS
#define AMD_DISPLAY " amdgpu.dcdebugmask=0x200000"
    if (profile && strcmp(profile, AMD_STOCK AMD_DISPLAY) && strcmp(profile, AMD_STOCK) &&
        strcmp(profile, AMD_STOCK " amdgpu.gttsize=1760")) return profile;
    return ready_gpu_tuning_wants_overdrive() ? "amdgpu.ppfeaturemask=0xfff7ffff" AMD_PARAMETERS AMD_DISPLAY
                                             : AMD_STOCK AMD_DISPLAY;
#undef AMD_DISPLAY
#undef AMD_STOCK
#undef AMD_PARAMETERS
}
