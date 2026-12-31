// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "Core/ErrorMapping.hpp"
#include "Protocol/PacketFraming.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <vector>

namespace readysteam::licensing {

struct LicenseEntry {
    uint32_t package_id{0};
    uint64_t access_token{0};
    uint32_t flags{0};
    uint32_t license_type{0};
    int32_t change_number{0};
};

class LicenseList final {
public:
    LicenseList() = default;

    void reset();
    void on_packet(const protocol::DecodedPacket& pkt);

    bool is_ready() const;
    bool wait_ready(
        std::chrono::milliseconds timeout,
        std::atomic<bool>& cancel_flag,
        core::EResult& out_eresult,
        std::vector<LicenseEntry>& out_licenses) const;

    std::vector<LicenseEntry> snapshot(core::EResult* out_eresult = nullptr) const;

private:
    mutable std::mutex mutex_;
    mutable std::condition_variable cv_;
    bool ready_{false};
    core::EResult eresult_{core::EResult::Invalid};
    std::vector<LicenseEntry> licenses_;
};

} // namespace readysteam::licensing
