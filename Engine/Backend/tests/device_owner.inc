/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * Explicit hardware run. Build in a private directory. No display, Qt,
 * games, tuning profile, device removal, artificial load, or forced exit. */
#include <sysexits.h>
typedef int (*Snapshot)(opci_dma_stats *, size_t);

static Snapshot budget;
static bool whole_budget; /* a service or a program: not the lab's cap */

static bool dma_now(uint64_t *charged, uint64_t *limit, uint64_t *peak)
{
    opci_dma_stats d = {0};
    if (budget(&d, sizeof(d)) != OPCI_OK) return false;
    *charged = d.charged;
    *limit = d.limit;
    *peak = d.peak;
    return true;
}

static bool bounded(Snapshot snapshot, unsigned phase)
{
    opci_dma_stats d = {0};
    int status = snapshot(&d, sizeof(d));
    printf("RK_DEVICE_DMA phase=%u status=%d dext=%llu limit=%llu charged=%llu useful=%llu "
           "peak=%llu reserve=%llu slots=%llu uncertain=%llu refused=%llu fault=%llu\n",
           phase, status, d.dext_budget, d.limit, d.charged, d.useful, d.peak, d.reserve, d.slots,
           d.uncertain, d.refused, d.fault);
    return status == OPCI_OK && d.limit && d.limit <= d.dext_budget &&
           d.limit <= (whole_budget ? READY_DMA_PLATFORM : 384 * READY_DMA_MIB) && d.reserve == ready_dma_reserve(d.limit) &&
           d.peak <= d.limit - d.reserve && d.charged <= d.peak && d.useful <= d.charged &&
           d.slots <= d.slot_limit && !d.fault && !d.uncertain;
}

static int drain(ReadyDirectVulkanHandoff **handoff, bool again)
{
    ReadyDirectVulkanReadbackReport report = {0};
    ReadyDirectVulkanReadback *next = NULL;
    if (again) {
        VkResult created = ready_direct_vulkan_readback_start(
            ready_direct_vulkan_handoff_binding(*handoff), &next);
        if (created != VK_SUCCESS) return (int)created;
    }
    for (;;) {
        VkResult status = again ? ready_direct_vulkan_readback_finish(&next, 1000000000, &report) :
            ready_direct_vulkan_handoff_finish(handoff, 1000000000, &report);
        if (status == VK_SUCCESS) {
            printf("RK_DEVICE_COPY phase=%u bytes=%u expected=%u observed=%u\n", again ? 2 : 1,
                   report.bytes_verified, report.expected_word, report.observed_word);
            return report.bytes_verified == 256 && report.expected_word == report.observed_word ? 0 : -1;
        }
        if (again ? !next : !*handoff) return (int)status;
        fprintf(stderr, "RK_DEVICE_PENDING result=%d\n", status);
        /* Keep the same work and its backing until the real fence retires. */
        sleep(5);
    }
}

static const char *service_path;
static int service_listener = -1;
static int failed(int code)
{
    if (code) rk_service_say("RK_SERVICE failed=%d", code);
    return code;
}

static int released(Snapshot snapshot, int result)
{
    opci_dma_stats d = {0};
    int status = snapshot(&d, sizeof(d));
    if (status != OPCI_E_NOT_CLAIMED) {
        fprintf(stderr, "RK_DEVICE_RETAINED status=%d uncertain=%llu\n", status, d.uncertain);
        if (service_path) rk_service_say("RK_SERVICE retained=1");
        /* An uncertain release is not permission to exit and lose backing. */
        for (;;) pause();
    }
    printf("RK_DEVICE_DONE owner_empty=1 status=%d\n", result);
    return service_path ? failed(result) : result;
}

#include "path_bench.h"
static _Atomic unsigned here;
static void both_here(int member)
{
    (void)member;
    ++here;
    while (here % 2) {}
}

/* The path Ready uses today: the ICD in the process that owns the kernel. */
static int in_process(PFN_vkGetInstanceProcAddr get, unsigned pass)
{
    fflush(NULL);
    const int out = dup(STDOUT_FILENO), errors = dup(STDERR_FILENO), none = open("/dev/null", O_WRONLY);
    dup2(none, STDOUT_FILENO);
    dup2(none, STDERR_FILENO);
    PathBench b = {.get = get, .path = "in_process", .pass = pass, .out = out, .member = -1, .together = both_here};
    int rc = rk_path_bench(&b);
    b.pair = true;
    if (!rc) rc = rk_path_bench(&b);
    fflush(NULL);
    dup2(out, STDOUT_FILENO);
    dup2(errors, STDERR_FILENO);
    close(out);
    close(errors);
    close(none);
    return rc;
}

