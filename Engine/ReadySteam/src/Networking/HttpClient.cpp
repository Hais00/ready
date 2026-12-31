// SPDX-License-Identifier: GPL-3.0-only
#include "Networking/HttpClient.hpp"
#include "Core/StringUtils.hpp"

#if defined(__APPLE__)
#  include "Darwin/DarwinTlsTrust.hpp"
#endif

#include <curl/curl.h>
#include <openssl/ssl.h>

#include <algorithm>
#include <charconv>
#include <cstring>
#include <limits>
#include <mutex>

namespace readysteam::networking {

namespace {

void ensure_curl_global_init() {
    static std::once_flag once;
    std::call_once(once, []() {
        curl_global_init(CURL_GLOBAL_DEFAULT);
    });
}

struct CurlEasyDeleter {
    void operator()(CURL* h) const noexcept {
        if (h) curl_easy_cleanup(h);
    }
};
struct CurlSlistDeleter {
    void operator()(curl_slist* l) const noexcept {
        if (l) curl_slist_free_all(l);
    }
};

using CurlEasyPtr = std::unique_ptr<CURL, CurlEasyDeleter>;
using CurlSlistPtr = std::unique_ptr<curl_slist, CurlSlistDeleter>;

struct TransferContext {
    std::vector<uint8_t>* response_body{nullptr};
    size_t max_response_bytes{0};
    bool response_too_large{false};

    const uint8_t* upload_ptr{nullptr};
    size_t upload_remaining{0};

    uint32_t retry_after_sec{0};
    std::string content_type;
    std::atomic<bool>* cancel_flag{nullptr};

