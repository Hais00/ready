/* SPDX-License-Identifier: MIT
 * ReadyGPU.dylib: Ready's Linux GPU Vulkan backend (one profile for
 * every vendor).
 *
 * The device OpenPCI offers decides the driver, with no configuration:
 *   NVIDIA (0x10de): the stock NVIDIA open kernel module (nvidia.ko) on the
 *     LKL kernel, NVIDIA's original ARM64 Vulkan ICD as ELF code here.
 *   AMD (0x1002): the kernel's own amdgpu (stock, built into the LKL kernel
 *     with DRM), firmware read from the host on request, Mesa's RADV (stock,
 *     self-contained build) as ELF code here.
 * Ready receives the ICD resolver either way.
 *
 * Paths come from the profile file (key=value lines), the first that exists of:
 * READY_LINUX_GPU_PROFILE, $READY_ENGINE_ROOT/linux-gpu-profile.conf (the one
 * Ready ships), ~/Library/Application Support/Ready/linux-gpu-profile.conf.
 * A value written "@/path" is relative to the profile's own directory.
 * Each can be overridden from the environment:
 *   nvidia.module   READY_NVIDIA_MODULE        nvidia.ko built against the LKL tree
 *   nvidia.firmware READY_NVIDIA_FIRMWARE_DIR  .../firmware/nvidia/620.73.04
 *   nvidia.icd      READY_NVIDIA_ICD           .../libEGL_nvidia.so.620.73.04
 *   amd.icd         READY_AMD_ICD              .../libvulkan_radeon.so
 *   amd.firmware    READY_AMD_FIRMWARE_DIR     a linux-firmware tree (amdgpu/...)
 *   amd.cmdline     READY_AMD_CMDLINE          amdgpu parameters for the kernel
 *   nvidia.cmdline  READY_NVIDIA_CMDLINE       kernel parameters when the NVIDIA card is used
 *   nvidia.kmod     READY_NVIDIA_KMOD          open (default) | proprietary module flavour
 *   nvidia.parameters READY_NVIDIA_PARAMETERS  nvidia.ko parameters (NVreg_EnableGpuFirmware=0)
 *   nvidia.modeset_parameters READY_NVIDIA_MODESET_PARAMETERS  nvidia-modeset.ko parameters
 *                   (debug=1 logs EDID, mode validation and HDMI FRL link training)
 *
 * READY_OPENPCI_SIM=<polaris10|navi10|navi21|tu102> replaces the device with
 * a simulated one (see ready_openpci_sim.inc). When amdgpu cannot bring up the
 * simulated hardware, RADV runs on its null winsys for the same GPU family
 * (RADV_FORCE_FAMILY) so the rest of Ready's Vulkan path can still be
 * exercised; READY_AMD_SIM_FAMILY=0 disables that.
 */
#include "ReadyDirectVulkanLibraryProbe.h"
#include "ready_linux_gpu.h"
#include "ready_gpu_tuning.h"
#include "ready_gpu_sensors.h"
#include "ready_host_format.h"
#include "ready_radv_video.h"
#include "ReadyTelemetry.h"
#include <math.h>
#include <stdio.h>
#include <mach/mach.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <stdatomic.h>
#include <time.h>

extern int linux_elf_vulkan_icd_open(const char *path, void **negotiate, void **get_instance_proc,
                                     void **get_physical_device_proc);
extern void linux_elf_vulkan_icd_release(void);
extern void *linux_elf_nvml_symbol(const char *name);

/* --- NVML sampler ------------------------------------------------------------
 * The original NVML, in this process, on the same Linux kernel and device:
 * clocks, temperature, power, P-state, utilization, clock-limit reasons,
 * cooling, memory and PCIe link, sampled while the application runs. It feeds
 * Ready's live counters (READY_TELEMETRY_FILE, once a second) and, with
 * READY_NVML_SAMPLE_MS (optional READY_NVML_CSV), diagnostic lines. */
static struct {
    ready_nv_sensors nv;
    ready_gpu_readings initial;
    unsigned interval_ms;
    bool log;
    ReadyTelemetryShared *telemetry;
    ready_linux_gpu *linux_gpu;
    FILE *csv;
    pthread_t thread;
    atomic_bool stop;
    bool running;
} sampler;

static bool prepare_nv_sensors(void)
{
    if (sampler.nv.gpu) return !sampler.nv.stopped;
    const uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    int status = ready_nv_open(&sampler.nv, linux_elf_nvml_symbol);
    if (status) {
        fprintf(stderr, "READY_NVML init_failed status=%d\n", status);
        return false;
    }
    ready_sensors_init(&sampler.initial, sampler.nv.driver);
    ready_nv_read(&sampler.nv, &sampler.initial, READY_GPU_ALL);
    sampler.initial.data.scan_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start;
    if (sampler.nv.stopped) {
        ready_nv_close(&sampler.nv);
        return false;
    }
    return true;
}

