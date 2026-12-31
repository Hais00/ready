// SPDX-License-Identifier: GPL-3.0-only
#include "Session.hpp"

#include <curl/curl.h>

#include <algorithm>
#include <limits>
#include <memory>

namespace ready::epic {
namespace {
constexpr std::size_t maxHeaderBytes = 64 * 1024;
constexpr std::size_t maxRequestBytes = 16 * 1024 * 1024;
constexpr std::size_t maxResponseBytes = 64 * 1024 * 1024;

struct Transfer {
    HTTPResponse result{};
    std::size_t limit;
    std::size_t headerBytes = 0;
    bool limitExceeded = false;
};

std::size_t appendBody(char* data, std::size_t size, std::size_t count, void* context) noexcept {
    auto& transfer = *static_cast<Transfer*>(context);
    if (size != 0 && count > (transfer.limit - transfer.result.body.size()) / size) {
        transfer.limitExceeded = true;
        return 0;
    }
    const auto bytes = size * count;
    try {
        transfer.result.body.append(data, bytes);
    } catch (...) {
        return 0;
    }
    return bytes;
}

std::size_t appendHeader(char* data, std::size_t size, std::size_t count, void* context) noexcept {
    auto& transfer = *static_cast<Transfer*>(context);
    if (size != 0 && count > (maxHeaderBytes - transfer.headerBytes) / size) {
        transfer.limitExceeded = true;
        return 0;
    }
    const auto bytes = size * count;
    transfer.headerBytes += bytes;
    const std::string_view line(data, bytes);
    if (line.starts_with("HTTP/")) {
        transfer.result.headers.clear();
    }
    const auto colon = line.find(':');
    if (colon != line.npos) {
        const auto first = line.find_first_not_of(" \t", colon + 1);
        const auto last = line.find_last_not_of("\r\n \t");
        try {
            transfer.result.headers.emplace_back(line.substr(0, colon),
                first == line.npos || first > last ? std::string_view{} :
                line.substr(first, last - first + 1));
        } catch (...) {
            return 0;
        }
    }
    return bytes;
}

int checkCancellation(void* data, curl_off_t, curl_off_t, curl_off_t, curl_off_t) noexcept {
    const auto& cancelled = *static_cast<const Cancelled*>(data);
    try {
        return cancelled && cancelled() ? 1 : 0;
    } catch (...) {
        return 1;
    }
}

bool validHTTPSURL(std::string_view url) {
    constexpr std::string_view scheme = "https://";
    if (!url.starts_with(scheme) || url.find_first_of("\\#\r\n\t ") != url.npos ||
        url.find('\0') != url.npos) {
        return false;
    }
    auto host = url.substr(scheme.size());
    host = host.substr(0, host.find_first_of("/?"));
    if (host.ends_with(":443")) {
        host.remove_suffix(4);
    }
    if (host.size() < 4 || host.find('.') == host.npos || host.front() == '.' || host.back() == '.') {
        return false;
    }
    bool hasAlpha = false;
    for (unsigned char c : host) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')) {
            hasAlpha = true;
        } else if (c != '.' && c != '-' && (c < '0' || c > '9')) {
            return false;
        }
    }
    return hasAlpha;
}

bool validHeaderName(std::string_view key) {
    return !key.empty() && std::all_of(key.begin(), key.end(), [](unsigned char c) {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '-';
    });
}

bool validHeaderValue(std::string_view value) {
    return std::all_of(value.begin(), value.end(), [](unsigned char c) {
        return (c >= 32 && c != 127) || c == '\t';
    });
}
}

