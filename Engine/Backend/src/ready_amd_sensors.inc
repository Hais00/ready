/* SPDX-License-Identifier: MIT
 * Stock amdgpu device attributes and hwmon, through Ready's own LKL.
 * Missing files, errors and non-numeric data are not measurements. */
static bool amd_absent(long status)
{
    /* Linux ENOENT, ENXIO, ENODEV, EINVAL, EOPNOTSUPP and EACCES. */
    return status == -2 || status == -6 || status == -19 || status == -22 || status == -95 || status == -13;
}

static long amd_text(const ready_amd_sensors *amd, ready_gpu_readings *r, bool hwmon,
                     const char *name, char *out, size_t size)
{
    *out = 0;
    if (hwmon && !amd->hwmon[0]) return -2;
    char path[256];
    int length = ready_host_snprintf(path, sizeof(path), "%s%s", hwmon ? amd->hwmon : READY_AMDGPU_DEVICE, name);
    if (length <= 0 || (size_t)length >= sizeof(path)) return -22;
    if (r) ++r->data.queries;
    long n = amd->read(path, out, size);
    if (n <= 0 || (size_t)n >= size) { *out = 0; return n > 0 ? -5 : n; }
    out[n] = 0;
    out[strcspn(out, "\r\n")] = 0;
    return n;
}

static double amd_number(const ready_amd_sensors *amd, ready_gpu_readings *r, bool hwmon,
                         const char *name, long *status)
{
    char text[96];
    *status = amd_text(amd, r, hwmon, name, text, sizeof(text));
    if (*status <= 0) return NAN;
    char *end;
    const double v = strtod(text, &end);
    if (end == text || !isfinite(v)) return NAN;
    end += strspn(end, " \t");
    return *end ? NAN : v;
}

static void amd_channel(char *buf, size_t capacity, const char *group, unsigned index, const char *attr)
{
    ready_host_snprintf(buf, capacity, "%s%u_%s", group, index, attr);
}

void ready_amd_open(ready_amd_sensors *amd, ready_sensor_file read, const char *hwmon)
{
    memset(amd, 0, sizeof(*amd));
    amd->read = read;
    if (hwmon) ready_host_snprintf(amd->hwmon, sizeof(amd->hwmon), "%s", hwmon);
    char text[96] = {0}, name[64];
    long n = read("/proc/sys/kernel/osrelease", text, sizeof(text));
    driver_name(amd->driver, "amdgpu", n > 0 ? text : NULL);
    /* Match labelled channels before using the documented unlabelled
     * amdgpu indices. Never label an unrelated sensor as a hotspot. */
    for (unsigned i = 1; i <= 3; ++i) {
        amd_channel(name, sizeof(name), "temp", i, "label");
        n = amd_text(amd, NULL, true, name, text, sizeof(text));
        if (n <= 0) {
            if (amd_absent(n) && !amd->temperature[i-1]) amd->temperature[i-1] = i;
        } else if (!strcasecmp(text, "edge") || !strcasecmp(text, "gpu")) amd->temperature[0] = i;
        else if (!strcasecmp(text, "junction") || !strcasecmp(text, "hotspot")) amd->temperature[1] = i;
        else if (!strcasecmp(text, "mem") || !strcasecmp(text, "memory") || !strcasecmp(text, "vram"))
            amd->temperature[2] = i;
    }
    for (unsigned i = 1; i <= 2; ++i) {
        amd_channel(name, sizeof(name), "freq", i, "label");
        n = amd_text(amd, NULL, true, name, text, sizeof(text));
        if (n <= 0 && amd_absent(n)) {
            if (i == 1 && !amd->core_clock) amd->core_clock = i;
            if (i == 2 && !amd->memory_clock) amd->memory_clock = i;
        } else if (!strcasecmp(text, "sclk") || !strcasecmp(text, "gfxclk") || !strcasecmp(text, "gfx"))
            amd->core_clock = i;
        else if (!strcasecmp(text, "mclk") || !strcasecmp(text, "memclk")) amd->memory_clock = i;
    }
}

