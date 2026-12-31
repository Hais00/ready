/* SPDX-License-Identifier: MIT
 * Public NVML device queries. See Docs/PERFORMANCE_OVERLAY.md. The ELF
 * driver resolves optional calls at runtime. The existence of a function
 * is not evidence that the actual board supplies a value. */
enum { nv_invalid = 2, nv_unsupported = 3, nv_denied = 4, nv_missing = 6, nv_no_function = 13, nv_lost = 15 };

static bool nv_permanent(int status)
{
    return status == nv_invalid || status == nv_unsupported || status == nv_denied ||
           status == nv_missing || status == nv_no_function;
}

static void nv_put(ready_nv_sensors *nv, ready_gpu_readings *r, unsigned slot, int status, double value)
{
    if (status == nv_lost) nv->stopped = true;
    record(r, slot, status == 0 ? value : NAN, !nv_permanent(status));
}

int ready_nv_open(ready_nv_sensors *nv, ready_sensor_resolve resolve)
{
    memset(nv, 0, sizeof(*nv));
    int (*init)(void) = (int (*)(void))resolve("nvmlInit_v2");
    int (*by_index)(unsigned, void **) = (int (*)(unsigned, void **))resolve("nvmlDeviceGetHandleByIndex_v2");
    int (*version)(char *, unsigned) = (int (*)(char *, unsigned))resolve("nvmlSystemGetDriverVersion");
    nv->shutdown = (int (*)(void))resolve("nvmlShutdown");
    if (!init || !by_index || !nv->shutdown) return nv_no_function;
    int status = init();
    if (status) return status;
    /* The Ready Linux kernel holds exactly one OpenPCI endpoint. */
    status = by_index(0, &nv->gpu);
    if (status || !nv->gpu) {
        nv->shutdown();
        nv->gpu = NULL;
        return status ? status : nv_missing;
    }
    char info[96] = {0};
    driver_name(nv->driver, "nvidia", version && !version(info, sizeof(info)) ? info : NULL);
#define LOAD(member, symbol) nv->member = (__typeof__(nv->member))resolve("nvmlDeviceGet" symbol)
    LOAD(clock, "ClockInfo");
    LOAD(max_clock, "MaxClockInfo");
    LOAD(temperature, "Temperature");
    LOAD(threshold, "TemperatureThreshold");
    LOAD(power, "PowerUsage");
    LOAD(power_limit, "EnforcedPowerLimit");
    LOAD(fan, "FanSpeed");
    LOAD(pcie_gen, "CurrPcieLinkGeneration");
    LOAD(pcie_width, "CurrPcieLinkWidth");
    LOAD(pcie_gen_max, "MaxPcieLinkGeneration");
    LOAD(pcie_width_max, "MaxPcieLinkWidth");
    LOAD(replay, "PcieReplayCounter");
    LOAD(pstate, "PerformanceState");
    LOAD(utilization, "UtilizationRates");
    LOAD(reasons, "CurrentClocksEventReasons");
    if (!nv->reasons) LOAD(reasons, "CurrentClocksThrottleReasons");
    LOAD(memory, "MemoryInfo");
    LOAD(memory_v2, "MemoryInfo_v2");
    LOAD(bar1, "BAR1MemoryInfo");
    LOAD(throughput, "PcieThroughput");
    LOAD(num_fans, "NumFans");
    LOAD(fan_v2, "FanSpeed_v2");
    LOAD(fan_target, "TargetFanSpeed");
    LOAD(fan_policy, "FanControlPolicy_v2");
    LOAD(fan_min_max, "MinMaxFanSpeed");
    LOAD(fan_rpm, "FanSpeedRPM");
    LOAD(encoder, "EncoderUtilization");
    LOAD(decoder, "DecoderUtilization");
    LOAD(energy, "TotalEnergyConsumption");
    LOAD(field, "FieldValues");
#undef LOAD
    return 0;
}

void ready_nv_close(ready_nv_sensors *nv)
{
    if (nv->gpu && nv->shutdown) nv->shutdown();
    nv->gpu = NULL;
}

static int nv_result(ready_nv_sensors *nv, ready_gpu_readings *r, int status)
{
    ++r->data.queries;
    if (status == nv_lost) nv->stopped = true;
    return status;
}

/* Every query checks its own return code. Stop touching the device after
 * GPU_IS_LOST, including on the remainder of an initial capability pass. */
#define NV_CALL(fn, ...) (nv->stopped ? nv_lost : !nv->fn ? nv_no_function : \
    nv_result(nv, r, nv->fn(nv->gpu, __VA_ARGS__)))

