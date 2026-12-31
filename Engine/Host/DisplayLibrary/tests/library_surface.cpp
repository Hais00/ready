// SPDX-License-Identifier: GPL-3.0-only
// One original synthetic producer per exec. A CPU Vulkan driver runs
// entirely in this process. No OpenPCI, Qt, Wine, LKL, or display handle.
#define VK_NO_PROTOTYPES
#include "../ReadyLibraryChannel.h"
#include <vulkan/vulkan_core.h>
#include <array>
#include <chrono>
#include <cstring>
#include <dlfcn.h>
#include <filesystem>
#include <mach-o/dyld.h>
#include <poll.h>
#include <thread>
#include <time.h>

using namespace ready::library;
using Clock = std::chrono::steady_clock;
static ClientChannel channel;
static PFN_vkGetInstanceProcAddr dispatch;
static Clock::time_point deadline;
static uint64_t first, last;
static unsigned role;

extern "C" int ready_triangle(unsigned role, unsigned frames, unsigned draws);
extern "C" PFN_vkVoidFunction vkGetInstanceProcAddr(VkInstance instance, const char *name)
{
    return dispatch(instance, name);
}

extern "C" int32_t ready_local_frame_v1(const void *rgba, uint32_t width, uint32_t height,
                                       uint32_t stride, uint64_t sequence)
{
    if (width != 64 || height != 64 || stride != 256) return 1;
    // Keep both deterministic streams running while the controller opens
    // and closes the real menu. No acknowledgements or per-frame requests.
    std::array<uint8_t, 64 * 64 * 4> bgra;
    const auto *pixels = static_cast<const uint8_t *>(rgba);
    for (size_t i = 0; i < bgra.size(); i += 4) {
        bgra[i + 0] = pixels[i + 2];
        bgra[i + 1] = pixels[i + 1];
        bgra[i + 2] = pixels[i + 0];
        bgra[i + 3] = pixels[i + 3];
    }
    const auto now = Clock::now();
    if (!first) {
        first = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        deadline = now;
    }
    deadline = std::max(deadline, now);
    std::this_thread::sleep_until(deadline);
    deadline += std::chrono::nanoseconds(1000000000 / 120);
    last = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    return channel.publish({bgra.data(), width, height, stride, 0, bgra.size(), sequence}) ? 0 : 1;
}

int main(int argc, char **argv)
{
    if (argc != 3 || (std::strcmp(argv[2], "0") && std::strcmp(argv[2], "1"))) return 2;
    uint32_t length = 0;
    _NSGetExecutablePath(nullptr, &length);
    std::vector<char> path(length);
    if (_NSGetExecutablePath(path.data(), &length)) return 3;
    const auto dir = std::filesystem::canonical(path.data()).parent_path();
    std::string error;
    channel = ClientChannel::connectFromArguments(argc, argv, error, (dir / "ReadyEngine").string());
    if (!channel || channel.width() != 64 || channel.height() != 64) return 4;
    void *lib = dlopen((dir / "libvk_swiftshader.dylib").c_str(), RTLD_LOCAL | RTLD_NOW | RTLD_FIRST);
    if (!lib) return 5;
    dispatch = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(lib, "vkGetInstanceProcAddr"));
    if (!dispatch) return 6;
    role = unsigned(argv[2][0] - '0');
    bool started = false;
    for (;;) {
        pollfd event{channel.eventFd(), short(POLLIN | (channel.wantsWrite() ? POLLOUT : 0)), 0};
        const int n = poll(&event, 1, 20000);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return 7;
        std::vector<ControlMessage> messages;
        if (!channel.pump(messages)) return started ? 0 : 8;
        for (const auto &message : messages) {
            if (started || message.kind != 1 || message.data != "start") return 9;
            started = true;
            if (ready_triangle(role, 120, 1) != 39 || !first || last <= first) return 10;
            if (channel.sendControl({2, std::to_string(first) + " " + std::to_string(last)}) !=
                    SendResult::accepted) return 11;
        }
    }
}