static void amd_clocks(ready_amd_sensors *amd, ready_gpu_readings *r, uint64_t mask, bool mem)
{
    unsigned current = mem ? READY_GPU_MEMORY_CLOCK_MHZ : READY_GPU_CORE_CLOCK_MHZ;
    unsigned highest = mem ? READY_GPU_MEMORY_CLOCK_MAX_MHZ : READY_GPU_CORE_CLOCK_MAX_MHZ;
    bool *dpm_only = mem ? &amd->dpm_memory : &amd->dpm_core;
    unsigned index = mem ? amd->memory_clock : amd->core_clock;
    const bool live = (mask & READY_SENSOR(current)) != 0;
    const bool limit = (mask & READY_SENSOR(highest)) != 0;
    if (!live && !limit) return;
    double clock = NAN, maximum = NAN;
    char name[64], text[2048];
    long hz_status = -2, levels_status = -2;
    if (live && index && !*dpm_only) {
        amd_channel(name, sizeof(name), "freq", index, "input");
        clock = amd_number(amd, r, true, name, &hz_status) / 1e6;
        if (clock < 0) clock = NAN;
        if (amd_absent(hz_status)) *dpm_only = true;
    }
    if (limit || (live && !isfinite(clock))) {
        /* DPM is multi-line, unlike the usual scalar sysfs attributes. */
        ++r->data.queries;
        levels_status = amd->read(mem ? READY_AMDGPU_DEVICE "pp_dpm_mclk" : READY_AMDGPU_DEVICE "pp_dpm_sclk",
                                  text, sizeof(text));
        if (levels_status > 0 && (size_t)levels_status < sizeof(text)) {
            text[levels_status] = 0;
            char *line = text;
            while (line) {
                char *row = strsep(&line, "\n");
                const char *colon = strchr(row, ':');
                if (!colon) continue;
                char *end;
                double mhz = strtod(colon + 1, &end);
                if (end == colon + 1 || !isfinite(mhz) || mhz < 0) continue;
                end += strspn(end, " \t");
                if (strncasecmp(end, "mhz", 3)) continue;
                if (mhz > 0 && (!isfinite(maximum) || mhz > maximum)) maximum = mhz;
                if (!isfinite(clock) && strchr(end, '*')) clock = mhz;
            }
        }
    }
    if (live) record(r, current, clock, !amd_absent(hz_status) || !amd_absent(levels_status));
    if (limit) record(r, highest, maximum, !amd_absent(levels_status));
}

static void amd_temperature(ready_amd_sensors *amd, ready_gpu_readings *r, unsigned slot, unsigned index, const char *attr)
{
    if (!index) { record(r, slot, NAN, false); return; }
    char name[48];
    long status;
    amd_channel(name, sizeof(name), "temp", index, attr);
    double c = amd_number(amd, r, true, name, &status) / 1000.0;
    record(r, slot, c >= -50 && c <= 200 ? c : NAN, !amd_absent(status));
}

static void amd_link(ready_amd_sensors *amd, ready_gpu_readings *r, bool limit)
{
    char text[80];
    long status = amd_text(amd, r, false, limit ? "max_link_speed" : "current_link_speed", text, sizeof(text));
    double gen = NAN;
    if (status > 0) {
        char *end;
        double rate = strtod(text, &end);
        static const double rates[] = {2.5, 5, 8, 16, 32, 64, 128};
        if (end != text && strstr(end, "GT/s"))
            for (unsigned i = 0; i < sizeof(rates) / sizeof(*rates); ++i)
                if (fabs(rate - rates[i]) < 0.05) gen = i + 1;
    }
    record(r, limit ? READY_GPU_PCIE_GENERATION_MAX : READY_GPU_PCIE_GENERATION, gen, !amd_absent(status));
}

static void amd_bandwidth(ready_amd_sensors *amd, ready_gpu_readings *r)
{
    char text[128];
    long status = amd_text(amd, r, false, "pcie_bw", text, sizeof(text));
    double rx = NAN, tx = NAN;
    if (status > 0) {
        char *p = text;
        unsigned long long counters[3] = {0};
        unsigned n = 0;
        for (; n < 3; ++n) {
            p += strspn(p, " \t");
            if (*p < '0' || *p > '9') break;
            counters[n] = strtoull(p, &p, 10);
        }
        if (n == 3 && counters[2] && counters[2] <= 4096) {
            rx = (double)counters[0] * counters[2] / MIB;
            tx = (double)counters[1] * counters[2] / MIB;
        }
    }
    record(r, READY_GPU_PCIE_RX_MIB_S, rx, !amd_absent(status));
    record(r, READY_GPU_PCIE_TX_MIB_S, tx, !amd_absent(status));
}