/* READY_LIBRARY_SCANOUT=1: the program draws on the monitor of the card. The
 * owner keeps the mode, the DRM file and every flip. */
static bool with_monitor(void)
{
    const char *wanted = getenv("READY_LIBRARY_SCANOUT");
    return (program_args || service_path) && wanted && !strcmp(wanted, "1");
}

static int serve_program(void *owner, RKServeControl serve, const char *icd)
{
    RKMonitor *(*open)(void) = NULL;
    RKScanout *(*service)(RKMonitor *) = NULL;
    void (*close)(RKMonitor *) = NULL;
    if (with_monitor()) {
        open = (RKMonitor *(*)(void))dlsym(owner, READY_SCANOUT_OPEN_SYMBOL);
        service = (RKScanout *(*)(RKMonitor *))dlsym(owner, READY_SCANOUT_SERVICE_SYMBOL);
        close = (void (*)(RKMonitor *))dlsym(owner, READY_SCANOUT_CLOSE_SYMBOL);
        if (!open || !service || !close) return 76;
    }
    RKMonitor *monitor = open ? open() : NULL;
    if (monitor) {
        program_monitor = service(monitor);
        program_rank = RK_SCANOUT_LIBRARY;
    }
    const int rc = service_path ? rk_service_run(&(RKServiceOptions){.listener = service_listener, .path = service_path,
        .serve = serve, .monitor = program_monitor, .dma = dma_now}) : clients(serve, icd);
    program_monitor = NULL;
    if (monitor) close(monitor); /* every client has ended */
    return rc;
}

