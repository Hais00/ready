// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "Core/Logging.hpp"
#include "Networking/SteamCMClient.hpp"
#include "Protocol/KeyValue.hpp"
#include "Protocol/PacketFraming.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace readysteam::library {

struct PICSQuery {
    uint32_t id{0};
    uint64_t access_token{0};
};

struct PICSAccessTokens {
    std::unordered_map<uint32_t, uint64_t> app_tokens;
    std::unordered_map<uint32_t, uint64_t> package_tokens;
};

struct PICSAppRecord {
    uint32_t app_id{0};
    uint32_t change_number{0};
    bool missing_token{false};
    protocol::KeyValue kv;
};

struct PICSPackageRecord {
    uint32_t package_id{0};
    uint32_t change_number{0};
    bool missing_token{false};
    protocol::KeyValue kv;
};

struct PICSProductInfoResult {
    std::unordered_map<uint32_t, PICSAppRecord> apps;
    std::unordered_map<uint32_t, PICSPackageRecord> packages;
    std::vector<uint32_t> unknown_apps;
    std::vector<uint32_t> unknown_packages;
};

class PICSBasic final {
public:
    explicit PICSBasic(const core::Logger* logger = nullptr) noexcept : logger_(logger) {}
    ~PICSBasic();

    void reset();
    bool on_product_info_response(const protocol::DecodedPacket& pkt);

    bool fetch_access_tokens(
        networking::SteamCMClient& cm_client,
        const std::vector<uint32_t>& app_ids,
        const std::vector<uint32_t>& package_ids,
        PICSAccessTokens& out,
        std::atomic<bool>& cancel_flag,
        std::chrono::milliseconds timeout = std::chrono::seconds(15));

    bool fetch_product_info(
        networking::SteamCMClient& cm_client,
        const std::vector<PICSQuery>& app_queries,
        const std::vector<PICSQuery>& package_queries,
        PICSProductInfoResult& out,
        std::atomic<bool>& cancel_flag,
        std::chrono::milliseconds timeout = std::chrono::seconds(20));

private:
    struct PendingRequest {
        std::mutex mutex;
        std::condition_variable cv;
        bool complete{false};
        bool aborted{false};
        PICSProductInfoResult result;
    };

    const core::Logger* logger_{nullptr};
    std::mutex pending_mutex_;
    std::unordered_map<uint64_t, std::shared_ptr<PendingRequest>> pending_;
};

} // namespace readysteam::library