void ready_amd_read(ready_amd_sensors *amd, ready_gpu_readings *r, uint64_t mask)
{
    amd_clocks(amd, r, mask, false);
    amd_clocks(amd, r, mask, true);
    if (NEED(TEMPERATURE_C)) amd_temperature(amd, r, READY_GPU_TEMPERATURE_C, amd->temperature[0], "input");
    if (NEED(HOTSPOT_C)) amd_temperature(amd, r, READY_GPU_HOTSPOT_C, amd->temperature[1], "input");
    if (NEED(MEMORY_TEMPERATURE_C)) amd_temperature(amd, r, READY_GPU_MEMORY_TEMPERATURE_C, amd->temperature[2], "input");
    if (NEED(SLOWDOWN_C)) amd_temperature(amd, r, READY_GPU_SLOWDOWN_C, amd->temperature[1], "crit");
    if (NEED(SHUTDOWN_C)) amd_temperature(amd, r, READY_GPU_SHUTDOWN_C, amd->temperature[1], "emergency");
    if (NEED(CORE_LIMIT_C)) amd_temperature(amd, r, READY_GPU_CORE_LIMIT_C, amd->temperature[0], "crit");
    if (NEED(MEMORY_LIMIT_C)) amd_temperature(amd, r, READY_GPU_MEMORY_LIMIT_C, amd->temperature[2], "crit");
#define AMD_VALUE(slot, hw, file, scale, check) if (NEED(slot)) { long status; \
        double v = amd_number(amd, r, hw, file, &status); \
        record(r, READY_GPU_##slot, (check) ? v / (scale) : NAN, !amd_absent(status)); }
    AMD_VALUE(LOAD_PERCENT, false, "gpu_busy_percent", 1, v >= 0 && v <= 100)
    AMD_VALUE(MEMORY_CONTROLLER_PERCENT, false, "mem_busy_percent", 1, v >= 0 && v <= 100)
    AMD_VALUE(VRAM_USED_MIB, false, "mem_info_vram_used", MIB, v >= 0)
    AMD_VALUE(VRAM_TOTAL_MIB, false, "mem_info_vram_total", MIB, v > 0)
    AMD_VALUE(GTT_USED_MIB, false, "mem_info_gtt_used", MIB, v >= 0)
    AMD_VALUE(GTT_TOTAL_MIB, false, "mem_info_gtt_total", MIB, v > 0)
    AMD_VALUE(VISIBLE_VRAM_USED_MIB, false, "mem_info_vis_vram_used", MIB, v >= 0)
    AMD_VALUE(VISIBLE_VRAM_TOTAL_MIB, false, "mem_info_vis_vram_total", MIB, v > 0)
    AMD_VALUE(PCIE_WIDTH, false, "current_link_width", 1, v > 0 && v <= 64)
    AMD_VALUE(PCIE_WIDTH_MAX, false, "max_link_width", 1, v > 0 && v <= 64)
    AMD_VALUE(CORE_VOLTAGE_MV, true, "in0_input", 1, v >= 0)
    AMD_VALUE(POWER_LIMIT_W, true, "power1_cap", 1e6, v > 0)
    AMD_VALUE(FAN_TARGET_RPM, true, "fan1_target", 1, v >= 0)
    if (NEED(POWER_W)) {
        long status = -2;
        double watts = amd->use_power_input ? NAN : amd_number(amd, r, true, "power1_average", &status);
        if (!isfinite(watts)) {
            if (amd_absent(status)) amd->use_power_input = true;
            watts = amd_number(amd, r, true, "power1_input", &status);
        }
        record(r, READY_GPU_POWER_W, watts >= 0 ? watts / 1e6 : NAN, !amd_absent(status));
    }
    if (!amd->use_power_input) {
        AMD_VALUE(POWER_INSTANT_W, true, "power1_input", 1e6, v >= 0)
    }
#undef AMD_VALUE
    unsigned fans = 0;
    for (unsigned i = 0; i < READY_TELEMETRY_FANS; ++i) {
        char name[40];
        long status;
        if (mask & (BIT(FAN_RPM) << i)) {
            amd_channel(name, sizeof(name), "fan", i + 1, "input");
            double rpm = amd_number(amd, r, true, name, &status);
            record(r, READY_GPU_FAN_RPM + i, rpm >= 0 ? rpm : NAN, !amd_absent(status));
        }
        if (mask & (BIT(FAN_PERCENT) << i)) {
            ready_host_snprintf(name, sizeof(name), "pwm%u", i + 1);
            double pwm = amd_number(amd, r, true, name, &status);
            record(r, READY_GPU_FAN_PERCENT + i, pwm >= 0 && pwm <= 255 ? pwm * 100.0 / 255.0 : NAN, !amd_absent(status));
        }
        if (r->data.supported & ((BIT(FAN_RPM) | BIT(FAN_PERCENT)) << i)) ++fans;
    }
    if (NEED(FAN_COUNT)) record(r, READY_GPU_FAN_COUNT, fans ? (double)fans : NAN, false);
    if (NEED(PCIE_GENERATION)) amd_link(amd, r, false);
    if (NEED(PCIE_GENERATION_MAX)) amd_link(amd, r, true);
    if (NEED(PCIE_RX_MIB_S) || NEED(PCIE_TX_MIB_S)) amd_bandwidth(amd, r);
}
