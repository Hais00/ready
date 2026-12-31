// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <vulkan/vulkan.h>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <functional>

// A guest swapchain's most recent image remains reserved by its WSI.
// After a newer Present the previous image can still be in the encoder.
// Protect it until the Vulkan fence, independently of downstream Metal work.
class ReadyLinuxImageRead {
    mutable std::mutex lock;
    std::condition_variable done;
    VkImage reading{};
    std::function<void()> resume;
public:
    // The callback posts a queued event only. Clearing it under the same
    // lock makes destruction of the Qt receiver safe during teardown.
    void setResume(std::function<void()> notify) {
        std::lock_guard guard(lock);
        resume = std::move(notify);
    }
    void ready() {
        std::lock_guard guard(lock);
        if (resume) resume();
    }
    bool begin(VkImage image) {
        std::lock_guard guard(lock);
        if (!image || reading) return false;
        reading = image;
        return true;
    }
    void end() {
        std::lock_guard guard(lock);
        reading = VK_NULL_HANDLE;
        done.notify_all();
    }
    bool wait(VkImage image, uint64_t timeout) {
        std::unique_lock guard(lock);
        if (reading != image) return true;
        if (!timeout) return false;
        using Ns = std::chrono::nanoseconds;
        if (timeout >= uint64_t(Ns::max().count())) {
            done.wait(guard, [&]{ return reading != image; });
            return true;
        }
        return done.wait_for(guard, Ns(timeout), [&]{ return reading != image; });
    }
};

// One replaceable candidate on the owner thread. Preserve the cadence
// across timer jitter without accumulating debt after a pause.
struct ReadyLinuxMailbox {
    struct Candidate {
        VkImage image{};
        VkFormat format{};
        VkExtent2D extent{};
        uint64_t entered{};
    };
    Candidate pending{};
    uint64_t interval = 0, deadline = 0, offered = 0, replaced = 0, selected = 0;
    void offer(Candidate candidate) {
        if (pending.image) ++replaced;
        pending = candidate;
        ++offered;
    }
    uint64_t delay(uint64_t now) const { return deadline > now ? deadline - now : 0; }
    Candidate take(uint64_t now) {
        auto next = pending;
        if (!next.image) return next;
        pending = {};
        ++selected;
        deadline = (deadline && now >= deadline && now - deadline < interval ? deadline : now) + interval;
        return next;
    }
};
