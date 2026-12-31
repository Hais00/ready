// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <vulkan/vulkan_core.h>
#include <algorithm>
#include <chrono>
#include <functional>
#include <mutex>

// Takes the lock around the guest's objects. A game that records on many threads takes it for each
// command, and keeps it for less than a microsecond. Putting a thread to sleep and waking it costs
// far more, and with nine of them that was most of a frame. So a thread tries again for a few
// microseconds first, and sleeps only behind a longer holder, such as a submission.
inline void readyLinuxEnter(std::unique_lock<std::mutex> &gate)
{
    for (unsigned round = 0; round < 64; ++round) {
        if (gate.try_lock()) return;
        // Longer pauses with each round, to leave the holder its cache line.
        for (unsigned pause = 0; pause <= round; ++pause) __asm__ volatile("isb");
    }
    gate.lock();
}

// Keep progress possible on other guest threads. Long waits are still
// driver waits, with cancellation checked between slices. A timeout is
// never a fence signal. Only the driver may report successful completion.
template<class DriverWait>
VkResult readyLinuxWait(std::unique_lock<std::mutex> &gate, uint64_t timeout,
                        const std::function<bool()> &cancelled, DriverWait wait)
{
    using namespace std::chrono;
    constexpr uint64_t quantum = 100000000; // Vulkan timeouts are in ns.
    struct Relock {
        std::unique_lock<std::mutex> &gate;
        ~Relock() { readyLinuxEnter(gate); }
    };
    gate.unlock();
    Relock restore{gate};
    if (!cancelled) return wait(timeout);
    if (cancelled()) return VK_ERROR_DEVICE_LOST;
    if (timeout <= quantum) return wait(timeout);
    const auto start = steady_clock::now();
    uint64_t remaining = timeout;
    for (;;) {
        const auto result = wait(std::min(remaining, quantum));
        if (result != VK_TIMEOUT) return result;
        if (cancelled()) return VK_ERROR_DEVICE_LOST;
        if (timeout == UINT64_MAX) continue;
        const auto elapsed = uint64_t(duration_cast<nanoseconds>(steady_clock::now() - start).count());
        if (elapsed >= timeout) return VK_TIMEOUT;
        remaining = timeout - elapsed;
    }
}
