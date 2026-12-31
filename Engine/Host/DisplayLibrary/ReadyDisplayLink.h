// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <future>
#include <mutex>
#include <thread>
#include <utility>
#include <stdexcept>
#ifdef __APPLE__
#include <pthread.h>
#endif

// One driver thread for the lifetime of the display. The owner polls the
// future from its event loop. There is no queue of overdue probes, even if
// a Linux driver call stops returning.
template<class Result>
class ReadyDisplayIO {
    using Job = std::packaged_task<Result()>;
    std::mutex mutex;
    std::condition_variable changed;
    Job job;
    bool stopping = false;
    std::future<Result> pending;
    std::thread worker;

    void run() {
#ifdef __APPLE__
        pthread_setname_np("ready.display.io");
#endif
        for (;;) {
            Job current;
            {
                std::unique_lock lock(mutex);
                changed.wait(lock, [&]{ return stopping || job.valid(); });
                if (stopping && !job.valid()) return;
                current.swap(job);
            }
            current(); // exceptions travel back to the display owner
        }
    }

public:
    ReadyDisplayIO() : worker([this]{ run(); }) {}
    ReadyDisplayIO(const ReadyDisplayIO &) = delete;
    ~ReadyDisplayIO() {
        {
            std::lock_guard lock(mutex);
            stopping = true;
        }
        changed.notify_one();
        worker.join();
    }
    bool busy() const { return pending.valid(); }
    bool finished() const {
        return busy() && pending.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready;
    }
    template<class Work>
    bool start(Work work) {
        if (busy()) return false;
        Job next(std::move(work));
        pending = next.get_future();
        {
            std::lock_guard lock(mutex);
            next.swap(job);
        }
        changed.notify_one();
        return true;
    }
    Result take() {
        if (!finished()) throw std::logic_error("display request still running");
        return pending.get();
    }
};

// All times use the owner's monotonic clock. Loss of signal suspends the
// existing scene. Never initiate Vulkan discovery while the sink is absent.
class ReadyDisplayLink {
public:
    enum class Action { Hold, Draw, Hide, Show, Reconnect };
private:
    int64_t firstBad = -1;
    int64_t awakeSince = -1;
    int64_t candidateSince = -1;
    uint32_t candidate = 0;
    unsigned good = 0;
    bool visible = false;
    bool interrupted = false;

public:
    bool suspended() const { return firstBad >= 0; }
    bool attached() const { return visible; }
    void stall(int64_t now) {
        visible = false;
        good = 0;
        if (firstBad < 0) firstBad = now;
    }

    // A successful DRM probe has already read the available timings.
    // Only the fallback AUX path needs additional receiver settling.
    bool stableReceiver(uint32_t id, bool responding, int64_t now, bool drm = false) {
        if (drm) return responding;
        if (!responding || candidate != id || candidateSince < 0) {
            candidate = id;
            candidateSince = responding ? now : -1;
            return false;
        }
        return now - candidateSince >= 1600;
    }

    int checkIntervalMs(bool drm, bool submitted) const {
        if (!drm || !submitted || suspended()) return 550;
        return visible ? 5000 : 50;
    }

    Action sample(int64_t now, bool responding, bool locked) {
        if (responding && locked) {
            firstBad = awakeSince = -1;
            interrupted = false;
            if (!visible && ++good >= 3) {
                visible = true;
                return Action::Show;
            }
            return Action::Draw;
        }
        good = 0;
        if (firstBad < 0) firstBad = now;
        if (!responding) {
            interrupted = true;
            awakeSince = -1;
        } else if (awakeSince < 0) {
            awakeSince = now;
        }
        if (visible && now - firstBad >= 550) {
            visible = false;
            return Action::Hide;
        }
        // Give HPD retraining time. Cold power restoration requires a
        // new modeset only if the previous output did not relock itself.
        if (responding && now - awakeSince >= (interrupted ? 3000 : 10000))
            return Action::Reconnect;
        return Action::Hold;
    }
};

// DRM reports edges, not a durable connector state. Coalesce bursts, then
// force one GETCONNECTOR. Initial discovery is immediate. The counter can
// wrap and the kernel can emit events while a previous query is in flight.
class ReadyDrmEvents {
    bool initialized = false;
    unsigned seen = 0;
    int64_t due = -1;
public:
    bool observe(unsigned generation, int64_t now) {
        if (!initialized || seen != generation) {
            due = initialized ? now + 750 : now;
            initialized = true;
            seen = generation;
        }
        return due >= 0 && now >= due;
    }
    void consumed() { due = -1; }
    bool settling() const { return due >= 0; }
};