static int own(int argc, char **argv)
{
    /* --program LOADER BACKEND ENGINE ARGS...: with the engine as the client. */
    if (argc > 5 && !strcmp(argv[1], "--program") && *argv[4] == '/') program_args = argv + 4;
    if (!program_args && !service_path && (argc != 4 || (strcmp(argv[1], "--preflight") && strcmp(argv[1], "--device")))) return 64;
    setvbuf(stdout, NULL, _IOLBF, 0);
    whole_budget = program_args || service_path;
    if (program_args) keep_the_card();
    if (getenv("READY_DMA_CAPACITY_PROBE") || getenv("READY_DMA_TIMING_PROBE") ||
        getenv("READY_OPENPCI_SIM") || getenv("READY_GPU_BENCH") || getenv("READY_GPU_BURN_S") ||
        getenv("READY_GPU_QUEUE_STRESS") || getenv("READY_GPU_HANDOFF_TEST") ||
        getenv("READY_READBACK_EVICT_MB")) return 65;
    void *vk = dlopen(argv[2], RTLD_LOCAL | RTLD_NOW | RTLD_FIRST);
    void *owner = dlopen(argv[3], RTLD_LOCAL | RTLD_NOW | RTLD_FIRST);
    if (!vk || !owner) { fprintf(stderr, "RK_DEVICE_LOAD failed=1\n"); return 66; }
    ReadyDirectVulkanAcquireBackendV1 acquire = (ReadyDirectVulkanAcquireBackendV1)
        dlsym(owner, READY_DIRECT_VULKAN_ACQUIRE_SYMBOL);
    PFN_vkGetInstanceProcAddr loader = (PFN_vkGetInstanceProcAddr)dlsym(vk, "vkGetInstanceProcAddr");
    Snapshot snapshot = (Snapshot)dlsym(owner, "ready_linux_gpu_dma_status_v1");
    RKServeControl serve = (RKServeControl)dlsym(owner, "ready_lkl_control_v1");
    /* The service ends its programs on SIGTERM and releases the card itself (Service.c). */
    void (*grace)(unsigned) = (void (*)(unsigned))dlsym(owner, "ready_linux_gpu_termination_grace_v1");
    if (service_path && grace) grace(30000);
    opci_dma_stats stats;
    budget = snapshot;
    if (!acquire || !loader || !serve || !snapshot ||
        snapshot(&stats, sizeof(stats)) != OPCI_E_NOT_CLAIMED) return 67;
    ready_dma_policy cfg;
    if (!ready_dma_configure(&cfg) || cfg.budget > (whole_budget ? READY_DMA_PLATFORM : 384 * READY_DMA_MIB) ||
        cfg.window != READY_DMA_WINDOW || !cfg.dynamic || cfg.alignment != 65536) return 68;
    printf("RK_DEVICE_PREFLIGHT host_page=%d cap=%llu window=%llu\n", getpagesize(), cfg.budget, cfg.window);
    if (!strcmp(argv[1], "--preflight")) return 0;
    const char *vendor = getenv("READY_LINUX_GPU_VENDOR");
    /* AMD: amdgpu here, RADV in each client (SharedLKL/AMDSession.inc). */
    const bool amd = vendor && !strcmp(vendor, "amd");
    const char *icd = getenv(amd ? "READY_AMD_ICD" : "READY_NVIDIA_ICD");
    const char *pci = getenv("READY_LINUX_GPU_PCI_ID");
    const char *mode = getenv("READY_NVIDIA_MODESET_MODULE");
    if (whole_budget) {
        char self[PATH_MAX];
        if (!realpath(argv[0], self)) return 69;
        setenv("READY_SHARED_OWNER", self, 1);
    }
    if (!icd || *icd != '/' || !vendor || (!amd && strcmp(vendor, "nvidia")) ||
        !pci || !*pci || (!amd && !with_monitor() && (!mode || strcmp(mode, "none")))) return 69;
    ReadyDirectVulkanBackendV1 device = {.version = READY_DIRECT_VULKAN_BACKEND_VERSION, .size = sizeof(device)};
    VkResult result = acquire(&device);
    printf("RK_DEVICE_ACQUIRE result=%d vendor=%u device=%u\n", result, device.vendor_id, device.device_id);
    if (result || !device.release || !device.icd_resolver || device.version != READY_DIRECT_VULKAN_BACKEND_VERSION ||
        device.size != sizeof(device) || device.vendor_id != (amd ? 0x1002u : READY_DIRECT_VULKAN_NVIDIA_VENDOR) ||
        !bounded(snapshot, 0)) {
        if (device.release) device.release(device.context);
        return released(snapshot, 70);
    }
    if (whole_budget) {
        char card[16];
        ready_host_snprintf(card, sizeof(card), "%04x:%04x", device.vendor_id, device.device_id);
        setenv("READY_SHARED_GPU", card, 1);
    }
    ReadyDirectVulkanHandoff *handoff = NULL;
    /* The handoff takes the structure over. It keeps the driver loaded. */
    const PFN_vkGetInstanceProcAddr resolver = (PFN_vkGetInstanceProcAddr)device.icd_resolver;
    result = ready_direct_vulkan_handoff_begin(loader, &device, &handoff);
    if (device.release) device.release(device.context);
    printf("RK_DEVICE_BEGIN result=%d\n", result);
    if (result != VK_SUCCESS || !handoff) return released(snapshot, 71);
    int rc = drain(&handoff, false);
    if (!rc && bounded(snapshot, 1)) {
        const char *bench = getenv("READY_PATH_BENCH");
        int probes = bench ? in_process(resolver, 0) : 0;
        if (!probes && (!bench || strcmp(bench, "old"))) probes = serve_program(owner, serve, icd);
        if (!probes && bench) probes = in_process(resolver, 1);
        if (!bounded(snapshot, 2)) rc = 73;
        else rc = drain(&handoff, true);
        if (probes && !rc) rc = 74;
    } else rc = 72;
    if (handoff && ready_direct_vulkan_handoff_close(&handoff) != VK_SUCCESS) rc = 75;
    return released(snapshot, rc);
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "--join")) return rk_join_service(argc, argv);
    /* --service SOCKET LOADER BACKEND: the same owner for every program that joins. */
    if (argc != 5 || strcmp(argv[1], "--service")) return own(argc, argv);
    char *args[] = {argv[0], argv[1], argv[3], argv[4], NULL};
    service_listener = rk_service_listen(argv[2]);
    if (service_listener < 0) return failed(EX_USAGE);
    service_path = argv[2];
    const int code = own(4, args);
    /* Every way out after the claim has said so already. */
    if (code && code < 70) (void)failed(code);
    unlink(service_path);
    return code;
}
