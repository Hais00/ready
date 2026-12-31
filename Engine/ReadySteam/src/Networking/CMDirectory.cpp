// SPDX-License-Identifier: GPL-3.0-only
#include "Networking/CMDirectory.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <unordered_set>

namespace readysteam::networking {

CMDirectory::CMDirectory(
    const core::Logger* logger,
    std::chrono::seconds cache_ttl,
    std::chrono::seconds bad_server_ttl) noexcept
    : logger_(logger), cache_ttl_(cache_ttl), bad_server_ttl_(bad_server_ttl) {}

bool CMDirectory::is_valid_endpoint(std::string_view endpoint) noexcept {
    if (endpoint.empty() || endpoint.size() > 256) {
        return false;
    }
    for (char ch : endpoint) {
        const unsigned char uc = static_cast<unsigned char>(ch);
        if (std::isalnum(uc) == 0 &&
            ch != '.' && ch != '-' && ch != ':' && ch != '[' && ch != ']') {
            return false;
        }
    }
    return true;
}

std::vector<CMServerEndpoint> CMDirectory::fallback_seeds() {
    return {
        {"cmp1-sea1.steamserver.net:443", "websockets", 1.0},
        {"cmp2-sea1.steamserver.net:443", "websockets", 1.0},
        {"cmp1-iad1.steamserver.net:443", "websockets", 1.0},
        {"cmp1-fra1.steamserver.net:443", "websockets", 1.0},
        {"cmp1-ord1.steamserver.net:443", "websockets", 1.0},
    };
}

bool CMDirectory::parse_directory_json(std::string_view json_text, std::vector<CMServerEndpoint>& out) {
    const nlohmann::json root = nlohmann::json::parse(json_text.begin(), json_text.end(), nullptr, false);
    if (root.is_discarded() || !root.is_object()) {
        return false;
    }
    const auto resp_it = root.find("response");
    if (resp_it == root.end() || !resp_it->is_object()) {
        return false;
    }
    const auto& resp = *resp_it;
    if (!resp.contains("success") || !resp["success"].is_boolean() || !resp["success"].get<bool>()) {
        return false;
    }
    const auto list_it = resp.find("serverlist");
    if (list_it == resp.end() || !list_it->is_array()) {
        return false;
    }

    std::vector<CMServerEndpoint> parsed;
    std::unordered_set<std::string> seen;
    for (const auto& item : *list_it) {
        if (!item.is_object()) {
            continue;
        }
        const auto type_it = item.find("type");
        const auto ep_it = item.find("endpoint");
        if (type_it == item.end() || ep_it == item.end() ||
            !type_it->is_string() || !ep_it->is_string()) {
            continue;
        }
        if (type_it->get_ref<const std::string&>() != "websockets") {
            continue;
        }
        std::string ep = ep_it->get<std::string>();
        if (!is_valid_endpoint(ep)) {
            continue;
        }
        if (ep.find(':') == std::string::npos) {
            ep.append(":443");
        }
        if (!seen.insert(ep).second) {
            continue;
        }

        double load = 0.0;
        if (auto w_it = item.find("wtd_load"); w_it != item.end() && w_it->is_number()) {
            load = w_it->get<double>();
        } else if (auto l_it = item.find("load"); l_it != item.end() && l_it->is_number()) {
            load = l_it->get<double>();
        }

        parsed.push_back(CMServerEndpoint{std::move(ep), "websockets", load});
    }

    if (parsed.empty()) {
        return false;
    }

    std::stable_sort(parsed.begin(), parsed.end(), [](const CMServerEndpoint& a, const CMServerEndpoint& b) {
        return a.weighted_load < b.weighted_load;
    });
    out = std::move(parsed);
    return true;
}

bool CMDirectory::refresh(std::atomic<bool>* cancel_flag) {
    HttpClient client(logger_);
    HttpRequest req;
    req.method = HttpRequest::Method::Get;
    req.url = kDirectoryUrl;
    req.max_response_bytes = 2u * 1024u * 1024u;
    req.connect_timeout = std::chrono::milliseconds(8000);
    req.total_timeout = std::chrono::milliseconds(15000);
    req.cancel_flag = cancel_flag;

    HttpResponse resp = client.execute(req);
    if (resp.error != RS_OK || resp.status_code != 200) {
        if (logger_) {
            logger_->warn(
                "CMDirectory",
                "Failed to query Steam CM directory (http_status=" + std::to_string(resp.status_code) + ")");
        }
        return false;
    }

    std::vector<CMServerEndpoint> parsed;
    const std::string_view body_sv(
        reinterpret_cast<const char*>(resp.body.data()),
        resp.body.size());
    if (!parse_directory_json(body_sv, parsed)) {
        if (logger_) {
            logger_->warn("CMDirectory", "Failed to parse Steam CM directory JSON response");
        }
        return false;
    }

    const auto now = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lock(mutex_);
    servers_.clear();
    servers_.reserve(parsed.size());
    for (auto& s : parsed) {
        servers_.push_back(Entry{std::move(s), false, {}});
    }
    has_cache_ = true;
    last_refresh_ = now;
    cursor_ = 0;

    if (logger_) {
        logger_->info("CMDirectory", "Loaded " + std::to_string(servers_.size()) + " Steam WebSocket CM endpoints");
    }
    return true;
}

std::optional<CMServerEndpoint> CMDirectory::next_endpoint(std::atomic<bool>* cancel_flag) {
    bool needs_refresh = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto now = std::chrono::steady_clock::now();
        if (!has_cache_ || servers_.empty() || (now - last_refresh_) >= cache_ttl_) {
            needs_refresh = true;
        }
    }

    if (needs_refresh) {
        const bool refreshed = refresh(cancel_flag);
        if (!refreshed) {
            std::lock_guard<std::mutex> lock(mutex_);
            if (servers_.empty()) {
                for (auto& seed : fallback_seeds()) {
                    servers_.push_back(Entry{std::move(seed), false, {}});
                }
                cursor_ = 0;
            }
        }
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (servers_.empty()) {
        return std::nullopt;
    }

    const auto now = std::chrono::steady_clock::now();
    // Clear expired bad markers.
    for (auto& entry : servers_) {
        if (entry.has_bad_until && now >= entry.bad_until) {
            entry.has_bad_until = false;
        }
    }

    const size_t n = servers_.size();
    for (size_t i = 0; i < n; ++i) {
        const size_t idx = (cursor_ + i) % n;
        if (!servers_[idx].has_bad_until) {
            cursor_ = (idx + 1) % n;
            return servers_[idx].server;
        }
    }

    // All marked bad: reset and return next in round-robin.
    for (auto& entry : servers_) {
        entry.has_bad_until = false;
    }
    const size_t idx = cursor_ % n;
    cursor_ = (idx + 1) % n;
    return servers_[idx].server;
}

void CMDirectory::mark_bad(std::string_view endpoint) {
    const auto now = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& entry : servers_) {
        if (entry.server.endpoint == endpoint) {
            entry.has_bad_until = true;
            entry.bad_until = now + bad_server_ttl_;
        }
    }
}

void CMDirectory::mark_good(std::string_view endpoint) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& entry : servers_) {
        if (entry.server.endpoint == endpoint) {
            entry.has_bad_until = false;
        }
    }
}

void CMDirectory::clear_cache() {
    std::lock_guard<std::mutex> lock(mutex_);
    servers_.clear();
    has_cache_ = false;
    last_refresh_ = {};
    cursor_ = 0;
}

} // namespace readysteam::networking