HTTPResponse systemHTTPS(const HTTPRequest& request) {
    const auto& method = request.method;
    if ((method != "GET" && method != "HEAD" && method != "POST" && method != "PUT" &&
         method != "PATCH" && method != "DELETE") ||
        request.url.size() > 16384 || !validHTTPSURL(request.url) ||
        request.body.size() > maxRequestBytes || request.maxBytes > maxResponseBytes) {
        throw Error("invalid_request", "Invalid Epic HTTPS request");
    }

    if (request.cancelled && request.cancelled()) {
        throw Error("cancelled", "Epic request was cancelled");
    }
    static const auto initialized = curl_global_init(CURL_GLOBAL_DEFAULT);
    if (initialized != CURLE_OK) {
        throw Error("network_error", "Unable to initialize the Epic HTTPS transport");
    }
    using Handle = std::unique_ptr<CURL, decltype(&curl_easy_cleanup)>;
    // Keep connection state only on a worker's anonymous chunk transport.
    // curl_easy_reset clears request state but preserves that worker's TLS
    // sessions and connections. Authenticated requests always get new handles.
    thread_local Handle cdn(nullptr, curl_easy_cleanup);
    Handle isolated(nullptr, curl_easy_cleanup);
    const bool reusable = request.reuseCDNConnection && method == "GET" && request.headers.empty() &&
        request.body.empty();
    auto& owner = reusable ? cdn : isolated;
    if (!owner) owner.reset(curl_easy_init());
    if (!owner) throw Error("network_error", "Unable to initialize an Epic HTTPS request");
    auto* curl = owner.get();
    curl_easy_reset(curl);
    std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> headers(nullptr, curl_slist_free_all);
    const auto append = [&](const std::string& header) {
        auto* next = curl_slist_append(headers.get(), header.c_str());
        if (!next) {
            throw Error("network_error", "Unable to initialize the Epic request headers");
        }
        headers.release();
        headers.reset(next);
    };
    append("Accept: application/json");
    bool hasUserAgent = false;
    std::size_t totalHeaderBytes = 0;
    for (const auto& [key, value] : request.headers) {
        if (!validHeaderName(key) || !validHeaderValue(value) ||
            key.size() > maxHeaderBytes || value.size() > maxHeaderBytes ||
            (totalHeaderBytes += key.size() + value.size() + 2) > maxHeaderBytes) {
            throw Error("invalid_request", "Invalid Epic request header");
        }
        if (key.size() == 10 && std::equal(key.begin(), key.end(), "user-agent",
                                           [](unsigned char a, char b) {
                                               return (a >= 'A' && a <= 'Z' ? a + ('a' - 'A') : a) == b;
                                           })) {
            hasUserAgent = true;
        }
        append(key + ": " + value);
    }

    Transfer transfer{HTTPResponse{}, request.maxBytes};
    const auto set = [&](CURLoption option, auto value) {
        if (curl_easy_setopt(curl, option, value) != CURLE_OK) {
            throw Error("network_error", "Unable to configure Epic HTTPS");
        }
    };
    set(CURLOPT_URL, request.url.c_str());
    set(CURLOPT_CUSTOMREQUEST, method.c_str());
    set(CURLOPT_HTTPHEADER, headers.get());
    if (!hasUserAgent) {
        set(CURLOPT_USERAGENT, "Ready/1 (ReadyEpic)");
    }
#if LIBCURL_VERSION_NUM >= 0x075500
    set(CURLOPT_PROTOCOLS_STR, "https");
#else
    set(CURLOPT_PROTOCOLS, static_cast<long>(CURLPROTO_HTTPS));
#endif
    set(CURLOPT_FOLLOWLOCATION, 0L);
    set(CURLOPT_PROXY, "");
    set(CURLOPT_SSL_VERIFYPEER, 1L);
    set(CURLOPT_SSL_VERIFYHOST, 2L);
    set(CURLOPT_SSLVERSION, static_cast<long>(CURL_SSLVERSION_TLSv1_2));
    set(CURLOPT_CONNECTTIMEOUT, 10L);
    // Manifest and chunk responses can take longer than a small JSON
    // request on a slow link. Bound idle time and total time separately.
    // Keep cancellation active and retain the independent size limit.
    const bool transferData = request.headers.empty() &&
        (method == "GET" || method == "PUT") && (reusable || request.maxBytes >= 4 * 1024 * 1024 || !request.body.empty());
    set(CURLOPT_TIMEOUT, transferData ? 300L : 30L);
    if (transferData) {
        set(CURLOPT_LOW_SPEED_LIMIT, 1024L);
        set(CURLOPT_LOW_SPEED_TIME, 30L);
    }
    set(CURLOPT_NOSIGNAL, 1L);
    if (reusable) set(CURLOPT_MAXCONNECTS, 4L);
    set(CURLOPT_ACCEPT_ENCODING, "");
    if (request.cancelled) {
        set(CURLOPT_NOPROGRESS, 0L);
        set(CURLOPT_XFERINFOFUNCTION, checkCancellation);
        set(CURLOPT_XFERINFODATA, &request.cancelled);
    }
    set(CURLOPT_WRITEFUNCTION, appendBody);
    set(CURLOPT_WRITEDATA, &transfer);
    set(CURLOPT_HEADERFUNCTION, appendHeader);
    set(CURLOPT_HEADERDATA, &transfer);
    if (method == "HEAD") {
        set(CURLOPT_NOBODY, 1L);
    } else if (!request.body.empty() || method == "POST" || method == "PUT" || method == "PATCH") {
        set(CURLOPT_POSTFIELDS, request.body.data());
        set(CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(request.body.size()));
    }
    const auto result = curl_easy_perform(curl);
    if (result == CURLE_ABORTED_BY_CALLBACK) {
        throw Error("cancelled", "Epic request was cancelled");
    }
    if (transfer.limitExceeded) {
        throw Error("response_too_large", "Epic response exceeded the size limit");
    }
    long status = 0;
    if (result != CURLE_OK || curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status) != CURLE_OK ||
        status < 100 || status > 599) {
        throw Error("network_error", "Epic HTTPS request failed or timed out");
    }
    transfer.result.status = static_cast<int>(status);
    return std::move(transfer.result);
}
}