static void nv_diagnostics(const ready_gpu_readings *sample, double t)
{
    const double *g = sample->data.values;
    ready_linux_gpu_memory_stats linux_memory = {0};
    (void)ready_linux_gpu_memory(sampler.linux_gpu, &linux_memory);
    unsigned long long reasons = isfinite(g[READY_GPU_CLOCK_LIMIT_REASONS]) ?
        (unsigned long long)g[READY_GPU_CLOCK_LIMIT_REASONS] : 0;
    fprintf(stderr, "READY_NVML t=%.1f gr=%.0f sm=%.0f mem=%.0f temp=%.0f power_w=%.1f fan=%.0f p=%.0f util=%.0f/%.0f "
            "reasons=0x%llx pcie=gen%.0fx%.0f\n", t, g[READY_GPU_CORE_CLOCK_MHZ], g[READY_GPU_SHADER_CLOCK_MHZ],
            g[READY_GPU_MEMORY_CLOCK_MHZ], g[READY_GPU_TEMPERATURE_C], g[READY_GPU_POWER_W], g[READY_GPU_FAN_PERCENT],
            g[READY_GPU_PERFORMANCE_STATE], g[READY_GPU_LOAD_PERCENT], g[READY_GPU_MEMORY_CONTROLLER_PERCENT],
            reasons, g[READY_GPU_PCIE_GENERATION], g[READY_GPU_PCIE_WIDTH]);
    fprintf(stderr, "READY_NVML_MEM vram_used_mib=%.0f/%.0f bar1_used_mib=%.0f/%.0f linux_ram_free_mib=%.0f/%.0f "
            "dma_regions=%llu dma_region_mib=%.1f dma_maps_total=%llu bar_memcpy=%llu bar_memset=%llu\n",
            g[READY_GPU_VRAM_USED_MIB], g[READY_GPU_VRAM_TOTAL_MIB], g[READY_GPU_BAR1_USED_MIB], g[READY_GPU_BAR1_TOTAL_MIB],
            linux_memory.ram_free_kb / 1024.0, linux_memory.ram_total_kb / 1024.0, linux_memory.dma_regions,
            linux_memory.dma_region_bytes / 1048576.0, linux_memory.dma_maps_total,
            linux_memory.bar_memcpy_calls, linux_memory.bar_memset_calls);
    if (sampler.nv.throughput)
        fprintf(stderr, "READY_NVML_PCIE t=%.1f tx_mbs=%.0f rx_mbs=%.0f status=%d/%d\n", t,
                g[READY_GPU_PCIE_TX_MIB_S], g[READY_GPU_PCIE_RX_MIB_S], sampler.nv.tx_status, sampler.nv.rx_status);
    task_vm_info_data_t vm = {0};
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&vm, &count) == KERN_SUCCESS)
        fprintf(stderr, "READY_PROC_MEM footprint_mib=%.0f resident_mib=%.0f compressed_mib=%.0f\n",
                vm.phys_footprint / 1048576.0, vm.resident_size / 1048576.0, vm.compressed / 1048576.0);
    if (sampler.csv) {
        fprintf(sampler.csv, "%.3f,%.0f,%.0f,%.0f,%.0f,%.3f,%.0f,%.0f,%.0f,%.0f,0x%llx,%.0f,%.0f,%.1f,%.1f,%.1f,%.1f,%llu,%.1f\n",
                t, g[READY_GPU_CORE_CLOCK_MHZ], g[READY_GPU_SHADER_CLOCK_MHZ], g[READY_GPU_MEMORY_CLOCK_MHZ],
                g[READY_GPU_TEMPERATURE_C], g[READY_GPU_POWER_W], g[READY_GPU_FAN_PERCENT], g[READY_GPU_PERFORMANCE_STATE],
                g[READY_GPU_LOAD_PERCENT], g[READY_GPU_MEMORY_CONTROLLER_PERCENT], reasons,
                g[READY_GPU_PCIE_GENERATION], g[READY_GPU_PCIE_WIDTH], g[READY_GPU_VRAM_USED_MIB],
                g[READY_GPU_BAR1_USED_MIB], linux_memory.ram_free_kb / 1024.0, linux_memory.ram_total_kb / 1024.0,
                linux_memory.dma_regions, linux_memory.dma_region_bytes / 1048576.0);
        fflush(sampler.csv);
    }
    if (sampler.nv.fans) {
        char line[512];
        int used = ready_host_snprintf(line, sizeof(line), "READY_NVML_FAN t=%.1f temp_c=%.0f fans=%u", t,
                                       g[READY_GPU_TEMPERATURE_C], sampler.nv.fans);
        for (unsigned i = 0; i < sampler.nv.fans && i < READY_TELEMETRY_FANS && used < (int)sizeof(line) - 64; ++i) {
            unsigned policy = 9;
            const int code = sampler.nv.fan_policy ? sampler.nv.fan_policy(sampler.nv.gpu, i, &policy) : -1;
            used += ready_host_snprintf(line + used, sizeof(line) - used, " fan%u=%.0f%% target=%.0f%% policy=%u(%d)", i,
                g[READY_GPU_FAN_PERCENT + i], g[READY_GPU_FAN_TARGET_PERCENT + i], policy, code);
        }
        fprintf(stderr, "%s\n", line);
    }
}

