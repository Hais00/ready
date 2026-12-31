// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "ContentProvider/CDNClient.hpp"

#include <openssl/crypto.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>

namespace readysteam::content_provider {

// One per CM-approved origin and depot. A GET keeps its immutable snapshot,
// never the refresh mutex. The old value is erased when its last GET ends.
class ChunkAuthorization final {
public:
    struct Ticket {
        CDNAuthToken value;
        rs_error_t status{RS_OK};
        ~Ticket() {
            if (!value.token.empty()) OPENSSL_cleanse(value.token.data(), value.token.size());
        }
    };
    using Snapshot = std::shared_ptr<const Ticket>;

    Snapshot snapshot() {
        std::lock_guard guard(lock_);
        // Share a failed refresh with late arrivals too, but let a long
        // installation recover from a temporary origin failure.
        if (current_->status != RS_OK && Clock::now() >= retry_)
            current_ = std::make_shared<Ticket>();
        return current_;
    }

    template<class Authenticate>
    Snapshot refresh(const Snapshot& stale, std::atomic<bool>& cancel, Authenticate authenticate) {
        std::lock_guard guard(lock_);
        if (current_ != stale || current_->status != RS_OK || cancel.load(std::memory_order_acquire))
            return current_;
        auto next = std::make_shared<Ticket>();
        next->status = authenticate(next->value);
        // Success and failure both advance the generation. A worker
        // finishing an old request will observe the same result.
        if (next->status != RS_OK) retry_ = Clock::now() + std::chrono::seconds(5);
        current_ = std::move(next);
        return current_;
    }

private:
    using Clock = std::chrono::steady_clock;
    std::mutex lock_;
    Snapshot current_{std::make_shared<Ticket>()};
    Clock::time_point retry_{};
};

} // namespace readysteam::content_provider
