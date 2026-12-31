// SPDX-License-Identifier: GPL-3.0-only
// Disposable 4 KiB owner for a single offline PE. Wine and FEX use the real
// guest entry points. SwiftShader models the upload device. The separate
// Direct3D test uses Lavapipe's actual CPU features and memory layout.
#include "../vulkan/ReadyLinuxFeatures.hpp"
#include "../vulkan/ReadyLinuxVulkan.hpp"
#include "../../Host/ReadyLinuxFiles.h"
extern "C" {
#include "../../Host/ReadyWindowsHost.h"
}
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <map>
#include <mutex>
#include <unistd.h>

#define REQUIRE(x) do { if (!(x)) { std::fprintf(stderr, "UPLOAD_OWNER line=%d failed %s\n", __LINE__, #x); std::exit(1); } } while (0)
#define CHECK(x) REQUIRE((x) == VK_SUCCESS)
#include "../../Host/DirectVulkan/tests/upload-icd.hpp"

namespace {
#define RAW(name) reinterpret_cast<PFN_vk##name>(cpu::driver(cpu::instance, "vk" #name))

// The PE queries the image memory mask, and Wine can query memory through
// either entry point. Keep both consistent with the CPU adapter's two types.
void imageRequirements(VkDevice device, VkImage image, VkMemoryRequirements *out)
{
    auto query = reinterpret_cast<PFN_vkGetImageMemoryRequirements>(cpu::gdpa(device, "vkGetImageMemoryRequirements"));
    query(device, image, out);
    out->memoryTypeBits |= 2;
}
void memory2(VkPhysicalDevice card, VkPhysicalDeviceMemoryProperties2 *out)
{
    RAW(GetPhysicalDeviceMemoryProperties2)(card, out);
    cpu::memory(card, &out->memoryProperties);
}
PFN_vkVoidFunction instanceEntry(VkInstance instance, const char *name)
{
    if (!std::strcmp(name, "vkGetPhysicalDeviceMemoryProperties2")) return reinterpret_cast<PFN_vkVoidFunction>(memory2);
    return cpu::gipa(instance, name);
}
PFN_vkVoidFunction deviceEntry(VkDevice device, const char *name)
{
    if (!std::strcmp(name, "vkGetImageMemoryRequirements")) return reinterpret_cast<PFN_vkVoidFunction>(imageRequirements);
    return ready_upload_linux_resolver(device, cpu::gdpa)(device, name);
}

struct Owner {
    bool d3d = false;
    bool presented = false;
    ReadyLinuxSnapshot snapshot{};
    ReadyLinuxChildAlive alive{};
    ReadyLinuxGuard guard{};
    ReadyLinuxVulkan::Alias alias{};
    std::mutex registry, driver;
    std::map<uint64_t, std::unique_ptr<ReadyLinuxVulkan>> tables;
    ReadyLinuxFeatures features;
    VkPhysicalDevice physical{};
    VkDeviceCreateInfo create{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};

