// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "Protocol/PacketFraming.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <mutex>
#include <unordered_map>

namespace readysteam::protocol {

class JobIdGenerator final {
public:
    explicit JobIdGenerator(uint32_t process_id = 0, uint32_t box_id = 0) noexcept;

    uint64_t next() noexcept;

private:
    uint32_t start_time_sec_{0};
    uint32_t process_id_{0};
    uint32_t box_id_{0};
    std::atomic<uint32_t> sequence_{0};
};

enum class JobStatus {
    Completed,
    TimedOut,
    RemoteFailed,
    Cancelled,
    Disconnected,
};

struct JobResult {
    JobStatus status{JobStatus::Completed};
    DecodedPacket packet;
};

class JobRegistry final {
public:
    using Callback = std::function<void(JobResult&&)>;

    JobRegistry() = default;
    ~JobRegistry();

    JobRegistry(const JobRegistry&) = delete;
    JobRegistry& operator=(const JobRegistry&) = delete;

    bool register_job(uint64_t job_id, std::chrono::milliseconds timeout, Callback callback);
    bool complete(uint64_t job_id, DecodedPacket&& packet);
    bool heartbeat(uint64_t job_id);
    bool fail(uint64_t job_id);
    bool cancel(uint64_t job_id);
    void cancel_all(JobStatus reason = JobStatus::Disconnected);
    size_t sweep_timeouts();
    size_t pending_count() const;

private:
    struct PendingJob {
        std::chrono::milliseconds timeout;
        std::chrono::steady_clock::time_point deadline;
        Callback callback;
    };

    mutable std::mutex mutex_;
    std::unordered_map<uint64_t, PendingJob> jobs_;
};

} // namespace readysteam::protocol
