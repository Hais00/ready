// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "ReadyPresentationPolicy.h"
#include <vulkan/vulkan.h>
#include <algorithm>
#include <array>
#include <condition_variable>
#include <mutex>
#include <new>
#include <thread>

struct ReadyLinuxOutputPolicy {
    bool asynchronous;
    unsigned mode, flight;

    explicit ReadyLinuxOutputPolicy(ReadyPresentationPolicy policy)
    {
        asynchronous = policy.async_mode == READY_ASYNC_ON ||
            (policy.async_mode == READY_ASYNC_AUTO &&
             (policy.mode == READY_MODE_MAILBOX || policy.flight > 1));
        mode = policy.mode == READY_MODE_AUTO ? READY_MODE_FIFO : policy.mode;
        if (!asynchronous && mode == READY_MODE_MAILBOX) mode = READY_MODE_FIFO;
        flight = asynchronous ? (policy.flight ? policy.flight : 2) : 1;
    }
};

// One producer, the resident Vulkan owner. Only one submission may still
// reference a guest VkImage. Early Mailbox protects the selected image
// with its own lease. After the fence, only independent packet/upload
// storage travels to Metal. Limits include work already being decoded.
template<class Frame>
class ReadyLinuxOutputQueue {
public:
    struct Counts {
        uint64_t submitted = 0, delivered = 0, replaced = 0;
        unsigned peak = 0;
        VkResult status = VK_SUCCESS;
    };

    ReadyLinuxOutputQueue() = default;
    ReadyLinuxOutputQueue(const ReadyLinuxOutputQueue &) = delete;
    ~ReadyLinuxOutputQueue() { shutdown(); }

    template<class Pack, class Show>
    bool start(const ReadyLinuxOutputPolicy &policy, Pack pack, Show show)
    {
        if (!policy.asynchronous || !policy.flight || policy.flight > slots.size() || stopped || packer.joinable())
            return false;
        limit = policy.flight;
        mailbox = policy.mode == READY_MODE_MAILBOX;
        try {
            packer = std::thread([this, pack] { work(true, pack); });
            display = std::thread([this, show] { work(false, show); });
            return true;
        } catch (...) {
            shutdown();
            return false;
        }
    }

    // Automatic presentation switches between FIFO and Mailbox with the game's VSync.
    void setMailbox(bool on)
    {
        std::lock_guard lock(mutex);
        if (mailbox == on) return;
        mailbox = on;
        changed.notify_all();
    }

    bool running() const { return packer.joinable(); }

    template<class Submit>
    VkResult submit(Submit submitFrame, bool deferWhenBusy = false)
    {
        std::unique_lock lock(mutex);
        // Selection is still reversible here. Keep the candidate on the
        // owner while a previous encode or a completed packet is outstanding.
        // Never block the owner or replace an already encoded packet.
        if (deferWhenBusy && !stopped && stats.status == VK_SUCCESS &&
            (reading || active == limit || oldest(Ready))) return VK_NOT_READY;
        changed.wait(lock, [&] {
            return stopped || stats.status != VK_SUCCESS ||
                (!reading && (active < limit || (mailbox && active > 1 && oldest(Ready))));
        });
        if (stopped) return VK_ERROR_SURFACE_LOST_KHR;
        if (stats.status != VK_SUCCESS) return stats.status;
        // Never reclaim the slot the decoder has already taken.
        if (active == limit) replace(*oldest(Ready));
        auto &slot = *oldest(Free);
        slot.sequence = ++sequence;
        slot.stage = Recording;
        reading = true;
        ++active;
        stats.peak = std::max(active, stats.peak);
        lock.unlock();
        const auto result = invoke(submitFrame, slot.frame);
        lock.lock();
        if (result == VK_SUCCESS) {
            slot.stage = Submitted;
            ++stats.submitted;
        } else {
            reading = false;
            release(slot);
        }
        changed.notify_all();
        return result;
    }

    Counts drain()
    {
        std::unique_lock lock(mutex);
        changed.wait(lock, [&] { return !active; });
        return stats;
    }

    Counts shutdown()
    {
        const auto result = drain();
        {
            std::lock_guard lock(mutex);
            stopped = true;
            changed.notify_all();
        }
        if (packer.joinable()) packer.join();
        if (display.joinable()) display.join();
        return result;
    }

private:
    enum Stage { Free, Recording, Submitted, Packing, Ready, Decoding };
    struct Slot {
        Frame frame{};
        Stage stage = Free;
        uint64_t sequence = 0;
    };
    std::array<Slot, 3> slots{};
    std::mutex mutex;
    std::condition_variable changed;
    std::thread packer, display;
    unsigned limit = 0, active = 0;
    bool mailbox = false, reading = false, stopped = false;
    uint64_t sequence = 0;
    Counts stats;

    Slot *oldest(Stage stage)
    {
        Slot *first = nullptr;
        for (unsigned i = 0; i < limit; ++i) {
            auto &slot = slots[i];
            if (slot.stage == stage && (!first || slot.sequence < first->sequence)) first = &slot;
        }
        return first;
    }

    void release(Slot &slot)
    {
        slot.stage = Free;
        --active;
    }

    void replace(Slot &slot)
    {
        ++stats.replaced;
        release(slot);
    }

    template<class Task>
    static VkResult invoke(Task &task, Frame &frame) noexcept
    {
        try { return task(frame); }
        catch (const std::bad_alloc &) { return VK_ERROR_OUT_OF_HOST_MEMORY; }
        catch (...) { return VK_ERROR_UNKNOWN; }
    }

    template<class Task>
    void work(bool packing, Task task)
    {
        const auto expected = packing ? Submitted : Ready;
        std::unique_lock lock(mutex);
        for (;;) {
            changed.wait(lock, [&] { return stopped || oldest(expected); });
            if (stopped) return;
            auto &slot = *oldest(expected);
            slot.stage = packing ? Packing : Decoding;
            lock.unlock();
            auto result = invoke(task, slot.frame);
            lock.lock();
            if (packing) reading = false;
            // A presentation already returned to the guest cannot be retried
            // as VK_NOT_READY. Report the first failure at the next present.
            if (result != VK_SUCCESS && stats.status == VK_SUCCESS)
                stats.status = result < 0 ? result : VK_ERROR_SURFACE_LOST_KHR;
            if (packing && stats.status == VK_SUCCESS) {
                if (mailbox) {
                    if (auto *pending = oldest(Ready)) replace(*pending);
                }
                slot.stage = Ready;
            } else {
                if (!packing && result == VK_SUCCESS) ++stats.delivered;
                release(slot);
            }
            changed.notify_all();
        }
    }
};
