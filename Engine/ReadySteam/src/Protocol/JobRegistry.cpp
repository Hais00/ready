// SPDX-License-Identifier: GPL-3.0-only
#include "Protocol/JobRegistry.hpp"

#include <algorithm>
#include <vector>

namespace readysteam::protocol {

namespace {

// 2005-01-01T00:00:00Z in Unix epoch seconds.
constexpr int64_t kSteamEpochUnixSec = 1104537600LL;

} // namespace

JobIdGenerator::JobIdGenerator(uint32_t process_id, uint32_t box_id) noexcept
    : process_id_(process_id & 0xFu), box_id_(box_id & 0x3FFu) {
    const auto now_sec = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    const int64_t delta = std::max<int64_t>(0, now_sec - kSteamEpochUnixSec);
    start_time_sec_ = static_cast<uint32_t>(delta & 0x3FFFFFFFULL);
}

uint64_t JobIdGenerator::next() noexcept {
    uint32_t seq = (sequence_.fetch_add(1u, std::memory_order_relaxed) + 1u) & 0xFFFFFu;
    if (seq == 0u) {
        seq = (sequence_.fetch_add(1u, std::memory_order_relaxed) + 1u) & 0xFFFFFu;
        if (seq == 0u) {
            seq = 1u;
        }
    }
    const uint64_t gid =
        (static_cast<uint64_t>(seq) & 0xFFFFFULL) |
        ((static_cast<uint64_t>(start_time_sec_) & 0x3FFFFFFFULL) << 20) |
        ((static_cast<uint64_t>(process_id_) & 0xFULL) << 50) |
        ((static_cast<uint64_t>(box_id_) & 0x3FFULL) << 54);
    return gid;
}

JobRegistry::~JobRegistry() {
    cancel_all(JobStatus::Cancelled);
}

bool JobRegistry::register_job(uint64_t job_id, std::chrono::milliseconds timeout, Callback callback) {
    if (job_id == kInvalidJobId || !callback) {
        return false;
    }
    if (timeout.count() <= 0) {
        timeout = std::chrono::seconds(10);
    }
    const auto now = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lock(mutex_);
    auto [it, inserted] = jobs_.emplace(
        job_id,
        PendingJob{timeout, now + timeout, std::move(callback)});
    return inserted;
}

bool JobRegistry::complete(uint64_t job_id, DecodedPacket&& packet) {
    if (job_id == kInvalidJobId) {
        return false;
    }
    Callback cb;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = jobs_.find(job_id);
        if (it == jobs_.end()) {
            return false;
        }
        cb = std::move(it->second.callback);
        jobs_.erase(it);
    }
    if (cb) {
        cb(JobResult{JobStatus::Completed, std::move(packet)});
    }
    return true;
}

bool JobRegistry::heartbeat(uint64_t job_id) {
    if (job_id == kInvalidJobId) {
        return false;
    }
    const auto now = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = jobs_.find(job_id);
    if (it == jobs_.end()) {
        return false;
    }
    it->second.deadline = now + it->second.timeout;
    return true;
}

bool JobRegistry::fail(uint64_t job_id) {
    if (job_id == kInvalidJobId) {
        return false;
    }
    Callback cb;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = jobs_.find(job_id);
        if (it == jobs_.end()) {
            return false;
        }
        cb = std::move(it->second.callback);
        jobs_.erase(it);
    }
    if (cb) {
        cb(JobResult{JobStatus::RemoteFailed, {}});
    }
    return true;
}

bool JobRegistry::cancel(uint64_t job_id) {
    if (job_id == kInvalidJobId) {
        return false;
    }
    Callback cb;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = jobs_.find(job_id);
        if (it == jobs_.end()) {
            return false;
        }
        cb = std::move(it->second.callback);
        jobs_.erase(it);
    }
    if (cb) {
        cb(JobResult{JobStatus::Cancelled, {}});
    }
    return true;
}

void JobRegistry::cancel_all(JobStatus reason) {
    std::vector<Callback> callbacks;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        callbacks.reserve(jobs_.size());
        for (auto& [id, job] : jobs_) {
            if (job.callback) {
                callbacks.push_back(std::move(job.callback));
            }
        }
        jobs_.clear();
    }
    for (auto& cb : callbacks) {
        cb(JobResult{reason, {}});
    }
}

size_t JobRegistry::sweep_timeouts() {
    const auto now = std::chrono::steady_clock::now();
    std::vector<Callback> expired;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto it = jobs_.begin(); it != jobs_.end();) {
            if (now >= it->second.deadline) {
                if (it->second.callback) {
                    expired.push_back(std::move(it->second.callback));
                }
                it = jobs_.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (auto& cb : expired) {
        cb(JobResult{JobStatus::TimedOut, {}});
    }
    return expired.size();
}

size_t JobRegistry::pending_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return jobs_.size();
}

} // namespace readysteam::protocol