static void nv_memory(ready_nv_sensors *nv, ready_gpu_readings *r)
{
    struct {
        unsigned version;
        unsigned long long total, reserved, free, used;
    } mem = {0};
    _Static_assert(sizeof(mem) == 40, "NVML memory v2 ABI");
    mem.version = (unsigned)sizeof(mem) | (2u << 24);
    int status = NV_CALL(memory_v2, &mem);
    nv_put(nv, r, READY_GPU_VRAM_RESERVED_MIB, status,
           mem.total && mem.reserved <= mem.total ? mem.reserved / MIB : NAN);
    if (status && !nv->stopped && nv->memory) {
        if (nv_permanent(status)) nv->memory_v2 = NULL;
        unsigned long long legacy[3] = {0};
        status = NV_CALL(memory, legacy);
        mem.total = legacy[0]; mem.used = legacy[2];
    }
    nv_put(nv, r, READY_GPU_VRAM_TOTAL_MIB, status, mem.total ? mem.total / MIB : NAN);
    nv_put(nv, r, READY_GPU_VRAM_USED_MIB, status, mem.total && mem.used <= mem.total ? mem.used / MIB : NAN);
}

static void nv_memory_temperature(ready_nv_sensors *nv, ready_gpu_readings *r)
{
    /* NVML_FI_DEV_MEMORY_TEMP is only available on a subset of boards.
     * A successful batch can still contain an unsupported field. */
    struct {
        unsigned id, scope;
        long long time_us, latency_us;
        int type, result;
        union { unsigned u32; unsigned long long u64; double fp; } value;
    } sample = {.id = 82, .result = nv_unsupported};
    _Static_assert(sizeof(sample) == 40, "NVML field ABI");
    int status = NV_CALL(field, 1, &sample);
    if (!status) status = sample.result;
    double c = NAN;
    if (!status && sample.id == 82) {
        if (!sample.type) c = sample.value.fp;
        if (sample.type == 1) c = sample.value.u32;
        if (sample.type == 2 || sample.type == 3) c = (double)sample.value.u64;
    }
    nv_put(nv, r, READY_GPU_MEMORY_TEMPERATURE_C, status, c >= -50 && c <= 200 ? c : NAN);
}

static void nv_fans(ready_nv_sensors *nv, ready_gpu_readings *r, uint64_t mask)
{
    unsigned speed = 0;
    int legacy_status = nv_no_function;
    if (NEED(FAN_COUNT)) {
        unsigned count = 0;
        int status = NV_CALL(num_fans, &count);
        nv->legacy_fan = false;
        if (status && !nv->stopped && nv->fan) {
            legacy_status = NV_CALL(fan, &speed);
            if (!legacy_status) { count = 1; nv->legacy_fan = true; status = 0; }
        }
        nv->fans = status ? 0 : count;
        nv_put(nv, r, READY_GPU_FAN_COUNT, status, count);
    }
    for (unsigned i = 0; i < nv->fans && i < READY_TELEMETRY_FANS; ++i) {
        if (mask & (BIT(FAN_RPM) << i)) {
            unsigned rpm[3] = {(unsigned)sizeof(rpm) | (1u << 24), i, 0};
            int status = NV_CALL(fan_rpm, rpm);
            nv_put(nv, r, READY_GPU_FAN_RPM + i, status, rpm[2]);
        }
        if (mask & (BIT(FAN_PERCENT) << i)) {
            int status = nv->legacy_fan ? legacy_status : NV_CALL(fan_v2, i, &speed);
            if (i == 0 && status && nv->fan && !nv->stopped) status = NV_CALL(fan, &speed);
            nv_put(nv, r, READY_GPU_FAN_PERCENT + i, status, speed);
        }
        if (mask & (BIT(FAN_TARGET_PERCENT) << i)) {
            unsigned target = 0;
            int status = NV_CALL(fan_target, i, &target);
            nv_put(nv, r, READY_GPU_FAN_TARGET_PERCENT + i, status, target);
        }
    }
}

