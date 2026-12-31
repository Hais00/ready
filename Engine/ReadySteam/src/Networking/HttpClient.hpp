// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "Core/Logging.hpp"

#include <ReadySteam/ReadySteamTypes.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace readysteam::networking {

struct HttpRequest {
    enum class Method {
        Get,
        Put,
        Post,
        Head,
    };

    Method method{Method::Get};
    std::string url;
    std::vector<std::pair<std::string, std::string>> headers;
    std::span<const uint8_t> body;

    size_t max_response_bytes{16u * 1024u * 1024u};
    size_t max_request_bytes{100u * 1024u * 1024u + 1024u};
    std::chrono::milliseconds connect_timeout{10000};
    std::chrono::milliseconds total_timeout{30000};

    bool follow_redirects{true};
    bool no_proxy{false};
    bool no_cookies{true};
    bool allow_insecure_http_for_tests{false};

    std::atomic<bool>* cancel_flag{nullptr};
    bool reuse_chunk_connection{false};
};

struct HttpResponse {
    rs_error_t error{RS_OK};
    long status_code{0};
    uint32_t retry_after_sec{0};
    std::vector<uint8_t> body;
    std::string content_type;
};

class HttpClient final {
public:
    explicit HttpClient(const core::Logger* logger = nullptr) noexcept;
    ~HttpClient() = default;

    HttpClient(const HttpClient&) = delete;
    HttpClient& operator=(const HttpClient&) = delete;

    HttpResponse execute(const HttpRequest& request) const;

    static std::string extract_hostname(std::string_view url);

private:
    const core::Logger* logger_{nullptr};
};

} // namespace readysteam::networking