    // Wine helpers may query the card. Only the probe creates a device.
    VkResult open(const ReadyLinuxVulkan::Application &guest, bool device, ReadyLinuxVulkan::Native &native)
    {
        std::lock_guard<std::mutex> lock(driver);
        if (!cpu::instance) {
            VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
            app.apiVersion = VK_API_VERSION_1_3;
            VkInstanceCreateInfo info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
            info.pApplicationInfo = &app;
            CHECK(RAW(CreateInstance)(&info, nullptr, &cpu::instance));
            cpu::deviceProc = RAW(GetDeviceProcAddr);
            uint32_t count = 1;
            CHECK(RAW(EnumeratePhysicalDevices)(cpu::instance, &count, &physical));
            VkPhysicalDeviceProperties props{};
            RAW(GetPhysicalDeviceProperties)(physical, &props);
            REQUIRE(props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU);
            if (d3d) {
                VkPhysicalDeviceDriverProperties id{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
                VkPhysicalDeviceProperties2 details{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &id};
                RAW(GetPhysicalDeviceProperties2)(physical, &details);
                VkPhysicalDeviceFeatures available{};
                RAW(GetPhysicalDeviceFeatures)(physical, &available);
                REQUIRE(id.driverID == VK_DRIVER_ID_MESA_LLVMPIPE && props.apiVersion >= VK_API_VERSION_1_3);
                REQUIRE(available.dualSrcBlend);
            } else {
                REQUIRE(std::strstr(props.deviceName, "SwiftShader"));
            }
            CHECK(features.prepare(physical, RAW(EnumerateDeviceExtensionProperties), RAW(GetPhysicalDeviceFeatures2), create));
        }
        native.instance = cpu::instance;
        native.resolve = d3d ? cpu::driver : instanceEntry;
        native.physical = physical;
        native.features = &features;
        if (d3d) RAW(GetPhysicalDeviceMemoryProperties)(physical, &native.gpu.memory);
        else cpu::memory(physical, &native.gpu.memory);
        if (!device) return VK_SUCCESS;
        REQUIRE(!cpu::device);
        const float priority[] = {1, 1};
        const VkDeviceQueueCreateInfo queues{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, 0,
                                             d3d ? 1u : 2u, priority};
        auto info = create;
        info.queueCreateInfoCount = 1;
        info.pQueueCreateInfos = &queues;
        CHECK(ready_upload_create_device(cpu::instance, native.resolve, d3d ? RAW(CreateDevice) : cpu::create,
                                         physical, &info, nullptr, &cpu::device, guest.engine.c_str(), guest.api));
        native.gpu.device = cpu::device;
        native.gpu.uploads = ready_upload_guest_api(cpu::device);
        if (d3d) {
            REQUIRE(!native.gpu.uploads);
            native.gpu.resolve = cpu::deviceProc;
            auto get = reinterpret_cast<PFN_vkGetDeviceQueue>(cpu::deviceProc(cpu::device, "vkGetDeviceQueue"));
            get(cpu::device, 0, 0, &native.gpu.queue);
        } else {
            REQUIRE(ready_upload_linux_resolver(cpu::device, cpu::gdpa) != cpu::gdpa);
            native.gpu.resolve = deviceEntry;
            cpu::getQueue(cpu::device, 0, 0, &native.gpu.queue);
        }
        REQUIRE(native.gpu.queue);
        return VK_SUCCESS;
    }

    // A WoW64 title can run in a child. Give each process a separate object
    // table, use its own checked memory service and keep aliases owner-only.
    ReadyLinuxVulkan &table(uint64_t process)
    {
        std::lock_guard<std::mutex> lock(registry);
        auto &slot = tables[process];
        if (!slot) {
            // DXGI requires the WSI extensions during creation. All tests are
            // offscreen, so an attempt to present to a surface is a failure.
            ReadyLinuxVulkan::Present present;
            if (d3d) present = [this](VkImage, VkFormat, VkExtent2D) {
                presented = true;
                return VK_ERROR_SURFACE_LOST_KHR;
            };
            slot = std::make_unique<ReadyLinuxVulkan>(VkInstance{}, d3d ? cpu::driver : instanceEntry,
                VkPhysicalDevice{}, ReadyLinuxTransfer{}, [](auto work) { return work(); }, present,
                nullptr, process ? snapshot : nullptr,
                [this, process] { return process && !alive(); }, guard, process ? nullptr : alias);
            slot->opens([this](auto &app, bool device, auto &out) { return open(app, device, out); });
        }
        return *slot;
    }
};

int32_t dispatch(void *context, uint64_t process, ReadyLinuxMessage *message, const ReadyLinuxMemory *memory)
{
    if (message->operation != READY_LINUX_VULKAN) return -ENOTSUP;
    return static_cast<Owner *>(context)->table(process).dispatch(*message, *memory);
}
}

int main(int argc, const char *argv[])
{
    const bool child = argc > 9 && !std::strcmp(argv[argc - 1], "--child");
    if (child) --argc;
    const bool d3d12 = argc == 10 && !std::strcmp(argv[9], "--d3d12");
    const bool d3dStress = argc == 10 && !std::strcmp(argv[9], "--d3d-pressure");
    const bool d3d = d3d12 || d3dStress || (argc == 10 && !std::strcmp(argv[9], "--d3d"));
    const bool pressure = d3dStress || (argc == 10 && !std::strcmp(argv[9], "--pressure"));
    REQUIRE(argc == 9 || d3d || pressure);
    REQUIRE(!ready_prepare_windows_host(argv[0], argv) && getpagesize() == 4096 && !ready_prepare_linux_files());
    void *host = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL | RTLD_FIRST);
    REQUIRE(host);
    auto run = reinterpret_cast<ReadyLinuxResidentRun>(dlsym(host, "ready_linux_guest_v2"));
    auto reserve = reinterpret_cast<ReadyLinuxResidentReserve>(dlsym(host, "ready_linux_guest_reserve_v2"));
    auto release = reinterpret_cast<ReadyLinuxResidentReserve>(dlsym(host, "ready_linux_guest_release_v2"));
    Owner owner;
    owner.d3d = d3d;
    owner.guard = reinterpret_cast<ReadyLinuxGuard>(dlsym(host, "ready_linux_mapping_guard_v1"));
    owner.alias = reinterpret_cast<ReadyLinuxVulkan::Alias>(dlsym(host, "ready_linux_alias_v1"));
    owner.snapshot = reinterpret_cast<ReadyLinuxSnapshot>(dlsym(host, "ready_linux_child_snapshot_v1"));
    owner.alive = reinterpret_cast<ReadyLinuxChildAlive>(dlsym(host, "ready_linux_child_alive_v1"));
    REQUIRE(run && reserve && release && owner.guard && owner.alias && owner.snapshot && owner.alive && !reserve());
    cpu::load(argv[8]);
    cpu::linuxGuest = true;
    if (!d3d) cpu::model = VK_DRIVER_ID_MESA_RADV;
    // WoW64 hands the PE to a child. Keep a Linux parent in the family
    // through Wine's exit barrier, as ReadyLinuxTitle does for private titles.
    // The x64 renderer still runs directly and exercises the alias path.
    static constexpr const char *waitForWine =
        "/opt/wine/bin/wineserver -p0 || exit $?; "
        "\"$@\"; ready_status=$?; "
        "/opt/wine/bin/wineserver -w || exit $?; exit \"$ready_status\"";
    const char *args[] = {"/bin/sh", "-c", waitForWine, "ready-wine-test",
                          "/opt/wine/bin/wine", "Z:\\game\\probe.exe", "Z:\\home\\result.txt", "--pressure"};
    const uint32_t count = (d3d12 ? 2u : pressure ? 4u : 3u) + (child ? 4u : 0u);
    const char *env[] = {"PATH=/opt/wine/bin:/usr/bin:/bin", "HOME=/home", "WINEPREFIX=/home/prefix-vulkan",
                         "WINE_HOST_PAGE_SIZE=4096", READY_LINUX_WINE_CTYPE, READY_LINUX_WINE_ARCH, "WINEDEBUG=-all",
                         d3d ? "WINEDLLOVERRIDES=dxgi,d3d11,d3d10core,d3d9,d3d8,d3d12,d3d12core=n;"
                               "mscoree,mshtml=d;winemenubuilder.exe,winedbg.exe=d"
                             : "WINEDLLOVERRIDES=mscoree,mshtml=d;winemenubuilder.exe=d",
                         "LD_LIBRARY_PATH=/opt/ready-vulkan", "DXVK_LOG_LEVEL=info", "DXVK_CONFIG=dxvk.numCompilerThreads = 2",
                         "VKD3D_DEBUG=info", "VKD3D_SHADER_CACHE_PATH=0"};
    ReadyLinuxSessionPaths paths{};
    paths.size = sizeof(paths);
    paths.ipc = argv[6];
    paths.vulkan = argv[7];
    paths.cwd = "/";
    paths.childVulkan = [](void *ctx, uint64_t key, ReadyLinuxMessage *m, const ReadyLinuxMemory *mem) {
        return key ? dispatch(ctx, key, m, mem) : -EINVAL;
    };
    const ReadyLinuxLaunch call{sizeof(call), count, uint32_t(std::size(env)), 0,
        argv[2], argv[3], argv[4], argv[5], args + (child ? 0 : 4), env, &owner,
        [](void *, ReadyLinuxMessage *) { return -ENOTSUP; },
        [](void *ctx, ReadyLinuxMessage *m, const ReadyLinuxMemory *mem) { return dispatch(ctx, 0, m, mem); }, &paths};
    const int status = run(&call);
    uint32_t submits = 0, failures = 0, outstanding = 0;
    for (const auto &[process, table] : owner.tables) {
        const auto stats = table->statistics();
        submits += stats.submits;
        failures += stats.failures;
        outstanding += stats.outstanding;
        if (stats.submits) std::fprintf(stderr, "UPLOAD_OWNER renderer=%s\n", process ? "child" : "direct");
    }
    owner.tables.clear();
    const int retired = release();
    std::fprintf(stderr, "UPLOAD_OWNER status=%d release=%d submits=%u failures=%u outstanding=%u uploads=%zu\n",
                 status, retired, submits, failures, outstanding, cpu::uploads);
    if (cpu::device) {
        ready_upload_release_device(cpu::device);
        reinterpret_cast<PFN_vkDestroyDevice>(cpu::gdpa(cpu::device, "vkDestroyDevice"))(cpu::device, nullptr);
    }
    if (cpu::instance) RAW(DestroyInstance)(cpu::instance, nullptr);
    REQUIRE(!status && !retired && submits && !failures && !outstanding && !owner.presented && !cpu::invalidFrees);
    REQUIRE(d3d ? !cpu::uploads : cpu::uploads != 0);
    return 0;
}