void ready_nv_read(ready_nv_sensors *nv, ready_gpu_readings *r, uint64_t mask)
{
    if (mask & (BIT(LOAD_PERCENT) | BIT(MEMORY_CONTROLLER_PERCENT))) {
        unsigned util[2] = {0};
        int status = NV_CALL(utilization, util);
        nv_put(nv, r, READY_GPU_LOAD_PERCENT, status, util[0] <= 100 ? util[0] : NAN);
        nv_put(nv, r, READY_GPU_MEMORY_CONTROLLER_PERCENT, status, util[1] <= 100 ? util[1] : NAN);
    }
    const unsigned clocks[] = {READY_GPU_CORE_CLOCK_MHZ, READY_GPU_SHADER_CLOCK_MHZ,
                               READY_GPU_MEMORY_CLOCK_MHZ, READY_GPU_VIDEO_CLOCK_MHZ};
    const unsigned limits[] = {READY_GPU_CORE_CLOCK_MAX_MHZ, READY_GPU_SHADER_CLOCK_MAX_MHZ,
                               READY_GPU_MEMORY_CLOCK_MAX_MHZ, READY_GPU_VIDEO_CLOCK_MAX_MHZ};
    const unsigned thresholds[] = {READY_GPU_SHUTDOWN_C, READY_GPU_SLOWDOWN_C,
                                   READY_GPU_MEMORY_LIMIT_C, READY_GPU_CORE_LIMIT_C};
    for (int i = 0; i < 4; ++i) {
        unsigned value = 0;
        if (mask & READY_SENSOR(clocks[i])) {
            int status = NV_CALL(clock, i, &value);
            nv_put(nv, r, clocks[i], status, value);
        }
        if (mask & READY_SENSOR(limits[i])) {
            int status = NV_CALL(max_clock, i, &value);
            nv_put(nv, r, limits[i], status, value > 0 ? value : NAN);
        }
        if (mask & READY_SENSOR(thresholds[i])) {
            int status = NV_CALL(threshold, i, &value);
            nv_put(nv, r, thresholds[i], status, value > 0 && value <= 200 ? value : NAN);
        }
    }
    if (NEED(TEMPERATURE_C)) {
        unsigned c = 0;
        int status = NV_CALL(temperature, 0, &c);
        nv_put(nv, r, READY_GPU_TEMPERATURE_C, status, c <= 200 ? c : NAN);
    }
    if (NEED(MEMORY_TEMPERATURE_C)) nv_memory_temperature(nv, r);
    if (mask & (BIT(VRAM_TOTAL_MIB) | BIT(VRAM_USED_MIB) | BIT(VRAM_RESERVED_MIB))) nv_memory(nv, r);
    if (mask & (BIT(BAR1_USED_MIB) | BIT(BAR1_TOTAL_MIB))) {
        unsigned long long bytes[3] = {0};
        int status = NV_CALL(bar1, bytes);
        nv_put(nv, r, READY_GPU_BAR1_TOTAL_MIB, status, bytes[0] ? bytes[0] / MIB : NAN);
        nv_put(nv, r, READY_GPU_BAR1_USED_MIB, status, bytes[0] && bytes[2] <= bytes[0] ? bytes[2] / MIB : NAN);
    }
    if (NEED(PERFORMANCE_STATE)) {
        int p = -1;
        int status = NV_CALL(pstate, &p);
        nv_put(nv, r, READY_GPU_PERFORMANCE_STATE, status, p >= 0 && p <= 15 ? (double)p : NAN);
    }
    if (NEED(CLOCK_LIMIT_REASONS)) {
        unsigned long long bits = 0;
        int status = NV_CALL(reasons, &bits);
        nv_put(nv, r, READY_GPU_CLOCK_LIMIT_REASONS, status, (double)bits);
    }
    if (NEED(ENERGY_J)) {
        unsigned long long energy = 0;
        int status = NV_CALL(energy, &energy);
        nv_put(nv, r, READY_GPU_ENERGY_J, status, energy / 1000.0);
    }
#define NV_UINT(slot, fn, expr) if (NEED(slot)) { unsigned v = 0; int rc = NV_CALL(fn, &v); \
        nv_put(nv, r, READY_GPU_##slot, rc, (expr)); }
    NV_UINT(POWER_W, power, v / 1000.0)
    NV_UINT(POWER_LIMIT_W, power_limit, v > 0 ? v / 1000.0 : NAN)
    NV_UINT(PCIE_GENERATION, pcie_gen, v > 0 ? v : NAN)
    NV_UINT(PCIE_WIDTH, pcie_width, v > 0 ? v : NAN)
    NV_UINT(PCIE_GENERATION_MAX, pcie_gen_max, v > 0 ? v : NAN)
    NV_UINT(PCIE_WIDTH_MAX, pcie_width_max, v > 0 ? v : NAN)
    NV_UINT(PCIE_REPLAYS, replay, v)
#undef NV_UINT
    for (int i = 0; i < 2; ++i) {
        unsigned channel = i ? READY_GPU_PCIE_RX_MIB_S : READY_GPU_PCIE_TX_MIB_S;
        if (mask & READY_SENSOR(channel)) {
            unsigned throughput = 0;
            int status = NV_CALL(throughput, i, &throughput);
            if (i) nv->rx_status = status;
            else nv->tx_status = status;
            nv_put(nv, r, channel, status, throughput / 1024.0);
        }
        unsigned codec = i ? READY_GPU_DECODER_PERCENT : READY_GPU_ENCODER_PERCENT;
        if (mask & READY_SENSOR(codec)) {
            unsigned util = 0, period = 0;
            int status = i ? NV_CALL(decoder, &util, &period) : NV_CALL(encoder, &util, &period);
            nv_put(nv, r, codec, status, util <= 100 ? util : NAN);
        }
    }
    nv_fans(nv, r, mask);
    if (nv->stopped) {
        /* No old value can be attributed to a removed card. */
        r->data.supported = r->data.retry = r->data.valid = 0;
        for (unsigned i = 0; i < READY_GPU_SENSOR_COUNT; ++i) r->data.values[i] = NAN;
    }
}
#undef NV_CALL