    std::string expected_hostname;
};

size_t write_body_cb(char* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* ctx = static_cast<TransferContext*>(userdata);
    if (!ctx || !ctx->response_body) {
        return 0;
    }
    if (ctx->cancel_flag && ctx->cancel_flag->load(std::memory_order_acquire)) {
        return 0;
    }
    if (size != 0 && nmemb > std::numeric_limits<size_t>::max() / size) {
        ctx->response_too_large = true;
        return 0;
    }
    const size_t total = size * nmemb;
    if (total > ctx->max_response_bytes ||
        ctx->response_body->size() > ctx->max_response_bytes - total) {
        ctx->response_too_large = true;
        return 0;
    }
    const auto* bytes = reinterpret_cast<const uint8_t*>(ptr);
    ctx->response_body->insert(ctx->response_body->end(), bytes, bytes + total);
    return total;
}

size_t read_upload_cb(char* buffer, size_t size, size_t nitems, void* userdata) {
    auto* ctx = static_cast<TransferContext*>(userdata);
    if (!ctx) {
        return CURL_READFUNC_ABORT;
    }
    if (ctx->cancel_flag && ctx->cancel_flag->load(std::memory_order_acquire)) {
        return CURL_READFUNC_ABORT;
    }
    if (size == 0 || nitems == 0) {
        return 0;
    }
    const size_t cap = (nitems > std::numeric_limits<size_t>::max() / size)
        ? std::numeric_limits<size_t>::max()
        : size * nitems;
    const size_t to_copy = std::min(cap, ctx->upload_remaining);
    if (to_copy > 0 && ctx->upload_ptr) {
        std::memcpy(buffer, ctx->upload_ptr, to_copy);
        ctx->upload_ptr += to_copy;
        ctx->upload_remaining -= to_copy;
    }
    return to_copy;
}

size_t header_cb(char* buffer, size_t size, size_t nitems, void* userdata) {
    auto* ctx = static_cast<TransferContext*>(userdata);
    if (!ctx) {
        return 0;
    }
    if (size != 0 && nitems > std::numeric_limits<size_t>::max() / size) {
        return 0;
    }
    const size_t total = size * nitems;
    std::string_view line(buffer, total);
    const size_t colon = line.find(':');
    if (colon != std::string_view::npos) {
        const std::string_view key = core::trim(line.substr(0, colon));
        const std::string_view val = core::trim(line.substr(colon + 1));
        if (core::ascii_iequals(key, "Retry-After")) {
            uint32_t secs = 0;
            auto [ptr, ec] = std::from_chars(val.data(), val.data() + val.size(), secs);
            if (ec == std::errc{} && ptr == val.data() + val.size()) {
                ctx->retry_after_sec = secs;
            }
        } else if (core::ascii_iequals(key, "Content-Type")) {
            ctx->content_type.assign(val.substr(0, std::min<size_t>(val.size(), 128)));
        }
    }
    return total;
}

int xferinfo_cb(void* clientp, curl_off_t /*dltotal*/, curl_off_t /*dlnow*/, curl_off_t /*ultotal*/, curl_off_t /*ulnow*/) {
    auto* ctx = static_cast<TransferContext*>(clientp);
    if (ctx && ctx->cancel_flag && ctx->cancel_flag->load(std::memory_order_acquire)) {
        return 1; // abort transfer
    }
    return 0;
}

CURLcode ssl_ctx_cb(CURL* /*curl*/, void* ssl_ctx, void* userptr) {
    auto* ctx = static_cast<TransferContext*>(userptr);
    auto* openssl_ctx = static_cast<SSL_CTX*>(ssl_ctx);
    if (!openssl_ctx || !ctx) {
        return CURLE_SSL_CERTPROBLEM;
    }
#if defined(__APPLE__)
    if (!platform::darwin::DarwinTlsTrust::attach_to_ssl_ctx(openssl_ctx, ctx->expected_hostname)) {
        return CURLE_SSL_CERTPROBLEM;
    }
#endif
    return CURLE_OK;
}

bool starts_with_icase(std::string_view s, std::string_view prefix) noexcept {
    if (s.size() < prefix.size()) {
        return false;
    }
    return core::ascii_iequals(s.substr(0, prefix.size()), prefix);
}

} // namespace

HttpClient::HttpClient(const core::Logger* logger) noexcept : logger_(logger) {}

std::string HttpClient::extract_hostname(std::string_view url) {
    const size_t scheme_pos = url.find("://");
    if (scheme_pos == std::string_view::npos) {
        return {};
    }
    size_t start = scheme_pos + 3;
    const size_t slash = url.find('/', start);
    const size_t query = url.find('?', start);
    const size_t frag = url.find('#', start);
    const size_t auth_end = std::min({slash, query, frag, url.size()});
    std::string_view authority = url.substr(start, auth_end - start);

    const size_t at = authority.rfind('@');
    if (at != std::string_view::npos) {
        authority = authority.substr(at + 1);
    }
    if (authority.empty()) {
        return {};
    }
    if (authority.front() == '[') {
        const size_t close = authority.find(']');
        if (close == std::string_view::npos) {
            return {};
        }
        return std::string(authority.substr(1, close - 1));
    }
    const size_t colon = authority.rfind(':');
    if (colon != std::string_view::npos) {
        return std::string(authority.substr(0, colon));
    }
    return std::string(authority);
}

HttpResponse HttpClient::execute(const HttpRequest& request) const {
    HttpResponse resp;

    if (request.cancel_flag && request.cancel_flag->load(std::memory_order_acquire)) {
        resp.error = RS_ERR_CANCELLED;
        return resp;
    }

    const bool is_https = starts_with_icase(request.url, "https://");
    const bool is_http = starts_with_icase(request.url, "http://");
    if (!is_https && !(request.allow_insecure_http_for_tests && is_http)) {
        resp.error = RS_ERR_INVALID_ARG;
        return resp;
    }

    if (request.body.size() > request.max_request_bytes) {
        resp.error = RS_ERR_INVALID_ARG;
        return resp;
    }

    const std::string hostname = extract_hostname(request.url);
    if (hostname.empty()) {
        resp.error = RS_ERR_INVALID_ARG;
        return resp;
    }

    ensure_curl_global_init();

    // The native download owns its worker threads. Keep one TLS connection
    // cache per worker, only for chunk GETs. Reset all options (especially the
    // URL and callback contexts) after each request, including failures.
    thread_local CurlEasyPtr chunk_connection;
    const bool reusable = request.reuse_chunk_connection && is_https && request.no_cookies &&
        request.method == HttpRequest::Method::Get && !request.allow_insecure_http_for_tests;
    CurlEasyPtr local;
    auto& curl = reusable ? chunk_connection : local;
    if (!curl) curl.reset(curl_easy_init());
    if (!curl) {
        resp.error = RS_ERR_INTERNAL;
        return resp;
    }

    struct ResetOptions {
        CURL* handle;
        ~ResetOptions() { if (handle) curl_easy_reset(handle); }
    } reset{reusable ? curl.get() : nullptr};
    TransferContext ctx;
    ctx.response_body = &resp.body;
    ctx.max_response_bytes = request.max_response_bytes;
    ctx.upload_ptr = request.body.data();
    ctx.upload_remaining = request.body.size();
    ctx.cancel_flag = request.cancel_flag;
    ctx.expected_hostname = hostname;

    curl_easy_setopt(curl.get(), CURLOPT_URL, request.url.c_str());
    curl_easy_setopt(curl.get(), CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl.get(), CURLOPT_USERAGENT, "ReadySteam/1.0");
    curl_easy_setopt(curl.get(), CURLOPT_ACCEPT_ENCODING, "");

    if (request.allow_insecure_http_for_tests) {
        curl_easy_setopt(curl.get(), CURLOPT_PROTOCOLS_STR, "http,https");
        curl_easy_setopt(curl.get(), CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
    } else {
        curl_easy_setopt(curl.get(), CURLOPT_PROTOCOLS_STR, "https");
        curl_easy_setopt(curl.get(), CURLOPT_REDIR_PROTOCOLS_STR, "https");
    }

    curl_easy_setopt(curl.get(), CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(curl.get(), CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(curl.get(), CURLOPT_SSL_CTX_FUNCTION, &ssl_ctx_cb);
    curl_easy_setopt(curl.get(), CURLOPT_SSL_CTX_DATA, &ctx);

    curl_easy_setopt(curl.get(), CURLOPT_FOLLOWLOCATION, request.follow_redirects ? 1L : 0L);
    if (request.follow_redirects) {
        curl_easy_setopt(curl.get(), CURLOPT_MAXREDIRS, 5L);
    }
    if (request.no_proxy) {
        curl_easy_setopt(curl.get(), CURLOPT_NOPROXY, "*");
    }
    if (request.no_cookies) {
        curl_easy_setopt(curl.get(), CURLOPT_COOKIELIST, "ALL");
    }

    const long connect_ms = std::max<long>(100L, static_cast<long>(request.connect_timeout.count()));
    const long total_ms = std::max<long>(100L, static_cast<long>(request.total_timeout.count()));
    curl_easy_setopt(curl.get(), CURLOPT_CONNECTTIMEOUT_MS, connect_ms);
    curl_easy_setopt(curl.get(), CURLOPT_TIMEOUT_MS, total_ms);

    curl_easy_setopt(curl.get(), CURLOPT_WRITEFUNCTION, &write_body_cb);
    curl_easy_setopt(curl.get(), CURLOPT_WRITEDATA, &ctx);
    curl_easy_setopt(curl.get(), CURLOPT_HEADERFUNCTION, &header_cb);
    curl_easy_setopt(curl.get(), CURLOPT_HEADERDATA, &ctx);
    curl_easy_setopt(curl.get(), CURLOPT_XFERINFOFUNCTION, &xferinfo_cb);
    curl_easy_setopt(curl.get(), CURLOPT_XFERINFODATA, &ctx);
    curl_easy_setopt(curl.get(), CURLOPT_NOPROGRESS, 0L);

    switch (request.method) {
        case HttpRequest::Method::Get:
            curl_easy_setopt(curl.get(), CURLOPT_HTTPGET, 1L);
            break;
        case HttpRequest::Method::Head:
            curl_easy_setopt(curl.get(), CURLOPT_NOBODY, 1L);
            break;
        case HttpRequest::Method::Put:
            curl_easy_setopt(curl.get(), CURLOPT_UPLOAD, 1L);
            curl_easy_setopt(curl.get(), CURLOPT_READFUNCTION, &read_upload_cb);
            curl_easy_setopt(curl.get(), CURLOPT_READDATA, &ctx);
            curl_easy_setopt(
                curl.get(),
                CURLOPT_INFILESIZE_LARGE,
                static_cast<curl_off_t>(request.body.size()));
            break;
        case HttpRequest::Method::Post:
            curl_easy_setopt(curl.get(), CURLOPT_POST, 1L);
            curl_easy_setopt(curl.get(), CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(request.body.size()));
            if (!request.body.empty()) {
                curl_easy_setopt(curl.get(), CURLOPT_POSTFIELDS, request.body.data());
            } else {
                curl_easy_setopt(curl.get(), CURLOPT_POSTFIELDS, "");
            }
            break;
    }

    CurlSlistPtr header_list;
    for (const auto& [k, v] : request.headers) {
        std::string line;
        line.reserve(k.size() + v.size() + 2);
        line.append(k);
        line.append(": ");
        line.append(v);
        curl_slist* next = curl_slist_append(header_list.get(), line.c_str());
        if (!next) {
            resp.error = RS_ERR_INTERNAL;
            return resp;
        }
        header_list.release();
        header_list.reset(next);
    }
    if (header_list) {
        curl_easy_setopt(curl.get(), CURLOPT_HTTPHEADER, header_list.get());
    }

    const CURLcode rc = curl_easy_perform(curl.get());
    curl_easy_getinfo(curl.get(), CURLINFO_RESPONSE_CODE, &resp.status_code);
    resp.retry_after_sec = ctx.retry_after_sec;
    resp.content_type = std::move(ctx.content_type);

    if (request.cancel_flag && request.cancel_flag->load(std::memory_order_acquire)) {
        resp.body.clear();
        resp.error = RS_ERR_CANCELLED;
        return resp;
    }
    if (ctx.response_too_large) {
        resp.body.clear();
        resp.error = RS_ERR_CLOUD_TOO_LARGE;
        return resp;
    }
    if (rc != CURLE_OK) {
        if (logger_) {
            logger_->warn(
                "HttpClient",
                "HTTPS request failed for " + core::Logger::redact_url(request.url) +
                    " (curl_code=" + std::to_string(static_cast<int>(rc)) + ")");
        }
        resp.body.clear();
        resp.error = (rc == CURLE_OPERATION_TIMEDOUT) ? RS_ERR_TIMEOUT : RS_ERR_NETWORK;
        return resp;
    }

    resp.error = RS_OK;
    return resp;
}

} // namespace readysteam::networking
