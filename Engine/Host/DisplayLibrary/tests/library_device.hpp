// SPDX-License-Identifier: GPL-3.0-only
// Only compiled into the standalone offscreen integration probe.
// Own one backend through Runtime, with no monitor handling and no
// physical device path in the spawned Qt client.
#pragma once

struct LibraryDevice {
    using Snapshot = decltype(&ready_linux_gpu_dma_status_v1);
    Snapshot snapshot = nullptr;
    ReadyDirectVulkanAcquireBackendV1 acquire = nullptr;
    PFN_vkGetInstanceProcAddr loader = nullptr;
    bool started = false;

    void preflight()
    {
        ensure(!getenv("READY_DMA_CAPACITY_PROBE") && !getenv("READY_DMA_TIMING_PROBE") &&
               !getenv("READY_OPENPCI_SIM") && !getenv("READY_GPU_BENCH") && !getenv("READY_GPU_BURN_S") &&
               !getenv("READY_GPU_QUEUE_STRESS") && !getenv("READY_GPU_HANDOFF_TEST") &&
               !getenv("READY_READBACK_EVICT_MB"), "unexpected probe");
        ready_dma_policy cfg{};
        ensure(ready_dma_configure(&cfg) && cfg.dynamic && cfg.window == READY_DMA_WINDOW &&
               cfg.budget <= 384 * READY_DMA_MIB && cfg.alignment == 65536, "invalid DMA budget");
        auto *vk = dlopen(setting("QT_VULKAN_LIB"), RTLD_LOCAL | RTLD_NOW | RTLD_FIRST);
        auto *lib = dlopen(setting("READY_DISPLAY_LIBRARY_BACKEND"), RTLD_LOCAL | RTLD_NOW | RTLD_FIRST);
        ensure(vk && lib, "missing owner libraries");
        acquire = symbol<ReadyDirectVulkanAcquireBackendV1>(lib, READY_DIRECT_VULKAN_ACQUIRE_SYMBOL);
        loader = symbol<PFN_vkGetInstanceProcAddr>(vk, "vkGetInstanceProcAddr");
        snapshot = symbol<Snapshot>(lib, "ready_linux_gpu_dma_status_v1");
        opci_dma_stats s{};
        ensure(snapshot(&s, sizeof(s)) == OPCI_E_NOT_CLAIMED && !dlsym(lib, "ready_lkl_control_v1"),
               "an idle production backend is required");
        std::printf("LIBRARY_PREFLIGHT host_page=%d cap=%llu window=%llu\n", getpagesize(), cfg.budget, cfg.window);
    }

    void open(Runtime &runtime)
    {
        ensure(!started && setting("READY_LINUX_GPU_PCI_ID")[0] &&
               !std::strcmp(setting("READY_LINUX_GPU_VENDOR"), "nvidia") &&
               !std::strcmp(setting("READY_NVIDIA_MODESET_MODULE"), "none") &&
               !std::strcmp(setting("READY_NVIDIA_UVM_MODULE"), "none") &&
               !std::strcmp(setting("READY_NVIDIA_DRM_MODULE"), "none"), "headless qualification only");
        started = true;
        auto &owner = runtime.backend;
        owner.version = READY_DIRECT_VULKAN_BACKEND_VERSION;
        owner.size = sizeof(owner);
        check(acquire(&owner), "acquire the offscreen backend");
        ensure(owner.version == READY_DIRECT_VULKAN_BACKEND_VERSION && owner.size == sizeof(owner) &&
               owner.release && owner.icd_resolver && owner.vendor_id == READY_DIRECT_VULKAN_NVIDIA_VENDOR &&
               owner.device_id && owner.device_id < UINT16_MAX, "wrong backend");
        bounded(0);
        const ReadyDirectVulkanSelector selector{owner.vendor_id, owner.device_id, &owner.pci_address};
        check(ready_direct_vulkan_open(loader, owner.icd_resolver, &selector, &runtime.binding),
              "open exclusive owner ICD");
        VkPhysicalDeviceProperties props{};
        INST(vkGetPhysicalDeviceProperties)(runtime.binding.physical_device, &props);
        ensure(props.vendorID == owner.vendor_id && props.deviceID == owner.device_id, "wrong physical device");
        std::printf("LIBRARY_OWNER vendor=%u device=%u api=%u driver=%u\n", props.vendorID,
                    props.deviceID, props.apiVersion, props.driverVersion);
    }

    void bounded(unsigned phase)
    {
        opci_dma_stats s{};
        ensure(snapshot(&s, sizeof(s)) == OPCI_OK && s.limit && s.limit <= 384 * READY_DMA_MIB &&
               s.limit <= s.dext_budget && s.reserve == ready_dma_reserve(s.limit) &&
               s.peak <= s.limit - s.reserve && s.charged <= s.peak && s.useful <= s.charged &&
               s.slots <= s.slot_limit && !s.uncertain && !s.fault, "invalid owner DMA accounting");
        std::printf("LIBRARY_DMA phase=%u limit=%llu peak=%llu charged=%llu useful=%llu reserve=%llu "
                    "slots=%llu refused=%llu uncertain=%llu\n", phase, s.limit, s.peak, s.charged, s.useful,
                    s.reserve, s.slots, s.refused, s.uncertain);
    }

    ~LibraryDevice()
    {
        if (!started) return;
        opci_dma_stats s{};
        if (snapshot(&s, sizeof(s)) != OPCI_E_NOT_CLAIMED) {
            std::fprintf(stderr, "LIBRARY_OWNER retained=1 uncertain=%llu\n", s.uncertain);
            for (;;) pause();
        }
        std::puts("LIBRARY_RELEASE owner_empty=1");
    }
};
