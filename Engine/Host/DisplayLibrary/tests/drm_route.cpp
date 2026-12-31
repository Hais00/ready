// SPDX-License-Identifier: GPL-3.0-only
// Compile instead of DisplayLibrary.cpp with the resident module's Qt and
// Vulkan build flags. Exercise the private renderer without opening a GPU.
#define READY_RESIDENT_DISPLAY_MODULE
#include "../DisplayLibrary.cpp"
#include <array>
#include <cassert>

static unsigned extCount = 4;
static bool invalid;
static unsigned amdCalls, nvCalls;

static VkResult extensions(VkPhysicalDevice, const char *, uint32_t *count, VkExtensionProperties *props)
{
    if (invalid) return VK_ERROR_INITIALIZATION_FAILED;
    const char *names[] = {VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
                           VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME, VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME};
    if (props)
        for (unsigned i = 0; i < extCount; ++i) std::strcpy(props[i].extensionName, names[i]);
    *count = extCount;
    return VK_SUCCESS;
}

// Advertise the API without permitting any driver calls during selection.
template<class R, class... A> static void unexpected(R (*&fp)(A...))
{
    fp = [](A...) -> R { std::abort(); };
}

int main()
{
    qunsetenv("READY_DISPLAY_AUX_DIAGNOSTICS");
    qunsetenv("READY_DISPLAY_LIBRARY_OUTPUT");
    Runtime runtime;
    runtime.drmMapping = true;
    runtime.binding.get_instance_proc_addr = [](VkInstance, const char *name) -> PFN_vkVoidFunction {
        assert(!std::strcmp(name, "vkEnumerateDeviceExtensionProperties"));
        return reinterpret_cast<PFN_vkVoidFunction>(extensions);
    };
    auto &api = runtime.kmsApi;
    unexpected(api.createPresenter);
    unexpected(api.destroyPresenter);
    unexpected(api.createSwapchain);
    unexpected(api.destroySwapchain);
    unexpected(api.images);
    unexpected(api.acquire);
    unexpected(api.present);
    unexpected(api.presentSelected);
    unexpected(api.complete);
    unexpected(runtime.openKmsMode);
    unexpected(runtime.kmsStatus);
    unexpected(runtime.kmsConnectors);
    unexpected(runtime.wakeDP);
    unexpected(runtime.capsDP);
    unexpected(runtime.probeDP);
    runtime.kmsGeneration = [](unsigned *g) { *g = 1; return 0; };
    runtime.kmsModes = [](const char *name, uint32_t (*timings)[3], unsigned cap) {
        assert((!std::strcmp(name, "DP-2") || !std::strcmp(name, "HDMI-A-1")) && cap > 0);
        timings[0][0] = 1920;
        timings[0][1] = 1080;
        timings[0][2] = 59940;
        return 1;
    };
    runtime.compressionDP = [](uint32_t id) { assert(id == 8); ++nvCalls; };
    runtime.drmCompressionDP = [](const char *name) { assert(!std::strcmp(name, "DP-2")); ++amdCalls; };

    ready_display_state dp{}, hdmi{}, unnamed{};
    dp.connected = 1;
    dp.id = 782;
    dp.kind = READY_DISPLAY_KIND_DISPLAYPORT;
    std::strcpy(dp.name, "DP-2");
    dp.awake = dp.signal = dp.locked = -1;
    hdmi = dp;
    hdmi.id = 132;
    hdmi.kind = READY_DISPLAY_KIND_HDMI;
    std::strcpy(hdmi.name, "HDMI-A-1");
    unnamed.connected = 1;
    for (unsigned vendor : {0x1002u, 0x10deu}) {
        runtime.backend.vendor_id = vendor;
        Output output(runtime, {});
        output.settings.connector = "DP-2";
        output.settings.mode = "1920x1080@59.940";
        assert(output.canObserveDrm());
        assert(output.useDrmInventory({}));
        assert(output.useDrmInventory({dp}));
        assert(output.useDrmInventory({hdmi}));
        assert(output.useDrmInventory({dp, hdmi}));
        assert(!output.useDrmInventory({dp, unnamed}));
        extCount = 3;
        assert(!output.useDrmInventory({dp}));
        extCount = 4;
        invalid = true;
        assert(!output.useDrmInventory({dp}));
        invalid = false;
        assert(output.connect({dp}, true));
        assert(output.drmEvents && output.kmsMode && output.linkID == dp.id && output.refreshMilliHz == 59940);
        // The same no-flag route is selected on AMD and NVIDIA. Merely
        // asking for a scanout provider must not touch the Vulkan device.
        bool immediate = false;
        output.libraryPresenter = reinterpret_cast<ReadyKmsPresenter *>(uintptr_t(1));
        qunsetenv("READY_DISPLAY_LIBRARY_LINUX_KMS");
        assert(output.linuxScanout(false, immediate) && !immediate);
        assert(output.linuxScanout(true, immediate) && !immediate);
        qputenv("READY_DISPLAY_LIBRARY_LINUX_KMS", "0");
        assert(!output.linuxScanout(true, immediate));
        qunsetenv("READY_DISPLAY_LIBRARY_LINUX_KMS");
        output.libraryPresenter = nullptr;
        assert(!output.linuxScanout(false, immediate));
        output.reportCompression("stable");
        assert(!amdCalls && !nvCalls);
        for (const char *name : {"HDMI-0", "EVE ES07D03 (HDMI-0)", "HDMI-A-", "HDMI-A-0", "HDMI-A-1)", "DP-"}) {
            output.settings.connector = name;
            assert(!output.canObserveDrm());
        }
        // HDMI takes the same route, chosen by name or found alone, without any DisplayPort call.
        for (const char *name : {"HDMI-A-1", ""}) {
            Output tmds(runtime, {});
            tmds.settings.connector = name;
            tmds.settings.mode = "1920x1080@59.940";
            assert(tmds.canObserveDrm() && tmds.connect({hdmi}, true));
            assert(tmds.drmEvents && tmds.kmsMode && !tmds.displayPort && tmds.connectorName == "HDMI-A-1");
            tmds.reportCompression("stable");
            assert(!amdCalls && !nvCalls);
        }
        // The connector stays while the HDMI monitor sleeps or shows another input.
        // Above 340 MHz only its receiver knows whether the picture arrives.
        static ready_display_state answer;
        answer = hdmi;
        runtime.state = [](ready_display_state *out, unsigned capacity, int ddcci) {
            assert(capacity == 16 && !ddcci);
            *out = answer;
            return 1u;
        };
        static bool scrambled;
        const auto expectStatus = runtime.kmsStatus;
        runtime.kmsStatus = [](const ReadyKmsOutput *, int) { return 2; };
        runtime.kmsScrambled = [](const ReadyKmsOutput *) { return int(scrambled); };
        for (const auto [awake, locked, seen] : {std::array{0, -1, 0}, {1, 0, 1}, {1, 1, 2}, {-1, -1, 2}, {1, -1, 2}}) {
            answer.awake = awake;
            answer.locked = locked;
            std::vector<ready_display_state> both{dp, hdmi};
            runtime.askReceivers(both);
            assert(both[0].awake == -1 && both[1].awake == awake && both[1].locked == locked);
            assert(outputAvailable(both[0], true) && outputAvailable(both[1], true) == (awake != 0));
            Output tmds(runtime, {});
            tmds.settings.mode = "1920x1080@59.940";
            assert(tmds.connect({both[1]}, true) == (awake != 0));
            scrambled = true;
            assert(runtime.outputStatus(nullptr, "HDMI-A-1", false) == seen);
            assert(runtime.outputStatus(nullptr, "HDMI-A-2", false) == 2);
            scrambled = false;
            assert(runtime.outputStatus(nullptr, "HDMI-A-1", false) == 2);
        }
        runtime.kmsStatus = expectStatus;
        runtime.state = nullptr;
        output.settings.connector.clear();
        assert(output.canObserveDrm());
        qputenv("READY_DISPLAY_LIBRARY_OUTPUT", "wsi");
        assert(!output.canObserveDrm());
        qunsetenv("READY_DISPLAY_LIBRARY_OUTPUT");
        auto generation = runtime.kmsGeneration;
        runtime.kmsGeneration = nullptr;
        assert(!output.canObserveDrm());
        runtime.kmsGeneration = generation;
    }

    Output diag(runtime, {});
    diag.settings.connector = "DP-2";
    diag.connectorName = "DP-2";
    diag.displayPort = true;
    diag.linkID = 8;
    runtime.backend.vendor_id = 0x1002;
    diag.reportCompression("stable");
    assert(!amdCalls && !nvCalls);
    qputenv("READY_DISPLAY_AUX_DIAGNOSTICS", "1");
    assert(!diag.canObserveDrm());
    diag.reportCompression("stable");
    assert(amdCalls == 1 && !nvCalls);
    runtime.backend.vendor_id = 0x10de;
    diag.reportCompression("stable");
    assert(amdCalls == 1 && nvCalls == 1);
    qunsetenv("READY_DISPLAY_AUX_DIAGNOSTICS");
    runtime.backend.vendor_id = 0x8086;
    assert(!diag.canObserveDrm());
    std::puts("Passed AMD/NVIDIA KMS routes, DP and HDMI discovery, incomplete capabilities, WSI, old backend and diagnostics");
}