static void *sampler_main(void *unused)
{
    (void)unused;
    pthread_setname_np("ready.nvml");
    const uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    ready_gpu_readings sample = sampler.initial;
    ready_sensors_begin_title(&sample);
    unsigned cursor = 0;
    uint64_t previous = UINT64_MAX, pending = 0, last_tick = 0;
    const uint64_t temperature = READY_SENSOR(READY_GPU_TEMPERATURE_C);
    while (!atomic_load(&sampler.stop)) {
        const uint64_t request = sampler.log ? READY_GPU_ALL : ready_sensors_wanted(sampler.telemetry);
        const bool changed = previous != request;
        if (changed) {
            cursor = 0;
            previous = request;
            ready_sensors_select(&sample, request);
            pending = ready_sensors_dynamic(&sample, request) & ~sample.data.valid;
        }
        unsigned delay = sampler.interval_ms;
        uint64_t batch = sampler.log ? READY_GPU_ALL :
            ready_sensors_next(ready_sensors_dynamic(&sample, request), &pending, &cursor, &delay);
        uint64_t tick = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        bool due = !last_tick || tick - last_tick >= UINT64_C(1000000000);
        if (due && ready_gpu_tuning_monitors_temperature()) batch |= temperature;
        if (batch) ready_nv_read(&sampler.nv, &sample, batch);
        const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        if (batch || changed) ready_sensors_publish(sampler.telemetry, &sample, now);
        if (sampler.nv.stopped) break;
        if (due || (batch & temperature)) {
            ready_gpu_tuning_tick(batch & temperature ? sample.data.values[READY_GPU_TEMPERATURE_C] : NAN);
            last_tick = tick;
        }
        if (sampler.log) nv_diagnostics(&sample, (double)(now - start) / 1e9);
        /* A new request does not wait for the end of this pause. */
        for (unsigned slept = 0; slept < delay && !atomic_load(&sampler.stop) &&
             (sampler.log || ready_sensors_wanted(sampler.telemetry) == request); slept += 50)
            usleep(50000);
    }
    if (getenv("READY_HUD_VERIFY"))
        fprintf(stderr, "READY_GPU_SENSORS queries=%llu supported=%llx retry=%llx scan_us=%llu\n",
                (unsigned long long)sample.data.queries, (unsigned long long)sample.data.supported,
                (unsigned long long)sample.data.retry, (unsigned long long)(sample.data.scan_ns / 1000));
    return NULL;
}

/* READY_IRQ_TRACE=1 with READY_IRQ_TRACE_WINDOW=<start s>:<seconds> (from the GPU's start): every
 * interrupt the bridge forwards on this card, as IRQT lines (host µs, CLOCK_UPTIME_RAW), from a
 * thread that drains the bridge's ring every 50 ms. */
extern unsigned lkl_openpci_bridge_irq_trace(uint64_t (*out)[2], unsigned capacity);
static void *irq_trace_main(void *arg)
{
    (void)arg;
    double from = 0, len = 0;
    const char *w = getenv("READY_IRQ_TRACE_WINDOW");
    /* Not sscanf: inside this library that name is the Linux kernel's, without floating point. */
    char *end = NULL;
    if (!w) return NULL;
    from = strtod(w, &end);
    if (!end || *end != ':') return NULL;
    len = strtod(end + 1, NULL);
    if (len <= 0) return NULL;
    static uint64_t entries[16384][2];
    const uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    const uint64_t lo = start + (uint64_t)(from * 1e9), hi = lo + (uint64_t)(len * 1e9);
    (void)lkl_openpci_bridge_irq_trace(entries, 16384); /* turns the trace on */
    fprintf(stderr, "READY_IRQT window from_us=%llu to_us=%llu\n", (unsigned long long)(lo / 1000), (unsigned long long)(hi / 1000));
    for (;;) {
        usleep(50000);
        const unsigned count = lkl_openpci_bridge_irq_trace(entries, 16384);
        {
            extern void lkl_openpci_bridge_irq_counters(unsigned long counters[4]);
            static unsigned long last[4];
            static uint64_t last_ns;
            const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            if (now - last_ns >= UINT64_C(1000000000)) {
                unsigned long c[4];
                lkl_openpci_bridge_irq_counters(c);
                if (last_ns) fprintf(stderr, "READY_IRQT rate callbacks_s=%.0f delivered_s=%.0f disarmed_s=%.0f polls_s=%.0f\n",
                                     (c[0] - last[0]) * 1e9 / (double)(now - last_ns), (c[1] - last[1]) * 1e9 / (double)(now - last_ns),
                                     (c[2] - last[2]) * 1e9 / (double)(now - last_ns), (c[3] - last[3]) * 1e9 / (double)(now - last_ns));
                memcpy(last, c, sizeof(last));
                last_ns = now;
            }
        }
        for (unsigned i = 0; i < count; ++i)
            if (entries[i][0] >= lo && entries[i][0] < hi)
                fprintf(stderr, "IRQT cb=%llu done=%llu\n", (unsigned long long)(entries[i][0] / 1000),
                        (unsigned long long)(entries[i][1] / 1000));
        if (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) > hi + UINT64_C(200000000)) return NULL;
    }
}

