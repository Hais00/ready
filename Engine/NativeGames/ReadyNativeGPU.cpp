// SPDX-License-Identifier: GPL-3.0-only
// Only the Ready client admitted by the GPU owner acquires a Vulkan driver.
// Neither a game nor its shaders select a library or pass a driver address.
#include "ReadyDirectVulkanLibraryProbe.h"
#include "ReadyNativeCopyQueue.h"
#include "ReadyNativeOutput.h"
#include "ReadyTelemetry.h"
#include <csignal>
#include <fcntl.h>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <limits.h>
#include <string>
#include <unistd.h>

extern "C" int ready_native_metal_run(const char *, PFN_vk_icdGetInstanceProcAddr,
    uint32_t, uint32_t, const uint32_t *, int, bool, const ReadyNativeOutput *);

int main(int argc, char **argv)
{
    const bool diagnostic = argc == 2 && !strcmp(argv[1], "--verify");
    if (argc != 1 && !diagnostic) return 64;
    // The pinned owner client requires the ABI used by ReadyWebGPU and
    // ReadyGPUOwner, including preservation across CPU preemption.
    auto preserved = reinterpret_cast<bool (*)(void)>(dlsym(RTLD_DEFAULT,"os_custom_x18_abi_enabled"));
    if (preserved && !preserved()) {
        fprintf(stderr, "READY_NATIVE_METAL incompatible arm64 calling convention\n");
        return 1;
    }
    std::signal(SIGPIPE, SIG_IGN);
    int replies = fcntl(STDOUT_FILENO, F_DUPFD_CLOEXEC, 3);
    if (replies < 0 || dup2(STDERR_FILENO, STDOUT_FILENO) < 0) return 1;
    char location[PATH_MAX], canonical[PATH_MAX];
    uint32_t length = sizeof(location);
    if (_NSGetExecutablePath(location, &length) || !realpath(location, canonical)) return 1;
    std::string path(canonical);
    const std::string suffix = "/Contents/MacOS/ReadyNativeGPU";
    if (!path.ends_with(suffix)) return 1;
    auto frameworks = path.substr(0, path.size() - suffix.size()) + "/Contents/Frameworks/";
    const auto loader = frameworks + "libvulkan.1.dylib";
    const auto library = frameworks + "ReadyGPUClient.dylib";
    if (!realpath(loader.c_str(), canonical) || loader != canonical ||
        !realpath(library.c_str(), canonical) || library != canonical) return 1;
    // Map the launcher's per-session counters before loading the client,
    // then stop advertising the path to any device libraries.
    (void)ready_telemetry_shared();
    unsetenv(READY_TELEMETRY_ENVIRONMENT);
    ready_native_copy_queue(getenv("READY_SHARED_GPU"));
    auto client = dlopen(library.c_str(), RTLD_NOW | RTLD_LOCAL | RTLD_FIRST);
    if (!client) return 1;
    auto enabled = [](const char *key) {
        const char *v = getenv(key);
        return v && !strcmp(v,"1");
    };
    bool direct = !diagnostic && enabled("READY_NATIVE_GPU_DISPLAY");
    bool pyro = !diagnostic && enabled("READY_NATIVE_GPU_PYROWAVE");
    if (direct && pyro) return 64;
    ReadyOutputContext context{nullptr, client, direct ? 1u : pyro ? 2u : 0u};
    if (context.mode) {
        auto dep = frameworks + (direct ? "ReadyVulkanPresent.dylib" : "libpyrowave-shared.1.dylib");
        if (!realpath(dep.c_str(),canonical) || dep != canonical) return 1;
        context.library = dlopen(dep.c_str(), RTLD_NOW | RTLD_LOCAL | RTLD_FIRST);
        if (!context.library) return 1;
    }
    auto output = ready_native_output(&context);
    auto acquire = reinterpret_cast<ReadyDirectVulkanAcquireBackendV1>(
        dlsym(client, READY_DIRECT_VULKAN_ACQUIRE_SYMBOL));
    ReadyDirectVulkanBackendV1 gpu{};
    gpu.version = READY_DIRECT_VULKAN_BACKEND_VERSION;
    gpu.size = sizeof(gpu);
    if (!acquire) return 1;
    const auto status = acquire(&gpu);
    int result = 1;
    if (status == VK_SUCCESS && gpu.version == READY_DIRECT_VULKAN_BACKEND_VERSION &&
        gpu.size == sizeof(gpu) && gpu.release && gpu.icd_resolver &&
        ready_direct_vulkan_vendor_supported(gpu.vendor_id)) {
        const auto &p = gpu.pci_address;
        const uint32_t address[] = {p.domain, p.bus, p.device, p.function};
        result = ready_native_metal_run(loader.c_str(), gpu.icd_resolver, gpu.vendor_id, gpu.device_id,
            address, replies, diagnostic, &output);
    }
    if (gpu.release) gpu.release(gpu.context);
    close(replies);
    return result;
}
