// SPDX-License-Identifier: GPL-3.0-only
// This is the one-shot version query ABI, not a local Vulkan device.
#include "../bridge/ReadyLinuxGuest.h"
#include "../vulkan/ReadyLinuxVulkan.hpp"
#include "../vulkan/ReadyVkCommands.h"
#include <atomic>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <string>
#include <unistd.h>

namespace {
std::atomic<unsigned> calls;
pid_t owner;
int (*notify)();
int32_t (*provider)(uint32_t *);
std::atomic<int32_t> providerResult;
std::atomic<uint32_t> reportedVersion;
ReadyLinuxVulkan *decoder;
thread_local uint32_t *target;
constexpr uint64_t slot = 4096;
int32_t query(uint32_t *out)
{
    if (getpid() != owner || !out || target || !decoder) return -1;
    if (provider) {
        // The only boundary is one checked integer in each direction.
        // A missing vendor entry or failed negotiation is returned to the
        // x86 caller verbatim. Never substitute the control decoder.
        *out = 0;
        const auto result = provider(out);
        providerResult.store(result);
        reportedVersion.store(*out);
        if (notify()) return -1;
        ++calls;
        return result;
    }
    ReadyLinuxMessage call{};
    call.operation = READY_LINUX_VULKAN;
    call.size = sizeof(call);
    call.value = RVK_EnumerateInstanceVersion;
    call.args[0] = slot;
    const ReadyLinuxMemory access{
        [](uint64_t, void *, size_t) { return -1; },
        [](uint64_t offset, const void *value, size_t count) {
            if (offset != slot || !target || count != sizeof(*target)) return -1;
            memcpy(target, value, count);
            return 0;
        },
        [](uint64_t, char *, size_t) -> int64_t { return -1; }};
    target = out;
    const auto status = decoder->dispatch(call, access);
    target = nullptr;
    if (status || *out != VK_API_VERSION_1_0 || notify()) return -1;
    ++calls;
    return 0;
}
} // namespace

extern "C" int lab_fex(const char *module, int (*signal_test)(), unsigned role, int32_t (*query_vendor)(uint32_t *))
{
    void *host = dlopen(module, RTLD_LOCAL | RTLD_NOW | RTLD_FIRST);
    if (!host) return 70;
    auto run = reinterpret_cast<ReadyLinuxRun>(dlsym(host, "ready_linux_guest_v1"));
    if (!run) return 71;
    owner = getpid();
    notify = signal_test;
    provider = query_vendor;
    ReadyLinuxTransfer stub{};
    ReadyLinuxVulkan local({}, nullptr, {}, stub, [](auto) { return VK_ERROR_DEVICE_LOST; });
    decoder = &local;
    char name[] = "ready-lab", guest[] = "/game/ready-thunk";
    char *args[] = {name, guest, nullptr};
    char pid[32];
    snprintf(pid, sizeof(pid), "%d", getppid());
    setenv("FEXDARWIN_SUPERVISOR_PID", pid, 1);
    int status;
    const char *wine = getenv("READY_LAB_WINE");
    if (wine) {
        const char *directory = getenv("READY_LAB_HOME");
        if (!directory || !getenv("READY_LAB_TEST") || role > 1) return 73;
        std::string home = std::string(directory) + "/" + std::to_string(role);
        std::string mounts = "/home=" + home + ";/opt/wine=" + wine +
            ":ro;/test=" + getenv("READY_LAB_TEST") + ":ro";
        setenv("FEXDARWIN_BIND", mounts.c_str(), 1);
        setenv("HOME", home.c_str(), 1);
        setenv("TMPDIR", (home + "/").c_str(), 1);
        char opt[] = "--env", user[] = "HOME=/home", prefix[] = "WINEPREFIX=/home/prefix";
        char page[] = "WINE_HOST_PAGE_SIZE=16384", debug[] = "WINEDEBUG=-all";
        char dlls[] = "WINEDLLOVERRIDES=mscoree,mshtml=d;winemenubuilder.exe=d";
        char loader[] = "/opt/wine/bin/wine", program[] = "Z:\\test\\test.exe";
        char *wineArgs[] = {name, opt, user, opt, prefix, opt, page, opt, debug, opt, dlls, loader, program, nullptr};
        status = run(13, wineArgs, query);
    } else status = run(2, args, query);
    decoder = nullptr;
    if (provider) {
        printf("LOCAL_QUERY role=%u driver_status=%d version=%u\n", role, providerResult.load(), reportedVersion.load());
    }
    printf("THUNK role=%u win64=%d status=%d calls=%u page=%d same_pid=%d\n",
           role, !!wine, status, calls.load(), getpagesize(), owner == getpid());
    fflush(stdout);
    if (provider && providerResult.load() != VK_SUCCESS)
        return status == 39 && calls == 1 ? 39 : 72;
    return status == 37 && calls == (wine ? 1u : 8u) ? 37 : 72;
}
