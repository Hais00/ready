// SPDX-License-Identifier: GPL-3.0-only
#include "Licensing/LicenseList.hpp"

#include "steammessages_clientserver.pb.h"

namespace readysteam::licensing {

void LicenseList::reset() {
    std::lock_guard<std::mutex> lock(mutex_);
    ready_ = false;
    eresult_ = core::EResult::Invalid;
    licenses_.clear();
    cv_.notify_all();
}

void LicenseList::on_packet(const protocol::DecodedPacket& pkt) {
    if (pkt.emsg != protocol::EMsg::ClientLicenseList || !pkt.is_proto) {
        return;
    }

    CMsgClientLicenseList msg;
    if (!msg.ParseFromArray(pkt.body.data(), static_cast<int>(pkt.body.size()))) {
        return;
    }

    std::vector<LicenseEntry> entries;
    entries.reserve(static_cast<size_t>(msg.licenses_size()));
    for (const auto& lic : msg.licenses()) {
        LicenseEntry entry;
        entry.package_id = lic.package_id();
        entry.access_token = lic.access_token();
        entry.flags = lic.flags();
        entry.license_type = lic.license_type();
        entry.change_number = lic.change_number();
        entries.push_back(entry);
    }

    std::lock_guard<std::mutex> lock(mutex_);
    eresult_ = static_cast<core::EResult>(msg.eresult());
    licenses_ = std::move(entries);
    ready_ = true;
    cv_.notify_all();
}

bool LicenseList::is_ready() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return ready_;
}

bool LicenseList::wait_ready(
    std::chrono::milliseconds timeout,
    std::atomic<bool>& cancel_flag,
    core::EResult& out_eresult,
    std::vector<LicenseEntry>& out_licenses) const {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    std::unique_lock<std::mutex> lock(mutex_);
    while (!ready_) {
        if (cancel_flag.load(std::memory_order_acquire)) {
            return false;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            return false;
        }
        const auto step = std::min<std::chrono::milliseconds>(
            std::chrono::milliseconds(50),
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now));
        cv_.wait_for(lock, step);
    }
    out_eresult = eresult_;
    out_licenses = licenses_;
    return true;
}

std::vector<LicenseEntry> LicenseList::snapshot(core::EResult* out_eresult) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (out_eresult) {
        *out_eresult = eresult_;
    }
    return licenses_;
}

} // namespace readysteam::licensing