static void sampler_start(ready_linux_gpu *linux_gpu, ReadyTelemetryShared *session)
{
    {
        const char *t = getenv("READY_IRQ_TRACE");
        pthread_t thread;
        const char *w = getenv("READY_IRQ_TRACE_WINDOW");
        int created = -1;
        if (t && t[0] == '1' && w && (created = pthread_create(&thread, NULL, irq_trace_main, NULL)) == 0) pthread_detach(thread);
        if (t || w) fprintf(stderr, "READY_IRQT setup trace=%s window=%s thread=%d\n", t ? t : "-", w ? w : "-", created);
    }
    sampler.linux_gpu = linux_gpu;
    const char *interval = getenv("READY_NVML_SAMPLE_MS");
    sampler.log = interval && atoi(interval) > 0;
    sampler.telemetry = session ? session : ready_telemetry_shared();
    if (!sampler.log && !sampler.telemetry) return;
    if (!prepare_nv_sensors()) return;
    if (sampler.telemetry) {
        ReadyTelemetryShared *tm = sampler.telemetry;
        ready_telemetry_gpu_begin(tm);
        tm->gpu_vendor = ready_linux_gpu_vendor(linux_gpu);
        tm->gpu_device = ready_linux_gpu_device(linux_gpu);
        tm->gpu_writer_pid = (uint32_t)getpid();
        ready_gpu_readings fresh = sampler.initial;
        ready_sensors_begin_title(&fresh);
        memcpy(tm->gpu_driver, fresh.driver, sizeof(tm->gpu_driver));
        memcpy(&tm->gpu_block, &fresh.data, offsetof(ReadyTelemetryGPUBlock, request));
        ready_telemetry_gpu_end(tm, clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
    }
    if (sampler.log) {
        const double *g = sampler.initial.data.values;
        unsigned fan_min = 0, fan_max = 0;
        const int mm = sampler.nv.fan_min_max ? sampler.nv.fan_min_max(sampler.nv.gpu, &fan_min, &fan_max) : -1;
        fprintf(stderr, "READY_NVML_COOLING fan_min=%u fan_max=%u (%d) shutdown_c=%.0f slowdown_c=%.0f mem_max_c=%.0f gpu_max_c=%.0f\n",
                fan_min, fan_max, mm, g[READY_GPU_SHUTDOWN_C], g[READY_GPU_SLOWDOWN_C], g[READY_GPU_MEMORY_LIMIT_C], g[READY_GPU_CORE_LIMIT_C]);
        fprintf(stderr, "READY_NVML max_gr=%.0f max_sm=%.0f max_mem=%.0f power_limit_w=%.1f\n",
                g[READY_GPU_CORE_CLOCK_MAX_MHZ], g[READY_GPU_SHADER_CLOCK_MAX_MHZ], g[READY_GPU_MEMORY_CLOCK_MAX_MHZ], g[READY_GPU_POWER_LIMIT_W]);
        const char *csv = getenv("READY_NVML_CSV");
        if (csv && (sampler.csv = fopen(csv, "w")))
            fprintf(sampler.csv, "t,gr_mhz,sm_mhz,mem_mhz,temp_c,power_w,fan_pct,pstate,util_gpu,util_mem,reasons,pcie_gen,"
                    "pcie_width,vram_used_mib,bar1_used_mib,linux_free_mib,linux_total_mib,dma_regions,dma_region_mib\n");
    }
    ready_gpu_tuning_start_nvidia(sampler.nv.gpu);
    sampler.interval_ms = sampler.log ? (unsigned)atoi(interval) : 1000;
    atomic_store(&sampler.stop, false);
    sampler.running = pthread_create(&sampler.thread, NULL, sampler_main, NULL) == 0;
}

/* Emergency path: stop sampling, leave NVML alone (the device is about to be reset). */
static void sampler_halt(void)
{
    if (!sampler.running) return;
    atomic_store(&sampler.stop, true);
    pthread_join(sampler.thread, NULL);
    sampler.running = false;
    if (sampler.csv) { fclose(sampler.csv); sampler.csv = NULL; }
}

static void amd_sampler_halt(void) { ready_linux_gpu_amd_sampler_stop(false); }

static void sampler_stop(void)
{
    if (!sampler.running) return;
    atomic_store(&sampler.stop, true);
    pthread_join(sampler.thread, NULL);
    sampler.running = false;
    ready_gpu_tuning_restore(); /* settings back to the card's defaults */
    ready_nv_close(&sampler.nv);
    if (sampler.csv) { fclose(sampler.csv); sampler.csv = NULL; }
}

/* --- driver profile ---------------------------------------------------------- */
static struct { char key[64], value[960]; } profile_entries[32];
static size_t profile_count;
static void profile_load(void)
{
    static bool loaded;
    if (loaded) return;
    loaded = true;
    char path[1024];
    const char *explicit_path = getenv("READY_LINUX_GPU_PROFILE");
    const char *engine = getenv("READY_ENGINE_ROOT");
    if (explicit_path) ready_host_snprintf(path, sizeof(path), "%s", explicit_path);
    else {
        ready_host_snprintf(path, sizeof(path), "%s/linux-gpu-profile.conf", engine ? engine : "");
        if (!engine || access(path, R_OK) != 0)
            ready_host_snprintf(path, sizeof(path), "%s/Library/Application Support/Ready/linux-gpu-profile.conf",
                                getenv("HOME") ? getenv("HOME") : "");
    }
    char directory[1024];
    ready_host_snprintf(directory, sizeof(directory), "%s", path);
    if (strrchr(directory, '/')) *strrchr(directory, '/') = '\0';
    FILE *input = fopen(path, "r");
    if (!input) { fprintf(stderr, "READY_LINUX_GPU_PROFILE none (%s)\n", path); return; }
    char line[1100];
    while (fgets(line, sizeof(line), input) && profile_count < sizeof(profile_entries) / sizeof(profile_entries[0])) {
        line[strcspn(line, "\r\n")] = '\0';
        char *equals = strchr(line, '=');
        if (line[0] == '#' || !equals) continue;
        *equals = '\0';
        ready_host_snprintf(profile_entries[profile_count].key, sizeof(profile_entries[0].key), "%s", line);
        if (!strncmp(equals + 1, "@/", 2))
            ready_host_snprintf(profile_entries[profile_count].value, sizeof(profile_entries[0].value), "%s%s", directory,
                                equals + 2);
        else
            ready_host_snprintf(profile_entries[profile_count].value, sizeof(profile_entries[0].value), "%s", equals + 1);
        ++profile_count;
    }
    fclose(input);
    fprintf(stderr, "READY_LINUX_GPU_PROFILE %s entries=%zu\n", path, profile_count);
}
static const char *setting(const char *environment, const char *key)
{
    const char *value = getenv(environment);
    if (value && *value) return strcmp(value, "none") ? value : NULL; /* "none": off despite the profile */
    profile_load();
    for (size_t i = 0; i < profile_count; ++i)
        if (!strcmp(profile_entries[i].key, key)) return profile_entries[i].value;
    return NULL;
}

/* RADV null winsys families for the simulated AMD profiles, with the PCI id
 * RADV then reports. */
static const struct { uint16_t device; const char *family; uint16_t radv_pci_id; } sim_families[] = {
    {0x67df, "polaris10", 0x67c0}, {0x731f, "navi10", 0x7310}, {0x73bf, "navi21", 0x73a0},
};

static struct {
    ready_linux_gpu *gpu;
    PFN_vk_icdNegotiateLoaderICDInterfaceVersion negotiate;
    PFN_vk_icdGetInstanceProcAddr get_instance_proc;
    PFN_vk_icdGetPhysicalDeviceProcAddr get_physical_device_proc;
    ready_linux_module modules[4];
    const char *firmware_dirs[2];
    bool acquired, nvidia;
} backend;

static ReadyTelemetryShared *resident_telemetry;

/* This runs before starting a title. No second OpenPCI lease, guest launch
 * or tuning writes for discovery. The handle is reused by the sampler. */
__attribute__((visibility("default")))
int ready_gpu_backend_sensor_profile_v1(char *out, size_t size)
{
    const char *off = getenv("READY_HUD_GPU_SENSORS");
    if (!backend.acquired || !backend.gpu || resident_telemetry || (off && !strcmp(off, "0"))) return 0;
    if (!backend.nvidia) return ready_linux_gpu_amd_sensor_profile(backend.gpu, out, size);
    if (!sampler.running && !prepare_nv_sensors()) return 0;
    return ready_sensors_description(&sampler.initial, ready_linux_gpu_vendor(backend.gpu),
                                     ready_linux_gpu_device(backend.gpu), out, size);
}

__attribute__((visibility("default")))
bool ready_gpu_backend_start_title_sampler_v1(const char *path)
{
    if (!backend.acquired || resident_telemetry || (backend.nvidia && sampler.running)) return false;
    ReadyTelemetryShared *session = ready_telemetry_writer_open(path);
    if (!session) return false;
    bool started;
    if (backend.nvidia) {
        sampler_start(backend.gpu, session);
        started = sampler.running;
    } else {
        started = ready_linux_gpu_amd_sampler_start(backend.gpu, session);
    }
    if (!started) {
        ready_telemetry_writer_close(session);
        return false;
    }
    resident_telemetry = session;
    return true;
}

__attribute__((visibility("default")))
void ready_gpu_backend_stop_title_sampler_v1(void)
{
    if (!resident_telemetry) return;
    if (backend.nvidia) sampler_stop();
    else ready_linux_gpu_amd_sampler_stop(true);
    ready_telemetry_writer_close(resident_telemetry);
    resident_telemetry = NULL;
}

/* The loader-ICD entry points live beside vk_icdGetInstanceProcAddr. */
static PFN_vkVoidFunction icd_resolver(VkInstance instance, const char *name)
{
    if (!name) return NULL;
    if (!strcmp(name, "vk_icdNegotiateLoaderICDInterfaceVersion"))
        return (PFN_vkVoidFunction)backend.negotiate;
    if (!strcmp(name, "vk_icdGetPhysicalDeviceProcAddr"))
        return (PFN_vkVoidFunction)backend.get_physical_device_proc;
    if (!strcmp(name, "vk_icdGetInstanceProcAddr"))
        return (PFN_vkVoidFunction)icd_resolver;
    return backend.get_instance_proc(instance, name);
}

static void release_backend(void *context)
{
    (void)context;
    /* Ready destroyed every instance before calling: release Linux userspace,
     * then the kernel and the device. */
    ready_gpu_backend_stop_title_sampler_v1();
    if (backend.nvidia) {
        sampler_stop();
        ready_nv_close(&sampler.nv); /* Discovery without a title. */
    } else {
        ready_linux_gpu_amd_sampler_stop(true);
        ready_linux_gpu_amd_sensor_reset();
    }
    linux_elf_vulkan_icd_release();
    int status = ready_linux_gpu_stop(&backend.gpu);
    fprintf(stderr, "READY_NVIDIA_BACKEND released=%d\n", status);
    backend.acquired = false;
}

static VkResult start_backend(ReadyDirectVulkanBackendV1 *descriptor, bool kms_only)
{
    if (!descriptor || descriptor->version != READY_DIRECT_VULKAN_BACKEND_VERSION ||
        descriptor->size != sizeof(*descriptor))
        return VK_ERROR_INCOMPATIBLE_DRIVER;
    /* A failed stop retains the pointer but the ICD is no longer live.
     * Do not restart sampling or open a replacement generation. */
    if (backend.acquired || backend.gpu) return VK_ERROR_INITIALIZATION_FAILED;
    uint16_t vendor = 0, device = 0;
    bool simulated = false;
    if (ready_linux_gpu_detect(&vendor, &device, &simulated) != 0) {
        fprintf(stderr, "READY_NVIDIA_BACKEND no GPU offered by OpenPCI\n");
        return VK_ERROR_INCOMPATIBLE_DRIVER;
    }
    fprintf(stderr, "READY_NVIDIA_BACKEND pid=%d host_page=%d gpu=%04x:%04x simulated=%d\n", getpid(), getpagesize(),
            vendor, device, simulated);
    const char *icd = NULL;
    uint16_t forced_device = 0;
    if (vendor == READY_DIRECT_VULKAN_NVIDIA_VENDOR) {
        /* nvidia.kmod / READY_NVIDIA_KMOD = open (default) | proprietary:
         * which flavour of NVIDIA's kernel modules to load. Both come from
         * the same driver release and work with the same user-space driver;
         * the proprietary flavour also runs the resource manager on the CPU
         * when GSP firmware is turned off (NVreg_EnableGpuFirmware=0 in
         * nvidia.parameters). Its modules are nvidia.proprietary.module,
         * nvidia.proprietary.modeset and nvidia.proprietary.uvm. */
        const char *kmod = setting("READY_NVIDIA_KMOD", "nvidia.kmod");
        const bool proprietary = kmod && !strcmp(kmod, "proprietary");
        if (kmod && !proprietary && strcmp(kmod, "open"))
            fprintf(stderr, "READY_NVIDIA_BACKEND unknown nvidia.kmod=%s, using open\n", kmod);
        const char *module = setting("READY_NVIDIA_MODULE", proprietary ? "nvidia.proprietary.module" : "nvidia.module");
        const char *firmware = setting("READY_NVIDIA_FIRMWARE_DIR", "nvidia.firmware");
        icd = setting("READY_NVIDIA_ICD", "nvidia.icd");
        if (!module || !firmware || (!kms_only && !icd)) {
            fprintf(stderr, "READY_NVIDIA_BACKEND missing nvidia.module/firmware/icd\n");
            return VK_ERROR_INCOMPATIBLE_DRIVER;
        }
        backend.nvidia = true;
        /* nvidia.host_visible_vidmem / READY_NVIDIA_HOST_VISIBLE_VIDMEM = 0|1:
         * VRAM the CPU can map (BAR1) as a DEVICE_LOCAL|HOST_VISIBLE|
         * HOST_COHERENT memory type (a 246 MiB heap on a 256 MiB BAR1). This
         * is the user-space driver's own "HostVisibleVidmem" setting, read
         * from __GL_HostVisibleVidmem: on by default in NVIDIA's x86-64
         * builds, off in the ARM64 build Ready uses, where a BAR may be
         * mapped as Device memory (so are Ready's: unaligned accesses are
         * completed by ReadyDeviceAccess). Unset: the driver's default. An
         * explicit __GL_HostVisibleVidmem in the environment wins. */
        const char *host_visible = setting("READY_NVIDIA_HOST_VISIBLE_VIDMEM", "nvidia.host_visible_vidmem");
        if (host_visible && (!strcmp(host_visible, "0") || !strcmp(host_visible, "1")))
            setenv("__GL_HostVisibleVidmem", host_visible, 0);
        fprintf(stderr, "READY_NVIDIA_BACKEND host_visible_vidmem=%s\n",
                getenv("__GL_HostVisibleVidmem") ? getenv("__GL_HostVisibleVidmem") : "driver-default");
        /* nvidia.parameters / READY_NVIDIA_PARAMETERS: nvidia.ko module
         * parameters, for example "NVreg_EnableGpuFirmware=0". */
        const char *parameters = setting("READY_NVIDIA_PARAMETERS", "nvidia.parameters");
        fprintf(stderr, "READY_NVIDIA_BACKEND kmod=%s module=%s parameters=%s\n", proprietary ? "proprietary" : "open",
                module, parameters ? parameters : "");
        backend.modules[0] = (ready_linux_module){module, "nvidia", parameters};
        /* nvidia-modeset (NVKMS): the display engine, for VK_KHR_display on
         * monitors attached to the GPU. Optional. */
        const char *modeset = setting("READY_NVIDIA_MODESET_MODULE", proprietary ? "nvidia.proprietary.modeset" : "nvidia.modeset");
        size_t module_count = 1;
        const char *modeset_parameters = setting("READY_NVIDIA_MODESET_PARAMETERS", "nvidia.modeset_parameters");
        if (modeset_parameters) fprintf(stderr, "READY_NVIDIA_BACKEND modeset_parameters=%s\n", modeset_parameters);
        if (modeset && *modeset)
            backend.modules[module_count++] = (ready_linux_module){modeset, "nvidia_modeset", modeset_parameters}; /* Linux module name */
        /* nvidia-uvm: unified memory, required by CUDA (cuInit opens
         * /dev/nvidia-uvm) and so by the Vulkan driver's ray tracing. Optional. */
        const char *uvm = setting("READY_NVIDIA_UVM_MODULE", proprietary ? "nvidia.proprietary.uvm" : "nvidia.uvm");
        if (!kms_only && uvm && *uvm) backend.modules[module_count++] = (ready_linux_module){uvm, "nvidia_uvm", NULL};
        /* nvidia-drm: DRM/KMS on top of NVKMS (/dev/dri/card*, atomic
         * commits, sync_file fences), the display API Direct Display drives on
         * every vendor. NVIDIA's user-space driver finds it through libdrm.so.2
         * (loaded beside the ICD) and then exports dma-buf scanout images.
         * READY_NVIDIA_DRM_MODULE=none keeps VK_KHR_display on NVKMS.
         * No fbdev: there is no console. */
        const char *drm = setting("READY_NVIDIA_DRM_MODULE", proprietary ? "nvidia.proprietary.drm" : "nvidia.drm");
        if (drm && *drm && modeset && *modeset)
            backend.modules[module_count++] = (ready_linux_module){drm, "nvidia_drm", "modeset=1 fbdev=0"};
        const ready_linux_gpu_config config = {
            .vendor_id = vendor,
            .nvidia_firmware_dir = firmware,
            .modules = backend.modules,
            .module_count = module_count,
            .create_nodes = ready_linux_gpu_nvidia_nodes,
            /* Kernel parameters, as for the other vendor (for example
             * "loglevel=7" to see the driver's Xid reports). */
            .extra_command_line = setting("READY_NVIDIA_CMDLINE", "nvidia.cmdline"),
        };
        if (ready_linux_gpu_start(&config, &backend.gpu) != 0) return VK_ERROR_INITIALIZATION_FAILED;
    } else if (vendor == READY_DIRECT_VULKAN_AMD_VENDOR) {
        icd = setting("READY_AMD_ICD", "amd.icd");
        const char *firmware = setting("READY_AMD_FIRMWARE_DIR", "amd.firmware");
        /* No runtime power management or ASPM: the link and power belong to
         * OpenPCI. PCIe DPM stays on, with both of its levels at Gen3 (below). */
        const char *cmdline = setting("READY_AMD_CMDLINE", "amd.cmdline");
        /* LKL puts the GPU on a root bus with no upstream bridge, so amdgpu
         * falls back to a Gen1-2 platform mask: its PCIe DPM table tops out
         * at 5 GT/s and the Thunderbolt-side x4 link stays Gen2 (GPU reads
         * of system memory 1.28 GB/s). Declare Gen1-3 and keep PCIe DPM on
         * (amdgpu's default feature mask): the SMU trains Gen3 (2.50 GB/s). */
        /* sched_hw_submission=8 (driver default 2): jobs the scheduler keeps queued in the
         * card's ring. Here the turn-around "job done -> interrupt -> next job pushed" takes
         * 0.1-0.25 ms, longer than many jobs, so a ring holding only two runs dry. */
        /* OverDrive (feature bit 0x4000) only when Ready's tuning edits the
         * clock/voltage table: it switches the driver to its OverDrive tables. */
        /* The owner derives the GTT target after learning the session budget. */
        /* dcdebugmask=0x200000 (DC_SKIP_DETECTION_LT): no trial link trainings when the driver
         * detects a DisplayPort monitor. A PC does that detection once per boot; here every
         * session loads the driver again, and a 4K DP monitor on the Vega went black until its
         * power was removed after a series of them (2026-12-18). The mode set still trains the
         * link, with fallback, as it always does. */
        if (!cmdline || !getenv("READY_AMD_CMDLINE")) cmdline = ready_gpu_tuning_amd_cmdline(cmdline);
        if (!icd) {
            fprintf(stderr, "READY_NVIDIA_BACKEND missing amd.icd\n");
            return VK_ERROR_INCOMPATIBLE_DRIVER;
        }
        backend.nvidia = false;
        ready_radv_video_defaults();
        size_t dirs = 0;
        if (firmware) backend.firmware_dirs[dirs++] = firmware;
        const ready_linux_gpu_config config = {
            .vendor_id = vendor,
            .extra_command_line = cmdline,
            .firmware_dirs = backend.firmware_dirs,
            .firmware_dir_count = dirs,
        };
        if (ready_linux_gpu_start(&config, &backend.gpu) != 0) return VK_ERROR_INITIALIZATION_FAILED;
        if (ready_linux_gpu_drm_nodes(NULL) != 0) {
            const char *sim_family = getenv("READY_AMD_SIM_FAMILY");
            const char *family = NULL;
            for (size_t i = 0; simulated && i < sizeof(sim_families) / sizeof(sim_families[0]); ++i)
                if (sim_families[i].device == device) { family = sim_families[i].family; forced_device = sim_families[i].radv_pci_id; }
            if (sim_family && *sim_family && strcmp(sim_family, "0")) family = sim_family;
            if (!simulated || !family || (sim_family && !strcmp(sim_family, "0"))) {
                fprintf(stderr, "READY_NVIDIA_BACKEND amdgpu did not create a render node\n");
                (void)ready_linux_gpu_stop(&backend.gpu);
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            /* Simulated hardware: amdgpu stopped where real silicon is needed.
             * RADV runs on its null winsys for the same family instead. */
            setenv("RADV_FORCE_FAMILY", family, 1);
            fprintf(stderr, "READY_NVIDIA_BACKEND simulated AMD: no render node, RADV null winsys family=%s\n", family);
        }
    } else {
        fprintf(stderr, "READY_NVIDIA_BACKEND unsupported vendor 0x%04x\n", vendor);
        return VK_ERROR_INCOMPATIBLE_DRIVER;
    }
    if (kms_only) {
        backend.acquired = true;
        return VK_SUCCESS;
    }
    void *negotiate = NULL, *gipa = NULL, *gpdpa = NULL;
    if (linux_elf_vulkan_icd_open(icd, &negotiate, &gipa, &gpdpa) != 0) {
        linux_elf_vulkan_icd_release();
        (void)ready_linux_gpu_stop(&backend.gpu);
        return VK_ERROR_INCOMPATIBLE_DRIVER;
    }
    backend.negotiate = (PFN_vk_icdNegotiateLoaderICDInterfaceVersion)negotiate;
    backend.get_instance_proc = (PFN_vk_icdGetInstanceProcAddr)gipa;
    backend.get_physical_device_proc = (PFN_vk_icdGetPhysicalDeviceProcAddr)gpdpa;
    backend.acquired = true;
    descriptor->vendor_id = ready_linux_gpu_vendor(backend.gpu);
    descriptor->device_id = forced_device ? forced_device : ready_linux_gpu_device(backend.gpu);
    descriptor->pci_address = (ReadyDirectVulkanPCIAddress){0, 0, 0, 0};
    descriptor->icd_resolver = icd_resolver;
    descriptor->context = NULL;
    descriptor->release = release_backend;
    fprintf(stderr, "READY_NVIDIA_BACKEND acquired vendor=0x%04x device=0x%04x\n",
            descriptor->vendor_id, descriptor->device_id);
    if (backend.nvidia) {
        sampler_start(backend.gpu, NULL);
        ready_linux_gpu_set_emergency_hook(sampler_halt);
    } else {
        ready_linux_gpu_amd_sampler_start(backend.gpu, NULL);
        ready_linux_gpu_set_emergency_hook(amd_sampler_halt);
    }
    return VK_SUCCESS;
}

__attribute__((visibility("default")))
VkResult ready_direct_vulkan_acquire_backend_v1(ReadyDirectVulkanBackendV1 *descriptor)
{
    return start_backend(descriptor, false);
}

#ifdef READY_DISPLAY_LIBRARY_BUILD
int ready_kms_run_pattern(const char *connector, unsigned seconds);
int ready_kms_modetest_v1(const char *connector, unsigned seconds);
__attribute__((visibility("default"))) int ready_kms_modetest_v1(const char *connector, unsigned seconds)
{
    if (!connector || !seconds || seconds > 900) return 64;
    ReadyDirectVulkanBackendV1 descriptor = {.version = READY_DIRECT_VULKAN_BACKEND_VERSION, .size = sizeof(descriptor)};
    if (start_backend(&descriptor, true) != VK_SUCCESS) return 1;
    const int result = ready_kms_run_pattern(connector, seconds);
    linux_elf_vulkan_icd_release(); /* close tracked DRM master, even without an ICD */
    const int stopped = ready_linux_gpu_stop(&backend.gpu);
    backend.acquired = false;
    fprintf(stderr, "READY_MODETEST finished status=%d release=%d\n", result, stopped);
    return result || stopped ? 1 : 0;
}
#endif

/* --- CUDA driver API for Wine's nvcuda ------------------------------------
 * The CUDA driver (libcuda) is loaded with the NVIDIA Vulkan driver as one of
 * its siblings, in this process. Wine's nvcuda unix library resolves the
 * driver API here (through Ready's ready_wine_cuda_symbol) instead of
 * dlopen("libcuda.so.1"), which a macOS process cannot load. */
extern void *linux_elf_cuda_symbol(const char *name);
__attribute__((visibility("default"))) void *ready_linux_cuda_symbol_v1(const char *name);
void *ready_linux_cuda_symbol_v1(const char *name) { return linux_elf_cuda_symbol(name); }

/* --- NVIDIA video codecs (ReadyNvCodec.h) ---------------------------------
 * NVENC (libnvidia-encode) and NVDEC (libnvcuvid), loaded with libcuda as
 * siblings of the ICD when the driver profile has them. NULL when they are not
 * loaded, on an AMD card, and before the driver is up. */
extern void *linux_elf_nvcodec_symbol(const char *name);
__attribute__((visibility("default"))) void *ready_linux_nvcodec_symbol_v1(const char *name);
void *ready_linux_nvcodec_symbol_v1(const char *name) { return linux_elf_nvcodec_symbol(name); }

/* --- VA-API on an AMD card (ReadyVaApi.h) ----------------------------------
 * libva, libva-drm and Mesa's radeonsi VA driver, loaded beside RADV when the
 * driver profile has them (va/ beside libvulkan_radeon.so). NULL on an NVIDIA
 * card, without them, and before the driver is up. */
extern void *linux_elf_va_symbol(const char *name);
extern void *linux_elf_va_display(int *linux_fd);
extern int linux_elf_va_display_close(int linux_fd);
__attribute__((visibility("default"))) void *ready_linux_va_symbol_v1(const char *name);
void *ready_linux_va_symbol_v1(const char *name) { return linux_elf_va_symbol(name); }
/* A VADisplay on its own render node file (a separate Linux file, so its own GPU VM). */
__attribute__((visibility("default"))) void *ready_linux_va_display_v1(int *linux_fd);
void *ready_linux_va_display_v1(int *linux_fd)
{
    if (linux_fd) *linux_fd = -1;
    return linux_elf_va_display(linux_fd);
}
__attribute__((visibility("default"))) int ready_linux_va_display_close_v1(int linux_fd);
int ready_linux_va_display_close_v1(int linux_fd) { return linux_elf_va_display_close(linux_fd); }
