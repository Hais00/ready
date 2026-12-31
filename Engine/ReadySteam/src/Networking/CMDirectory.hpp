// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "Core/Logging.hpp"
#include "Networking/HttpClient.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace readysteam::networking {

struct CMServerEndpoint {
    std::string endpoint; // host:port
    std::string type;     // "websockets"
    double weighted_load{0.0};

    std::string websocket_url() const {
        return "wss://" + endpoint + "/cmsocket/";
    }
};

class CMDirectory final {
public:
    static constexpr const char* kDirectoryUrl =
        "https://api.steampowered.com/ISteamDirectory/GetCMListForConnect/v1/?cellid=0&cmtype=websockets";

    explicit CMDirectory(
        const core::Logger* logger = nullptr,
        std::chrono::seconds cache_ttl = std::chrono::hours(6),
        std::chrono::seconds bad_server_ttl = std::chrono::minutes(5)) noexcept;

    bool refresh(std::atomic<bool>* cancel_flag = nullptr);
    std::optional<CMServerEndpoint> next_endpoint(std::atomic<bool>* cancel_flag = nullptr);

    void mark_bad(std::string_view endpoint);
    void mark_good(std::string_view endpoint);
    void clear_cache();

    static bool parse_directory_json(std::string_view json_text, std::vector<CMServerEndpoint>& out);
    static std::vector<CMServerEndpoint> fallback_seeds();

private:
    struct Entry {
        CMServerEndpoint server;
        bool has_bad_until{false};
        std::chrono::steady_clock::time_point bad_until{};
    };

    static bool is_valid_endpoint(std::string_view endpoint) noexcept;

    const core::Logger* logger_{nullptr};
    std::chrono::seconds cache_ttl_;
    std::chrono::seconds bad_server_ttl_;

    mutable std::mutex mutex_;
    std::vector<Entry> servers_;
    bool has_cache_{false};
    std::chrono::steady_clock::time_point last_refresh_{};
    size_t cursor_{0};
};

} // namespace readysteam::networking
