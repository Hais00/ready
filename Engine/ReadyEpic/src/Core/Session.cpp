// SPDX-License-Identifier: GPL-3.0-only
#include "Session.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>

namespace ready::epic {
static_assert(NLOHMANN_JSON_VERSION_MAJOR == 3 && NLOHMANN_JSON_VERSION_MINOR == 11 &&
              NLOHMANN_JSON_VERSION_PATCH == 3, "ReadyEpic uses the pinned JSON header");
namespace {
constexpr std::string_view verifyURL =
    "https://account-public-service-prod03.ol.epicgames.com/account/api/oauth/verify";

bool isASCIIAlphaNumeric(unsigned char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
}

bool isAccountID(std::string_view id) {
    return id.size() == 32 && std::all_of(id.begin(), id.end(), [](unsigned char c) {
        return (c >= 'a' && c <= 'f') || (c >= '0' && c <= '9');
    });
}

bool isBearerValue(std::string_view token) {
    return !token.empty() && token.size() <= 8192 &&
        std::all_of(token.begin(), token.end(), [](unsigned char c) {
            return isASCIIAlphaNumeric(c) || c == '-' || c == '.' || c == '_' ||
                c == '~' || c == '+' || c == '/' || c == '=';
        });
}

bool isEpicURL(std::string_view url) {
    constexpr std::string_view scheme = "https://";
    if (!url.starts_with(scheme) || url.size() > 16384 || url.find('\0') != url.npos ||
        url.find_first_of("\\#\r\n\t ") != url.npos) {
        return false;
    }
    const auto path = url.find('/', scheme.size());
    if (path == url.npos) {
        return false;
    }
    const auto host = url.substr(scheme.size(), path - scheme.size());
    if (host == "epicgames.com" || host == "www.epicgames.com" ||
        host == "launcher-public-service-prod.ak.epicgames.com") {
        return true;
    }
    constexpr std::string_view ol = ".ol.epicgames.com";
    constexpr std::string_view epic = ".on.epicgames.com";
    const auto suffix = host.ends_with(ol) ? ol : epic;
    if (!host.ends_with(suffix) || host.size() <= suffix.size()) {
        return false;
    }
    return std::all_of(host.begin(), host.end(), [](unsigned char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '.';
    });
}

double epochSeconds() {
    return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
}
}

Error::Error(std::string code, std::string message, int status)
    : std::runtime_error(std::move(message)), code(std::move(code)), status(status) {}

std::string urlEncode(std::string_view value) {
    std::string result;
    constexpr char hex[] = "0123456789ABCDEF";
    for (unsigned char c : value) {
        if (isASCIIAlphaNumeric(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            result += static_cast<char>(c);
        } else {
            result += '%';
            result += hex[c >> 4];
            result += hex[c & 15];
        }
    }
    return result;
}

std::string base64(std::string_view value) {
    constexpr char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string result;
    result.reserve(((value.size() + 2) / 3) * 4);
    for (std::size_t offset = 0; offset < value.size(); offset += 3) {
        const auto first = static_cast<unsigned char>(value[offset]);
        const bool hasSecond = offset + 1 < value.size();
        const bool hasThird = offset + 2 < value.size();
        const auto second = hasSecond ? static_cast<unsigned char>(value[offset + 1]) : 0;
        const auto third = hasThird ? static_cast<unsigned char>(value[offset + 2]) : 0;
        result += alphabet[first >> 2];
        result += alphabet[((first & 3) << 4) | (second >> 4)];
        result += hasSecond ? alphabet[((second & 15) << 2) | (third >> 6)] : '=';
        result += hasThird ? alphabet[third & 63] : '=';
    }
    return result;
}

std::string formEncode(const Headers& values) {
    std::string body;
    for (const auto& [key, value] : values) {
        if (!body.empty()) {
            body += '&';
        }
        body += urlEncode(key) + '=' + urlEncode(value);
    }
    return body;
}

bool isProfileID(std::string_view value) {
    if (value.size() != 36) {
        return false;
    }
    for (std::size_t index = 0; index < value.size(); ++index) {
        const auto ch = value[index];
        const bool separator = index == 8 || index == 13 || index == 18 || index == 23;
        if (separator ? ch != '-' : !((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') ||
                                      (ch >= 'A' && ch <= 'F'))) {
            return false;
        }
    }
    return true;
}

std::string stringField(const JSON& object, std::string_view key) {
    if (!object.is_object()) {
        return {};
    }
    const auto it = object.find(key);
    return it != object.end() && it->is_string() ? it->get<std::string>() : std::string{};
}

JSON parseJSON(std::string_view text) {
    auto result = JSON::parse(text, nullptr, false);
    if (result.is_discarded()) {
        throw Error("invalid_response", "Epic returned invalid JSON");
    }
    return result;
}

Session::Session(JSON credentials, Transport transport, Cancelled cancelled, Progress progress)
    : credentials_(std::move(credentials)), transport_(std::move(transport)),
      cancelled_(std::move(cancelled)), progress_(std::move(progress)) {
    if (!credentials_.is_object()) {
        throw Error("authentication_required", "Sign in to Epic first");
    }
}

std::string Session::accountID() const {
    auto id = stringField(credentials_, "account_id");
    if (id.empty()) {
        id = stringField(credentials_, "accountId");
    }
    if (!isAccountID(id)) {
        throw Error("authentication_required", "The Epic account identifier is unavailable");
    }
    return id;
}

JSON Session::credentials() const {
    return credentials_;
}

JSON Session::verify() {
    const auto account = accountID();
    if (!verified_) {
        const auto data = authenticatedJSON("GET", std::string(verifyURL));
        if (stringField(data, "account_id") != account) {
            throw Error("account_changed", "Epic could not verify the current account");
        }
        // OAuth verify supplies expires_in; the local check below also handles
        // callers that already saved expires_at_epoch with their credential.
        const auto expiry = data.find("expires_in");
        if (expiry == data.end() || !expiry->is_number() || expiry->get<double>() <= 60) {
            throw Error("authentication_required", "Refresh the Epic session before continuing");
        }
        auto display = stringField(data, "displayName");
        if (display.empty()) {
            display = stringField(data, "display_name");
        }
        if (!display.empty()) {
            credentials_["displayName"] = display;
        }
        verified_ = true;
    }
    return {{"accountID", account}, {"displayName", stringField(credentials_, "displayName")}};
}

bool Session::cancelled() const {
    return cancelled_ && cancelled_();
}

void Session::checkCancelled() const {
    if (cancelled()) {
        throw Error("cancelled", "Epic request was cancelled");
    }
}

void Session::reportProgress(std::uint64_t written, std::uint64_t total, std::uint64_t network) const {
    if (progress_) {
        progress_(written, total, network);
    }
}

HTTPResponse Session::trustedTransfer(const HTTPRequest& request) {
    checkCancelled();
    auto transfer = request;
    auto supplied = request.cancelled;
    transfer.cancelled = [this, supplied = std::move(supplied)] {
        return cancelled() || (supplied && supplied());
    };
    auto response = transport_(transfer);
    checkCancelled();
    if (response.body.size() > request.maxBytes) {
        throw Error("response_too_large", "Epic response exceeded the size limit");
    }
    return response;
}

HTTPResponse Session::authenticatedHTTP(const HTTPRequest& request) {
    const auto token = stringField(credentials_, "access_token");
    const auto expiry = credentials_.find("expires_at_epoch");
    if (!isBearerValue(token) ||
        (expiry != credentials_.end() && (!expiry->is_number() ||
            !std::isfinite(expiry->get<double>()) || expiry->get<double>() <= epochSeconds() + 60))) {
        throw Error("authentication_required", "Refresh the Epic session before continuing");
    }
    if (!isEpicURL(request.url)) {
        throw Error("invalid_endpoint", "Epic authenticated requests require an Epic HTTPS endpoint");
    }

    auto authorized = request;
    for (const auto& [key, value] : authorized.headers) {
        std::string lower;
        for (const unsigned char c : key) {
            lower += static_cast<char>(c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c);
        }
        if (lower == "authorization" || lower == "host" || lower == "cookie" ||
            lower == "proxy-authorization" || lower == "content-length" || lower == "transfer-encoding") {
            throw Error("invalid_request", "A request header is controlled by ReadyEpic");
        }
    }
    authorized.headers.emplace_back("Authorization", "Bearer " + token);
    auto response = trustedTransfer(authorized);
    if (response.status == 401) {
        throw Error("authentication_required", "Epic authentication expired", response.status);
    }
    if (response.status == 403) {
        throw Error("permission_denied", "Epic denied access", response.status);
    }
    if (response.status == 429) {
        throw Error("rate_limited", "Epic temporarily limited requests", response.status);
    }
    if (response.status < 200 || response.status >= 300) {
        throw Error("http_error", "Epic request failed with HTTP " + std::to_string(response.status),
                    response.status);
    }
    return response;
}

JSON Session::authenticatedJSON(const std::string& method, const std::string& url,
                                const Headers& headers, const std::string& body) {
    auto response = authenticatedHTTP({method, url, headers, body});
    if (response.status == 204 || response.body.empty()) {
        return nullptr;
    }
    return parseJSON(response.body);
}
}
