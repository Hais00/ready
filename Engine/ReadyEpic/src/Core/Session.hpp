// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

namespace ready::epic {
using JSON = nlohmann::json;
using Headers = std::vector<std::pair<std::string, std::string>>;

using Cancelled = std::function<bool()>;
using Progress = std::function<void(std::uint64_t, std::uint64_t, std::uint64_t)>;

struct HTTPRequest {
    std::string method;
    std::string url;
    Headers headers;
    std::string body;
    std::size_t maxBytes = 16 * 1024 * 1024;
    Cancelled cancelled{};
    bool reuseCDNConnection = false;
};

struct HTTPResponse {
    int status;
    Headers headers;
    std::string body;
};

using Transport = std::function<HTTPResponse(const HTTPRequest&)>;

struct Error : std::runtime_error {
    std::string code;
    int status;

    Error(std::string code, std::string message, int status = 0);
};

std::string urlEncode(std::string_view value);
std::string base64(std::string_view value);
std::string formEncode(const Headers& values);
bool isProfileID(std::string_view value);
std::string stringField(const JSON& object, std::string_view key);
JSON parseJSON(std::string_view text);
HTTPResponse systemHTTPS(const HTTPRequest& request);

class Session {
public:
    explicit Session(JSON credentials, Transport transport = systemHTTPS,
                     Cancelled cancelled = {}, Progress progress = {});

    // Check release and service identity before any account-scoped operation.
    JSON verify();

    JSON authenticatedJSON(const std::string& method, const std::string& url,
                           const Headers& headers = {}, const std::string& body = {});
    HTTPResponse authenticatedHTTP(const HTTPRequest& request);
    HTTPResponse trustedTransfer(const HTTPRequest& request);
    bool cancelled() const;
    void checkCancelled() const;
    void reportProgress(std::uint64_t written, std::uint64_t total, std::uint64_t network) const;
    JSON credentials() const;
    std::string accountID() const;

private:
    JSON credentials_;
    Transport transport_;
    Cancelled cancelled_;
    Progress progress_;
    bool verified_ = false;
};
}
