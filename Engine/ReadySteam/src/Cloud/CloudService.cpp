// SPDX-License-Identifier: GPL-3.0-only
#include "Cloud/CloudService.hpp"

#include "Core/Crypto.hpp"
#include "Core/ErrorMapping.hpp"
#include "Core/StringUtils.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <condition_variable>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>

#if defined(_WIN32)
#  include <io.h>
#else
#  include <unistd.h>
#endif

#if defined(__APPLE__)
#  include <cstdio>
#endif

namespace readysteam::cloud {

namespace {

struct CloudRpcWait {
    std::mutex mutex;
    std::condition_variable cv;
    bool done{false};
    protocol::JobResult result;
};

bool serialize_proto(const google::protobuf::MessageLite& msg, std::vector<uint8_t>& out) {
    const size_t size = msg.ByteSizeLong();
    out.resize(size);
    if (size == 0) {
        return true;
    }
    return msg.SerializeToArray(out.data(), static_cast<int>(size));
}

bool has_ascii_control(std::string_view s) noexcept {
    for (unsigned char ch : s) {
        if (ch < 0x20u || ch == 0x7Fu) {
            return true;
        }
    }
    return false;
}

bool is_ipv4_literal(std::string_view host) noexcept {
    if (host.empty()) {
        return false;
    }
    int dots = 0;
    for (unsigned char ch : host) {
        if (ch == '.') {
            ++dots;
        } else if (ch < '0' || ch > '9') {
            return false;
        }
    }
    return dots == 3;
}

bool is_valid_dns_hostname(std::string_view host, bool allow_loopback) noexcept {
    if (host.empty() || host.size() > 253) {
        return false;
    }
    if (host.front() == '[' || host.find(':') != std::string_view::npos) {
        return allow_loopback && (host == "[::1]" || host == "::1");
    }
    if (is_ipv4_literal(host)) {
        if (allow_loopback && host.rfind("127.", 0) == 0) {
            return true;
        }
        return false;
    }
    if (core::ascii_iequals(host, "localhost") ||
        core::ascii_iequals(host, "localhost.")) {
        return allow_loopback;
    }
    if (host.find('.') == std::string_view::npos) {
        return false;
    }
    size_t label_len = 0;
    for (size_t i = 0; i < host.size(); ++i) {
        const unsigned char ch = static_cast<unsigned char>(host[i]);
        if (ch == '.') {
            if (label_len == 0 || label_len > 63) {
                return false;
            }
            label_len = 0;
            continue;
        }
        if (std::isalnum(ch) == 0 && ch != '-') {
            return false;
        }
        if (label_len == 0 && ch == '-') {
            return false;
        }
        ++label_len;
    }
    return label_len > 0 && label_len <= 63 && host.back() != '-';
}

bool is_subpath_canonical(const std::filesystem::path& child, const std::filesystem::path& root) {
    auto r_it = root.begin();
    auto c_it = child.begin();
    for (; r_it != root.end(); ++r_it, ++c_it) {
        if (c_it == child.end() || *r_it != *c_it) {
            return false;
        }
    }
    return true;
}

bool has_raw_traversal_component(const std::filesystem::path& p) {
    for (const auto& comp : p) {
        const std::string s = comp.string();
        if (s == "." || s == "..") {
            return true;
        }
    }
    return false;
}

rs_result_info_t map_cloud_rpc_failure(
    const protocol::JobResult& jr,
    std::string_view detail_code) noexcept {
    switch (jr.status) {
        case protocol::JobStatus::TimedOut:
            return core::make_result_info(RS_ERR_TIMEOUT, 0, RS_FAIL_REASON_UM_TIMEOUT, 0, detail_code);
        case protocol::JobStatus::RemoteFailed:
            return core::make_result_info(RS_ERR_PROTOCOL, 0, RS_FAIL_REASON_UM_JOB_FAILED, 0, detail_code);
        case protocol::JobStatus::Cancelled:
            return core::make_result_info(RS_ERR_CANCELLED, 0, RS_FAIL_REASON_UM_JOB_CANCELLED, 0, detail_code);
        case protocol::JobStatus::Disconnected:
            return core::make_result_info(RS_ERR_DISCONNECTED, 0, RS_FAIL_REASON_UM_JOB_CANCELLED, 0, detail_code);
        case protocol::JobStatus::Completed:
            return core::make_ok_result_info();
    }
    return core::make_result_info(RS_ERR_INTERNAL, 0, RS_FAIL_REASON_NONE, 0, detail_code);
}

bool execute_cloud_rpc(
    networking::SteamCMClient& cm_client,
    uint64_t expected_account,
    std::string_view method_name,
    const google::protobuf::MessageLite& req,
    std::atomic<bool>& cancel_flag,
    std::chrono::milliseconds timeout,
    const CloudService::RpcSender& custom_rpc,
    const CloudSessionCheck& session_is_current,
    protocol::JobResult& out_jr,
    rs_result_info_t& out_error,
    std::string_view detail_code = "cloud_rejected") {
    if (cancel_flag.load(std::memory_order_acquire)) {
        out_error = core::make_result_info(RS_ERR_CANCELLED, 0, RS_FAIL_REASON_NONE, 0, "cancelled");
        return false;
    }
    const auto stale_session = [&] {
        if (!session_is_current || session_is_current()) return false;
        out_error = core::make_result_info(RS_ERR_DISCONNECTED, 0, RS_FAIL_REASON_NONE, 0, "cloud_session_changed");
        return true;
    };
    if (stale_session()) return false;
    if (!custom_rpc) {
        if (!cm_client.is_connected() || !core::is_valid_individual_steam_id(cm_client.steam_id())) {
            out_error = core::make_result_info(RS_ERR_NOT_ONLINE, 0, RS_FAIL_REASON_NONE, 0, "not_online");
            return false;
        }
        if (expected_account != 0 && cm_client.steam_id() != expected_account) {
            out_error = core::make_result_info(
                RS_ERR_ACCOUNT_MISMATCH, 0, RS_FAIL_REASON_NONE, 0, "cloud_account_changed");
            return false;
        }
    }

    std::vector<uint8_t> bytes;
    if (!serialize_proto(req, bytes)) {
        out_error = core::make_result_info(RS_ERR_INTERNAL, 0, RS_FAIL_REASON_NONE, 0, "serialize_failed");
        return false;
    }

    auto wait = std::make_shared<CloudRpcWait>();
    const auto effective_timeout = timeout.count() > 0 ? timeout : std::chrono::seconds(15);
    auto cb = [wait](protocol::JobResult&& jr) {
        std::lock_guard<std::mutex> lk(wait->mutex);
        wait->result = std::move(jr);
        wait->done = true;
        wait->cv.notify_all();
    };

    if (stale_session()) return false;
    const uint64_t job_id = custom_rpc
        ? custom_rpc(method_name, bytes, std::move(cb), effective_timeout)
        : cm_client.send_service_method(method_name, bytes, true, std::move(cb), effective_timeout);

    if (job_id == protocol::kInvalidJobId) {
        out_error = core::make_result_info(RS_ERR_NETWORK, 0, RS_FAIL_REASON_NONE, 0, detail_code);
        return false;
    }

    const auto deadline = std::chrono::steady_clock::now() + effective_timeout + std::chrono::seconds(1);
    std::unique_lock<std::mutex> lk(wait->mutex);
    while (!wait->done) {
        if (cancel_flag.load(std::memory_order_acquire)) {
            lk.unlock();
            if (!custom_rpc) {
                cm_client.cancel_job(job_id);
            }
            out_error = core::make_result_info(RS_ERR_CANCELLED, 0, RS_FAIL_REASON_NONE, 0, "cancelled");
            return false;
        }
        if (stale_session()) {
            lk.unlock();
            if (!custom_rpc) cm_client.cancel_job(job_id);
            return false;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            lk.unlock();
            if (!custom_rpc) {
                cm_client.cancel_job(job_id);
            }
            out_error = core::make_result_info(RS_ERR_TIMEOUT, 0, RS_FAIL_REASON_UM_TIMEOUT, 0, detail_code);
            return false;
        }
        wait->cv.wait_for(lk, std::min(
            std::chrono::milliseconds(25),
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now)));
    }

    if (stale_session()) return false;
    out_jr = std::move(wait->result);
    if (out_jr.status != protocol::JobStatus::Completed) {
        out_error = map_cloud_rpc_failure(out_jr, detail_code);
        return false;
    }

    const auto eresult = out_jr.packet.proto_header.has_eresult()
        ? static_cast<core::EResult>(out_jr.packet.proto_header.eresult())
        : core::EResult::OK;
    if (eresult != core::EResult::OK) {
        rs_error_t mapped = core::map_eresult_to_rs_error(eresult);
        if (mapped == RS_OK) {
            mapped = RS_ERR_PROTOCOL;
        }
        out_error = core::make_result_info(
            mapped,
            static_cast<uint32_t>(eresult),
            RS_FAIL_REASON_UM_RESULT,
            0,
            detail_code);
        return false;
    }

    if (!custom_rpc && expected_account != 0 && cm_client.steam_id() != expected_account) {
        out_error = core::make_result_info(
            RS_ERR_ACCOUNT_MISMATCH, 0, RS_FAIL_REASON_NONE, 0, "cloud_account_changed");
        return false;
    }

    return true;
}

bool find_single_file_in_page(
    const CCloud_EnumerateUserFiles_Response& page,
    uint32_t app_id,
    std::string_view name,
    CCloud_UserFile& out_file,
    bool& out_found,
    bool& out_ambiguous) {
    out_found = false;
    out_ambiguous = false;
    if (static_cast<uint32_t>(page.files_size()) > CloudService::kPageSize) {
        return false;
    }
    int matches = 0;
    for (const auto& f : page.files()) {
        if (f.appid() == app_id && f.filename() == name) {
            out_file = f;
            ++matches;
        }
    }
    if (matches > 1) {
        out_ambiguous = true;
        return true;
    }
    out_found = (matches == 1);
    return true;
}

rs_error_t verify_single_file_version(
    networking::SteamCMClient& cm_client,
    uint64_t expected_account,
    uint32_t app_id,
    std::string_view name,
    std::string_view expected_sha1_hex,
    bool expect_absent,
    std::atomic<bool>& cancel_flag,
    std::chrono::milliseconds timeout,
    const CloudService::RpcSender& custom_rpc,
    const CloudSessionCheck& session_is_current,
    rs_result_info_t& out_info) {
    CCloud_GetSingleFileInfo_Request req;
    req.set_app_id(app_id);
    req.set_file_name(std::string(name));

    protocol::JobResult jr;
    if (!execute_cloud_rpc(
            cm_client,
            expected_account,
            "Cloud.GetSingleFileInfo#1",
            req,
            cancel_flag,
            timeout,
            custom_rpc,
            session_is_current,
            jr,
            out_info,
            "cloud_rejected")) {
        return out_info.error;
    }

    CCloud_GetSingleFileInfo_Response item;
    if (!item.ParseFromArray(jr.packet.body.data(), static_cast<int>(jr.packet.body.size()))) {
        out_info = core::make_result_info(RS_ERR_PROTOCOL, 0, RS_FAIL_REASON_NONE, 0, "cloud_invalid_response");
        return RS_ERR_PROTOCOL;
    }

    if (expect_absent) {
        if (item.app_id() == app_id &&
            item.file_name() == name &&
            !item.is_explicit_delete() &&
            item.sha_file().size() == 20) {
            out_info = core::make_result_info(
                RS_ERR_CLOUD_CONFLICT, 0, RS_FAIL_REASON_NONE, 0, "cloud_conflict");
            return RS_ERR_CLOUD_CONFLICT;
        }
        out_info = core::make_ok_result_info();
        return RS_OK;
    }

    if (item.app_id() != app_id ||
        item.file_name() != name ||
        item.is_explicit_delete() ||
        item.sha_file().size() != 20) {
        out_info = core::make_result_info(
            RS_ERR_CLOUD_VERSION_CHANGED, 0, RS_FAIL_REASON_NONE, 0, "cloud_version_changed");
        return RS_ERR_CLOUD_VERSION_CHANGED;
    }

    const std::string actual_hex = core::hex_encode(
        std::span<const uint8_t>(
            reinterpret_cast<const uint8_t*>(item.sha_file().data()),
            item.sha_file().size()),
        false);
    if (!CloudService::sha1_equals(actual_hex, expected_sha1_hex)) {
        out_info = core::make_result_info(
            RS_ERR_CLOUD_VERSION_CHANGED, 0, RS_FAIL_REASON_NONE, 0, "cloud_version_changed");
        return RS_ERR_CLOUD_VERSION_CHANGED;
    }

    out_info = core::make_ok_result_info();
    return RS_OK;
}

} // namespace

bool CloudService::is_valid_cloud_filename(std::string_view name) noexcept {
    if (name.empty() || name.size() > kMaxCloudFilenameBytes) {
        return false;
    }
    if (name.front() == '/' || name.front() == '\\') {
        return false;
    }
    bool all_ws = true;
    size_t seg_start = 0;
    for (size_t i = 0; i <= name.size(); ++i) {
        if (i == name.size() || name[i] == '/' || name[i] == '\\') {
            const std::string_view seg = name.substr(seg_start, i - seg_start);
            if (seg == ".." || seg == ".") {
                return false;
            }
            seg_start = i + 1;
        }
        if (i < name.size()) {
            const unsigned char ch = static_cast<unsigned char>(name[i]);
            if (ch < 0x20u || ch == 0x7Fu) {
                return false;
            }
            if (std::isspace(ch) == 0) {
                all_ws = false;
            }
        }
    }
    return !all_ws;
}

bool CloudService::is_valid_sha1_hex(std::string_view hex) noexcept {
    if (hex.size() != 40) {
        return false;
    }
    for (unsigned char ch : hex) {
        if (!std::isxdigit(ch)) {
            return false;
        }
    }
    return true;
}

bool CloudService::sha1_equals(std::string_view lhs, std::string_view rhs) noexcept {
    return is_valid_sha1_hex(lhs) && is_valid_sha1_hex(rhs) && core::ascii_iequals(lhs, rhs);
}

std::string CloudService::compute_sha1_hex(std::span<const uint8_t> data) {
    std::array<uint8_t, 20> digest{};
    if (!core::sha1(data, digest)) {
        return {};
    }
    return core::hex_encode(digest, false);
}

bool CloudService::validate_endpoint_url(
    std::string_view url,
    const CloudHttpOptions& opts) noexcept {
    if (url.empty() || url.size() > 4096 || has_ascii_control(url)) {
        return false;
    }
    const bool is_https = (url.size() > 8 && core::ascii_iequals(url.substr(0, 8), "https://"));
    const bool is_http = (url.size() > 7 && core::ascii_iequals(url.substr(0, 7), "http://"));
    if (!is_https && !(opts.allow_insecure_http_for_tests && is_http)) {
        return false;
    }
    if (url.find('#') != std::string_view::npos) {
        return false;
    }
    const size_t scheme_len = is_https ? 8 : 7;
    const size_t slash = url.find('/', scheme_len);
    const size_t query = url.find('?', scheme_len);
    const size_t auth_end = std::min({slash, query, url.size()});
    const std::string_view authority = url.substr(scheme_len, auth_end - scheme_len);
    if (authority.empty() || authority.find('@') != std::string_view::npos) {
        return false;
    }

    std::string_view host = authority;
    if (authority.front() == '[') {
        const size_t close = authority.find(']');
        if (close == std::string_view::npos) {
            return false;
        }
        host = authority.substr(0, close + 1);
        const std::string_view rest = authority.substr(close + 1);
        if (!rest.empty() && !opts.allow_insecure_http_for_tests) {
            return false;
        }
    } else {
        const size_t colon = authority.rfind(':');
        if (colon != std::string_view::npos) {
            if (!opts.allow_insecure_http_for_tests && !opts.allow_loopback_for_tests) {
                return false;
            }
            host = authority.substr(0, colon);
            const std::string_view port = authority.substr(colon + 1);
            if (port.empty()) {
                return false;
            }
            for (unsigned char ch : port) {
                if (ch < '0' || ch > '9') {
                    return false;
                }
            }
        }
    }

    return is_valid_dns_hostname(host, opts.allow_loopback_for_tests);
}

networking::HttpRequest CloudService::build_download_request(
    std::string_view url,
    std::atomic<bool>* cancel_flag,
    const CloudHttpOptions& opts) {
    networking::HttpRequest req;
    req.method = networking::HttpRequest::Method::Get;
    req.url = std::string(url);
    req.max_response_bytes = RS_MAX_CLOUD_FILE_BYTES;
    req.follow_redirects = false;
    req.no_proxy = true;
    req.no_cookies = true;
    req.allow_insecure_http_for_tests = opts.allow_insecure_http_for_tests;
    req.cancel_flag = cancel_flag;
    return req;
}

rs_error_t CloudService::build_upload_request(
    const ::CCloud_BeginHTTPUpload_Response& target,
    std::span<const uint8_t> payload,
    std::atomic<bool>* cancel_flag,
    networking::HttpRequest& out_request,
    std::string& out_detail_code,
    const CloudHttpOptions& opts) {
    if (payload.size() > RS_MAX_CLOUD_FILE_BYTES) {
        out_detail_code = "cloud_file_too_large";
        return RS_ERR_CLOUD_TOO_LARGE;
    }

    if (target.url_path().empty() || target.url_path().front() != '/' ||
        has_ascii_control(target.url_host()) || has_ascii_control(target.url_path())) {
        out_detail_code = "cloud_invalid_endpoint";
        return RS_ERR_PROTOCOL;
    }
    if (!opts.allow_insecure_http_for_tests && target.has_use_https() && !target.use_https()) {
        out_detail_code = "cloud_invalid_endpoint";
        return RS_ERR_PROTOCOL;
    }

    const std::string scheme = (opts.allow_insecure_http_for_tests && target.has_use_https() && !target.use_https())
        ? "http://"
        : "https://";
    const std::string url = scheme + target.url_host() + target.url_path();
    if (!validate_endpoint_url(url, opts)) {
        out_detail_code = "cloud_invalid_endpoint";
        return RS_ERR_PROTOCOL;
    }

    const std::string host_header_expected = target.url_host();
    const std::string content_len_expected = std::to_string(payload.size());

    networking::HttpRequest req;
    req.method = networking::HttpRequest::Method::Put;
    req.url = url;
    req.body = payload;
    req.max_request_bytes = RS_MAX_CLOUD_FILE_BYTES;
    req.max_response_bytes = 1024u * 1024u;
    req.follow_redirects = false;
    req.no_proxy = true;
    req.no_cookies = true;
    req.allow_insecure_http_for_tests = opts.allow_insecure_http_for_tests;
    req.cancel_flag = cancel_flag;

    bool has_content_type = false;
    for (const auto& h : target.request_headers()) {
        if (h.name().empty() || has_ascii_control(h.name()) || has_ascii_control(h.value())) {
            out_detail_code = "cloud_invalid_response";
            return RS_ERR_PROTOCOL;
        }
        if (core::ascii_iequals(h.name(), "host")) {
            if (!core::ascii_iequals(h.value(), host_header_expected)) {
                out_detail_code = "cloud_invalid_response";
                return RS_ERR_PROTOCOL;
            }
            continue;
        }
        if (core::ascii_iequals(h.name(), "content-length")) {
            if (h.value() != content_len_expected) {
                out_detail_code = "cloud_invalid_response";
                return RS_ERR_PROTOCOL;
            }
            continue;
        }
        if (core::ascii_iequals(h.name(), "content-type")) {
            has_content_type = true;
        }
        req.headers.emplace_back(h.name(), h.value());
    }

    // Explicit Host and Content-Length headers
    req.headers.emplace_back("Host", host_header_expected);
    req.headers.emplace_back("Content-Length", content_len_expected);
    if (!has_content_type) {
        req.headers.emplace_back("Content-Type", "application/octet-stream");
    }

    out_request = std::move(req);
    out_detail_code.clear();
    return RS_OK;
}

CloudSyncDecision CloudService::decide_sync(
    const std::optional<std::string>& local_sha1,
    const std::optional<std::string>& remote_sha1,
    const std::optional<std::string>& baseline_sha1) noexcept {
    if (!remote_sha1.has_value()) {
        if (local_sha1.has_value() && !baseline_sha1.has_value()) {
            return CloudSyncDecision::Upload;
        }
        return CloudSyncDecision::Unavailable;
    }
    if (!local_sha1.has_value()) {
        return CloudSyncDecision::Download;
    }
    if (sha1_equals(*local_sha1, *remote_sha1)) {
        return CloudSyncDecision::Current;
    }
    if (!baseline_sha1.has_value()) {
        return CloudSyncDecision::Conflict;
    }
    if (sha1_equals(*local_sha1, *baseline_sha1)) {
        return CloudSyncDecision::Download;
    }
    if (sha1_equals(*remote_sha1, *baseline_sha1)) {
        return CloudSyncDecision::Upload;
    }
    return CloudSyncDecision::Conflict;
}

rs_error_t CloudService::validate_confined_path(
    const std::filesystem::path& path,
    const std::filesystem::path& allowed_root,
    PathMode mode,
    std::string& out_detail_code) {
    const std::string raw = path.string();
    if (raw.empty() || raw.find('\0') != std::string::npos || !path.is_absolute() ||
        path.filename().empty() || has_raw_traversal_component(path)) {
        out_detail_code = "cloud_unsafe_path";
        return RS_ERR_INVALID_ARG;
    }

    const std::filesystem::path parent = path.parent_path();
    if (parent.empty()) {
        out_detail_code = "cloud_unsafe_path";
        return RS_ERR_INVALID_ARG;
    }

    std::error_code ec;
#if !defined(_WIN32)
    struct stat parent_st {};
    if (::lstat(parent.c_str(), &parent_st) != 0) {
        out_detail_code = "cloud_local_file";
        return RS_ERR_IO;
    }
    if (S_ISLNK(parent_st.st_mode) || !S_ISDIR(parent_st.st_mode)) {
        out_detail_code = "cloud_unsafe_path";
        return RS_ERR_INVALID_ARG;
    }
#else
    if (!std::filesystem::exists(parent, ec) || !std::filesystem::is_directory(parent, ec) ||
        std::filesystem::is_symlink(parent, ec)) {
        out_detail_code = "cloud_unsafe_path";
        return RS_ERR_INVALID_ARG;
    }
#endif

    if (!allowed_root.empty()) {
        if (!allowed_root.is_absolute() || has_raw_traversal_component(allowed_root)) {
            out_detail_code = "cloud_unsafe_path";
            return RS_ERR_INVALID_ARG;
        }
        const std::filesystem::path canon_root = std::filesystem::canonical(allowed_root, ec);
        if (ec) {
            out_detail_code = "cloud_unsafe_path";
            return RS_ERR_INVALID_ARG;
        }
        const std::filesystem::path canon_parent = std::filesystem::canonical(parent, ec);
        if (ec || !is_subpath_canonical(canon_parent, canon_root)) {
            out_detail_code = "cloud_unsafe_path";
            return RS_ERR_INVALID_ARG;
        }

        // Verify no symlink in any intermediate component between allowed_root and parent
        std::filesystem::path rel = parent.lexically_relative(allowed_root);
        if (!rel.empty() && rel.string() != "." && !has_raw_traversal_component(rel)) {
            std::filesystem::path walk = canon_root;
            for (const auto& comp : rel) {
                walk /= comp;
#if !defined(_WIN32)
                struct stat st {};
                if (::lstat(walk.c_str(), &st) != 0 || S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode)) {
                    out_detail_code = "cloud_unsafe_path";
                    return RS_ERR_INVALID_ARG;
                }
#endif
            }
        }
    }

#if !defined(_WIN32)
    struct stat target_st {};
    const int lrc = ::lstat(path.c_str(), &target_st);
    if (lrc == 0) {
        if (S_ISLNK(target_st.st_mode)) {
            out_detail_code = "cloud_unsafe_path";
            return RS_ERR_INVALID_ARG;
        }
        if (mode == PathMode::MustNotExist) {
            out_detail_code = "cloud_destination_exists";
            return RS_ERR_CLOUD_CONFLICT;
        }
        if (!S_ISREG(target_st.st_mode) || target_st.st_uid != ::getuid()) {
            out_detail_code = "cloud_unsafe_path";
            return RS_ERR_INVALID_ARG;
        }
        if (target_st.st_size < 0 ||
            static_cast<uint64_t>(target_st.st_size) > RS_MAX_CLOUD_FILE_BYTES) {
            out_detail_code = "cloud_file_too_large";
            return RS_ERR_CLOUD_TOO_LARGE;
        }
    } else {
        if (errno != ENOENT) {
            out_detail_code = "cloud_local_file";
            return RS_ERR_IO;
        }
        if (mode == PathMode::MustExistRegular) {
            out_detail_code = "cloud_local_file";
            return RS_ERR_NOT_FOUND;
        }
    }
#else
    const bool exists = std::filesystem::exists(path, ec);
    if (std::filesystem::is_symlink(path, ec)) {
        out_detail_code = "cloud_unsafe_path";
        return RS_ERR_INVALID_ARG;
    }
    if (exists) {
        if (mode == PathMode::MustNotExist) {
            out_detail_code = "cloud_destination_exists";
            return RS_ERR_CLOUD_CONFLICT;
        }
        if (!std::filesystem::is_regular_file(path, ec)) {
            out_detail_code = "cloud_unsafe_path";
            return RS_ERR_INVALID_ARG;
        }
        const auto sz = std::filesystem::file_size(path, ec);
        if (ec || sz > RS_MAX_CLOUD_FILE_BYTES) {
            out_detail_code = "cloud_file_too_large";
            return RS_ERR_CLOUD_TOO_LARGE;
        }
    } else if (mode == PathMode::MustExistRegular) {
        out_detail_code = "cloud_local_file";
        return RS_ERR_NOT_FOUND;
    }
#endif

    out_detail_code.clear();
    return RS_OK;
}

rs_error_t CloudService::read_local_file_checked(
    const std::filesystem::path& source_path,
    const std::filesystem::path& allowed_root,
    std::vector<uint8_t>& out_bytes,
    std::string& out_detail_code) {
    out_bytes.clear();
    const rs_error_t path_err = validate_confined_path(
        source_path, allowed_root, PathMode::MustExistRegular, out_detail_code);
    if (path_err != RS_OK) {
        return path_err;
    }

#if !defined(_WIN32)
    const int fd = ::open(source_path.c_str(), O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        out_detail_code = (errno == ELOOP) ? "cloud_unsafe_path" : "cloud_local_file";
        return (errno == ELOOP) ? RS_ERR_INVALID_ARG : RS_ERR_IO;
    }

    struct ScopedFd {
        int fd;
        ~ScopedFd() {
            if (fd >= 0) ::close(fd);
        }
    } guard{fd};

    struct stat before {};
    if (::fstat(fd, &before) != 0 || !S_ISREG(before.st_mode) || before.st_uid != ::getuid()) {
        out_detail_code = "cloud_local_file";
        return RS_ERR_IO;
    }
    if (before.st_size < 0 || static_cast<uint64_t>(before.st_size) > RS_MAX_CLOUD_FILE_BYTES) {
        out_detail_code = "cloud_file_too_large";
        return RS_ERR_CLOUD_TOO_LARGE;
    }

    const size_t expected_size = static_cast<size_t>(before.st_size);
    std::vector<uint8_t> buf(expected_size);
    size_t offset = 0;
    while (offset < expected_size) {
        const ssize_t n = ::read(fd, buf.data() + offset, expected_size - offset);
        if (n < 0) {
            if (errno == EINTR) continue;
            out_detail_code = "cloud_local_file";
            return RS_ERR_IO;
        }
        if (n == 0) {
            out_detail_code = "cloud_local_changed";
            return RS_ERR_CLOUD_CONFLICT;
        }
        offset += static_cast<size_t>(n);
    }

    uint8_t extra = 0;
    const ssize_t tail = ::read(fd, &extra, 1);
    if (tail != 0) {
        out_detail_code = "cloud_local_changed";
        return RS_ERR_CLOUD_CONFLICT;
    }

    struct stat after {};
    if (::fstat(fd, &after) != 0 ||
        after.st_size != before.st_size ||
        after.st_ino != before.st_ino ||
        after.st_dev != before.st_dev
#if defined(__APPLE__)
        || after.st_mtimespec.tv_sec != before.st_mtimespec.tv_sec
        || after.st_mtimespec.tv_nsec != before.st_mtimespec.tv_nsec
#else
        || after.st_mtim.tv_sec != before.st_mtim.tv_sec
        || after.st_mtim.tv_nsec != before.st_mtim.tv_nsec
#endif
    ) {
        out_detail_code = "cloud_local_changed";
        return RS_ERR_CLOUD_CONFLICT;
    }

    out_bytes = std::move(buf);
    out_detail_code.clear();
    return RS_OK;
#else
    FILE* f = std::fopen(source_path.string().c_str(), "rb");
    if (!f) {
        out_detail_code = "cloud_local_file";
        return RS_ERR_IO;
    }
    std::error_code ec;
    const auto sz = std::filesystem::file_size(source_path, ec);
    if (ec || sz > RS_MAX_CLOUD_FILE_BYTES) {
        std::fclose(f);
        out_detail_code = "cloud_file_too_large";
        return RS_ERR_CLOUD_TOO_LARGE;
    }
    std::vector<uint8_t> buf(static_cast<size_t>(sz));
    const size_t read_n = buf.empty() ? 0 : std::fread(buf.data(), 1, buf.size(), f);
    std::fclose(f);
    if (read_n != buf.size()) {
        out_detail_code = "cloud_local_file";
        return RS_ERR_IO;
    }
    out_bytes = std::move(buf);
    out_detail_code.clear();
    return RS_OK;
#endif
}

rs_error_t CloudService::write_atomic_staged(
    const std::filesystem::path& destination_path,
    const std::filesystem::path& allowed_root,
    std::span<const uint8_t> bytes,
    bool overwrite_existing,
    std::string& out_detail_code,
    const std::function<bool()>& pre_commit_verify) {
    if (bytes.size() > RS_MAX_CLOUD_FILE_BYTES) {
        out_detail_code = "cloud_file_too_large";
        return RS_ERR_CLOUD_TOO_LARGE;
    }

    const PathMode mode = overwrite_existing ? PathMode::AllowOverwrite : PathMode::MustNotExist;
    const rs_error_t path_err = validate_confined_path(destination_path, allowed_root, mode, out_detail_code);
    if (path_err != RS_OK) {
        return path_err;
    }

    std::array<uint8_t, 16> rand_id{};
    if (!core::random_bytes(rand_id)) {
        out_detail_code = "cloud_local_file";
        return RS_ERR_INTERNAL;
    }

    const std::filesystem::path staging_path = destination_path.parent_path() /
        (".ready-steam-cloud-" + core::hex_encode(rand_id, false));

#if !defined(_WIN32)
    const int fd = ::open(
        staging_path.c_str(),
        O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
        0600);
    if (fd < 0) {
        out_detail_code = "cloud_local_file";
        return RS_ERR_IO;
    }

    auto cleanup_staging = [&]() {
        ::unlink(staging_path.c_str());
    };

    size_t written = 0;
    while (written < bytes.size()) {
        const ssize_t n = ::write(fd, bytes.data() + written, bytes.size() - written);
        if (n < 0) {
            if (errno == EINTR) continue;
            ::close(fd);
            cleanup_staging();
            out_detail_code = "cloud_local_file";
            return RS_ERR_IO;
        }
        written += static_cast<size_t>(n);
    }

    if (::fsync(fd) != 0) {
        ::close(fd);
        cleanup_staging();
        out_detail_code = "cloud_local_file";
        return RS_ERR_IO;
    }
    ::close(fd);

    if (pre_commit_verify && !pre_commit_verify()) {
        cleanup_staging();
        out_detail_code = "disconnected";
        return RS_ERR_DISCONNECTED;
    }

    if (!overwrite_existing) {
#if defined(__APPLE__)
        if (::renamex_np(staging_path.c_str(), destination_path.c_str(), RENAME_EXCL) != 0) {
            const int err = errno;
            cleanup_staging();
            if (err == EEXIST) {
                out_detail_code = "cloud_destination_exists";
                return RS_ERR_CLOUD_CONFLICT;
            }
            out_detail_code = "cloud_local_file";
            return RS_ERR_IO;
        }
#else
        struct stat existing {};
        if (::lstat(destination_path.c_str(), &existing) == 0) {
            cleanup_staging();
            out_detail_code = "cloud_destination_exists";
            return RS_ERR_CLOUD_CONFLICT;
        }
        if (::rename(staging_path.c_str(), destination_path.c_str()) != 0) {
            cleanup_staging();
            out_detail_code = "cloud_local_file";
            return RS_ERR_IO;
        }
#endif
    } else {
        if (::rename(staging_path.c_str(), destination_path.c_str()) != 0) {
            cleanup_staging();
            out_detail_code = "cloud_local_file";
            return RS_ERR_IO;
        }
    }

    out_detail_code.clear();
    return RS_OK;
#else
    std::error_code ec;
    FILE* f = std::fopen(staging_path.string().c_str(), "wb");
    if (!f) {
        out_detail_code = "cloud_local_file";
        return RS_ERR_IO;
    }
    const size_t wrote = bytes.empty() ? 0 : std::fwrite(bytes.data(), 1, bytes.size(), f);
    std::fflush(f);
    std::fclose(f);
    if (wrote != bytes.size()) {
        std::filesystem::remove(staging_path, ec);
        out_detail_code = "cloud_local_file";
        return RS_ERR_IO;
    }
    if (pre_commit_verify && !pre_commit_verify()) {
        std::filesystem::remove(staging_path, ec);
        out_detail_code = "disconnected";
        return RS_ERR_DISCONNECTED;
    }
    if (!overwrite_existing && std::filesystem::exists(destination_path, ec)) {
        std::filesystem::remove(staging_path, ec);
        out_detail_code = "cloud_destination_exists";
        return RS_ERR_CLOUD_CONFLICT;
    }
    std::filesystem::rename(staging_path, destination_path, ec);
    if (ec) {
        std::filesystem::remove(staging_path, ec);
        out_detail_code = "cloud_local_file";
        return RS_ERR_IO;
    }
    out_detail_code.clear();
    return RS_OK;
#endif
}

rs_error_t CloudService::download_verified_bytes(
    const HttpExecutor& http_exec,
    std::string_view url,
    uint32_t expected_size,
    std::string_view expected_sha1_hex,
    std::atomic<bool>& cancel_flag,
    std::vector<uint8_t>& out_bytes,
    std::string& out_detail_code,
    const CloudHttpOptions& opts) {
    out_bytes.clear();
    if (expected_size > RS_MAX_CLOUD_FILE_BYTES) {
        out_detail_code = "cloud_file_too_large";
        return RS_ERR_CLOUD_TOO_LARGE;
    }
    if (!is_valid_sha1_hex(expected_sha1_hex)) {
        out_detail_code = "invalid_request";
        return RS_ERR_INVALID_ARG;
    }
    if (!validate_endpoint_url(url, opts)) {
        out_detail_code = "cloud_invalid_endpoint";
        return RS_ERR_PROTOCOL;
    }

    const networking::HttpRequest req = build_download_request(url, &cancel_flag, opts);
    if (opts.session_is_current && !opts.session_is_current()) {
        out_detail_code = "cloud_session_changed";
        return RS_ERR_DISCONNECTED;
    }
    networking::HttpResponse resp = http_exec(req);
    if (opts.session_is_current && !opts.session_is_current()) {
        out_detail_code = "cloud_session_changed";
        return RS_ERR_DISCONNECTED;
    }
    if (resp.error == RS_ERR_CLOUD_TOO_LARGE) {
        out_detail_code = "cloud_file_too_large";
        return RS_ERR_CLOUD_TOO_LARGE;
    }
    if (resp.error == RS_ERR_CANCELLED) {
        out_detail_code = "cancelled";
        return RS_ERR_CANCELLED;
    }
    if (resp.error != RS_OK) {
        out_detail_code = "cloud_transfer_failed";
        return resp.error;
    }
    if (resp.status_code != 200) {
        out_detail_code = "cloud_transfer_failed";
        return RS_ERR_NETWORK;
    }
    if (resp.body.size() > RS_MAX_CLOUD_FILE_BYTES) {
        out_detail_code = "cloud_file_too_large";
        return RS_ERR_CLOUD_TOO_LARGE;
    }
    if (resp.body.size() != expected_size) {
        out_detail_code = "cloud_integrity";
        return RS_ERR_CLOUD_INTEGRITY;
    }

    const std::string actual_sha = compute_sha1_hex(resp.body);
    if (!sha1_equals(actual_sha, expected_sha1_hex)) {
        out_detail_code = "cloud_integrity";
        return RS_ERR_CLOUD_INTEGRITY;
    }

    out_bytes = std::move(resp.body);
    out_detail_code.clear();
    return RS_OK;
}

rs_error_t CloudService::upload_http_bytes(
    const HttpExecutor& http_exec,
    const ::CCloud_BeginHTTPUpload_Response& target,
    std::span<const uint8_t> payload,
    std::atomic<bool>& cancel_flag,
    std::string& out_detail_code,
    const CloudHttpOptions& opts) {
    networking::HttpRequest req;
    const rs_error_t build_err = build_upload_request(
        target, payload, &cancel_flag, req, out_detail_code, opts);
    if (build_err != RS_OK) {
        return build_err;
    }

    if (opts.session_is_current && !opts.session_is_current()) {
        out_detail_code = "cloud_session_changed";
        return RS_ERR_DISCONNECTED;
    }
    const networking::HttpResponse resp = http_exec(req);
    if (opts.session_is_current && !opts.session_is_current()) {
        out_detail_code = "cloud_session_changed";
        return RS_ERR_DISCONNECTED;
    }
    if (resp.error == RS_ERR_CANCELLED) {
        out_detail_code = "cancelled";
        return RS_ERR_CANCELLED;
    }
    if (resp.error != RS_OK) {
        out_detail_code = "cloud_transfer_failed";
        return resp.error;
    }
    if (resp.status_code < 200 || resp.status_code >= 300) {
        out_detail_code = "cloud_transfer_failed";
        return RS_ERR_NETWORK;
    }

    out_detail_code.clear();
    return RS_OK;
}

CloudListResult CloudService::list_files(
    networking::SteamCMClient& cm_client,
    uint64_t expected_account_steam_id,
    uint32_t app_id,
    uint32_t offset,
    std::atomic<bool>& cancel_flag,
    std::chrono::milliseconds timeout,
    const RpcSender& custom_rpc,
    const CloudSessionCheck& session_is_current) {
    CloudListResult res;
    res.app_id = app_id;
    res.offset = offset;

    if (app_id == 0 || offset > kMaxOffset) {
        res.error = RS_ERR_INVALID_ARG;
        res.result_info = core::make_result_info(RS_ERR_INVALID_ARG, 0, RS_FAIL_REASON_NONE, 0, "invalid_request");
        return res;
    }

    CCloud_EnumerateUserFiles_Request req;
    req.set_appid(app_id);
    req.set_start_index(offset);
    req.set_count(kPageSize);
    req.set_extended_details(true);

    protocol::JobResult jr;
    rs_result_info_t err_info{};
    if (!execute_cloud_rpc(
            cm_client,
            expected_account_steam_id,
            "Cloud.EnumerateUserFiles#1",
            req,
            cancel_flag,
            timeout,
            custom_rpc,
            session_is_current,
            jr,
            err_info)) {
        res.error = err_info.error;
        res.result_info = err_info;
        return res;
    }

    CCloud_EnumerateUserFiles_Response page;
    if (!page.ParseFromArray(jr.packet.body.data(), static_cast<int>(jr.packet.body.size())) ||
        static_cast<uint32_t>(page.files_size()) > kPageSize) {
        res.error = RS_ERR_PROTOCOL;
        res.result_info = core::make_result_info(
            RS_ERR_PROTOCOL, 0, RS_FAIL_REASON_NONE, 0, "cloud_invalid_response");
        return res;
    }

    const uint32_t next = offset + static_cast<uint32_t>(page.files_size());
    res.has_more = (next > offset && next < page.total_files() && next <= kMaxOffset);
    res.next_offset = res.has_more ? next : 0u;

    for (const auto& f : page.files()) {
        if (f.appid() != app_id || !is_valid_cloud_filename(f.filename())) {
            continue;
        }
        CloudFileInfoModel item;
        item.size_bytes = f.file_size();
        item.modified_unix = static_cast<int64_t>(f.timestamp());
        item.name = f.filename();
        item.sha1_hex = is_valid_sha1_hex(f.file_sha())
            ? core::ascii_tolower(f.file_sha())
            : std::string{};
        item.url = f.url();
        for (const auto& p : f.platforms_to_sync()) {
            item.platforms_to_sync.push_back(p);
        }
        res.files.push_back(std::move(item));
    }

    res.error = RS_OK;
    res.result_info = core::make_ok_result_info();
    return res;
}

CloudTransferResult CloudService::download_file(
    networking::SteamCMClient& cm_client,
    networking::HttpClient& http_client,
    uint64_t expected_account_steam_id,
    uint32_t app_id,
    uint32_t offset,
    std::string_view name,
    std::string_view expected_sha1_hex,
    const std::filesystem::path& destination_path,
    std::atomic<bool>& cancel_flag,
    std::chrono::milliseconds timeout,
    const RpcSender& custom_rpc,
    const HttpExecutor& custom_http,
    const CloudHttpOptions& opts) {
    CloudTransferResult res;
    res.app_id = app_id;

    if (app_id == 0 || offset > kMaxOffset ||
        !is_valid_cloud_filename(name) || !is_valid_sha1_hex(expected_sha1_hex)) {
        res.error = RS_ERR_INVALID_ARG;
        res.result_info = core::make_result_info(RS_ERR_INVALID_ARG, 0, RS_FAIL_REASON_NONE, 0, "invalid_request");
        return res;
    }

    std::string detail;
    const rs_error_t dest_err = validate_confined_path(
        destination_path, opts.allowed_local_root, PathMode::MustNotExist, detail);
    if (dest_err != RS_OK) {
        res.error = dest_err;
        res.result_info = core::make_result_info(dest_err, 0, RS_FAIL_REASON_NONE, 0, detail);
        return res;
    }

    CCloud_EnumerateUserFiles_Request enum_req;
    enum_req.set_appid(app_id);
    enum_req.set_start_index(offset);
    enum_req.set_count(kPageSize);
    enum_req.set_extended_details(true);

    protocol::JobResult jr;
    rs_result_info_t err_info{};
    if (!execute_cloud_rpc(
            cm_client,
            expected_account_steam_id,
            "Cloud.EnumerateUserFiles#1",
            enum_req,
            cancel_flag,
            timeout,
            custom_rpc,
            opts.session_is_current,
            jr,
            err_info)) {
        res.error = err_info.error;
        res.result_info = err_info;
        return res;
    }

    CCloud_EnumerateUserFiles_Response page;
    CCloud_UserFile target_file;
    bool found = false;
    bool ambiguous = false;
    if (!page.ParseFromArray(jr.packet.body.data(), static_cast<int>(jr.packet.body.size())) ||
        !find_single_file_in_page(page, app_id, name, target_file, found, ambiguous)) {
        res.error = RS_ERR_PROTOCOL;
        res.result_info = core::make_result_info(
            RS_ERR_PROTOCOL, 0, RS_FAIL_REASON_NONE, 0, "cloud_invalid_response");
        return res;
    }

    if (ambiguous || !found || !sha1_equals(target_file.file_sha(), expected_sha1_hex)) {
        res.error = RS_ERR_CLOUD_VERSION_CHANGED;
        res.result_info = core::make_result_info(
            RS_ERR_CLOUD_VERSION_CHANGED, 0, RS_FAIL_REASON_NONE, 0, "cloud_version_changed");
        return res;
    }

    const HttpExecutor http_exec = custom_http
        ? custom_http
        : [&](const networking::HttpRequest& r) { return http_client.execute(r); };

    std::vector<uint8_t> downloaded;
    const rs_error_t dl_err = download_verified_bytes(
        http_exec,
        target_file.url(),
        target_file.file_size(),
        expected_sha1_hex,
        cancel_flag,
        downloaded,
        detail,
        opts);
    if (dl_err != RS_OK) {
        res.error = dl_err;
        res.result_info = core::make_result_info(dl_err, 0, RS_FAIL_REASON_NONE, 0, detail);
        return res;
    }

    auto verify_session = [&]() -> bool {
        if ((opts.session_is_current && !opts.session_is_current()) || cancel_flag.load(std::memory_order_acquire)) {
            return false;
        }
        if (!custom_rpc) {
            if (!cm_client.is_connected()) return false;
            if (expected_account_steam_id != 0 && cm_client.steam_id() != expected_account_steam_id) return false;
        }
        return true;
    };

    const rs_error_t save_err = write_atomic_staged(
        destination_path,
        opts.allowed_local_root,
        downloaded,
        false,
        detail,
        verify_session);
    if (save_err != RS_OK) {
        res.error = save_err;
        res.result_info = core::make_result_info(save_err, 0, RS_FAIL_REASON_NONE, 0, detail);
        return res;
    }

    res.error = RS_OK;
    res.result_info = core::make_ok_result_info();
    res.bytes_transferred = static_cast<uint32_t>(downloaded.size());
    res.identical_noop = false;
    res.new_sha1_hex = core::ascii_tolower(expected_sha1_hex);
    res.status = "downloaded";
    return res;
}

CloudTransferResult CloudService::upload_file(
    networking::SteamCMClient& cm_client,
    networking::HttpClient& http_client,
    uint64_t expected_account_steam_id,
    uint32_t app_id,
    uint32_t offset,
    std::string_view name,
    std::string_view expected_remote_sha1_hex,
    const std::filesystem::path& source_path,
    const std::filesystem::path& backup_path,
    std::atomic<bool>& cancel_flag,
    std::chrono::milliseconds timeout,
    const RpcSender& custom_rpc,
    const HttpExecutor& custom_http,
    const CloudHttpOptions& opts) {
    CloudTransferResult res;
    res.app_id = app_id;

    std::unique_lock<std::mutex> gate(upload_gate_, std::try_to_lock);
    if (!gate.owns_lock()) {
        res.error = RS_ERR_BUSY;
        res.result_info = core::make_result_info(RS_ERR_BUSY, 0, RS_FAIL_REASON_NONE, 0, "cloud_busy");
        return res;
    }

    const bool has_expected_remote = !expected_remote_sha1_hex.empty();
    if (app_id == 0 || offset > kMaxOffset || !is_valid_cloud_filename(name) ||
        (has_expected_remote && !is_valid_sha1_hex(expected_remote_sha1_hex))) {
        res.error = RS_ERR_INVALID_ARG;
        res.result_info = core::make_result_info(RS_ERR_INVALID_ARG, 0, RS_FAIL_REASON_NONE, 0, "invalid_request");
        return res;
    }

    std::string detail;
    const rs_error_t backup_path_err = validate_confined_path(
        backup_path, opts.allowed_local_root, PathMode::MustNotExist, detail);
    if (backup_path_err != RS_OK) {
        res.error = backup_path_err;
        res.result_info = core::make_result_info(backup_path_err, 0, RS_FAIL_REASON_NONE, 0, detail);
        return res;
    }

    // 1. EnumerateUserFiles to check remote version
    CCloud_EnumerateUserFiles_Request enum_req;
    enum_req.set_appid(app_id);
    enum_req.set_start_index(offset);
    enum_req.set_count(kPageSize);
    enum_req.set_extended_details(true);

    protocol::JobResult enum_jr;
    rs_result_info_t err_info{};
    if (!execute_cloud_rpc(
            cm_client,
            expected_account_steam_id,
            "Cloud.EnumerateUserFiles#1",
            enum_req,
            cancel_flag,
            timeout,
            custom_rpc,
            opts.session_is_current,
            enum_jr,
            err_info)) {
        res.error = err_info.error;
        res.result_info = err_info;
        return res;
    }

    CCloud_EnumerateUserFiles_Response page;
    CCloud_UserFile remote_file;
    bool found = false;
    bool ambiguous = false;
    if (!page.ParseFromArray(enum_jr.packet.body.data(), static_cast<int>(enum_jr.packet.body.size())) ||
        !find_single_file_in_page(page, app_id, name, remote_file, found, ambiguous)) {
        res.error = RS_ERR_PROTOCOL;
        res.result_info = core::make_result_info(
            RS_ERR_PROTOCOL, 0, RS_FAIL_REASON_NONE, 0, "cloud_invalid_response");
        return res;
    }

    if (has_expected_remote) {
        if (ambiguous || !found || !sha1_equals(remote_file.file_sha(), expected_remote_sha1_hex)) {
            res.error = RS_ERR_CLOUD_VERSION_CHANGED;
            res.result_info = core::make_result_info(
                RS_ERR_CLOUD_VERSION_CHANGED, 0, RS_FAIL_REASON_NONE, 0, "cloud_version_changed");
            return res;
        }
    } else {
        if (found || ambiguous) {
            res.error = RS_ERR_CLOUD_CONFLICT;
            res.result_info = core::make_result_info(
                RS_ERR_CLOUD_CONFLICT, 0, RS_FAIL_REASON_NONE, 0, "cloud_conflict");
            return res;
        }
    }

    // 2. Read local source file safely
    std::vector<uint8_t> local_bytes;
    const rs_error_t read_err = read_local_file_checked(
        source_path, opts.allowed_local_root, local_bytes, detail);
    if (read_err != RS_OK) {
        res.error = read_err;
        res.result_info = core::make_result_info(read_err, 0, RS_FAIL_REASON_NONE, 0, detail);
        return res;
    }
    const std::string local_sha = compute_sha1_hex(local_bytes);
    if (!is_valid_sha1_hex(local_sha)) {
        res.error = RS_ERR_INTERNAL;
        res.result_info = core::make_result_info(RS_ERR_INTERNAL, 0, RS_FAIL_REASON_NONE, 0, "sha1_failed");
        return res;
    }

    if (has_expected_remote && sha1_equals(local_sha, expected_remote_sha1_hex)) {
        res.error = RS_OK;
        res.result_info = core::make_ok_result_info();
        res.bytes_transferred = 0;
        res.identical_noop = true;
        res.new_sha1_hex = local_sha;
        res.status = "identical";
        return res;
    }

    const HttpExecutor http_exec = custom_http
        ? custom_http
        : [&](const networking::HttpRequest& r) { return http_client.execute(r); };

    auto verify_session = [&]() -> bool {
        if ((opts.session_is_current && !opts.session_is_current()) || cancel_flag.load(std::memory_order_acquire)) {
            return false;
        }
        if (!custom_rpc) {
            if (!cm_client.is_connected()) return false;
            if (expected_account_steam_id != 0 && cm_client.steam_id() != expected_account_steam_id) return false;
        }
        return true;
    };

    // 3. Mandatory backup of previous remote file before upload replacement
    if (has_expected_remote) {
        std::vector<uint8_t> previous_bytes;
        const rs_error_t prev_dl_err = download_verified_bytes(
            http_exec,
            remote_file.url(),
            remote_file.file_size(),
            expected_remote_sha1_hex,
            cancel_flag,
            previous_bytes,
            detail,
            opts);
        if (prev_dl_err != RS_OK) {
            res.error = prev_dl_err;
            res.result_info = core::make_result_info(prev_dl_err, 0, RS_FAIL_REASON_NONE, 0, detail);
            return res;
        }

        const rs_error_t backup_err = write_atomic_staged(
            backup_path,
            opts.allowed_local_root,
            previous_bytes,
            false,
            detail,
            verify_session);
        if (backup_err != RS_OK) {
            res.error = backup_err;
            res.result_info = core::make_result_info(backup_err, 0, RS_FAIL_REASON_NONE, 0, detail);
            return res;
        }
    }

    // 4. GetAppFileChangelist
    CCloud_GetAppFileChangelist_Request cl_req;
    cl_req.set_appid(app_id);
    protocol::JobResult cl_jr;
    if (!execute_cloud_rpc(
            cm_client,
            expected_account_steam_id,
            "Cloud.GetAppFileChangelist#1",
            cl_req,
            cancel_flag,
            timeout,
            custom_rpc,
            opts.session_is_current,
            cl_jr,
            err_info)) {
        res.error = err_info.error;
        res.result_info = err_info;
        return res;
    }

    CCloud_GetAppFileChangelist_Response cl_resp;
    if (!cl_resp.ParseFromArray(cl_jr.packet.body.data(), static_cast<int>(cl_jr.packet.body.size())) ||
        !cl_resp.has_current_change_number()) {
        res.error = RS_ERR_PROTOCOL;
        res.result_info = core::make_result_info(
            RS_ERR_PROTOCOL, 0, RS_FAIL_REASON_NONE, 0, "cloud_invalid_response");
        return res;
    }

    // 5. Re-verify remote state via GetSingleFileInfo before starting upload batch
    const rs_error_t pre_ver_err = verify_single_file_version(
        cm_client,
        expected_account_steam_id,
        app_id,
        name,
        expected_remote_sha1_hex,
        !has_expected_remote,
        cancel_flag,
        timeout,
        custom_rpc,
        opts.session_is_current,
        err_info);
    if (pre_ver_err != RS_OK) {
        res.error = pre_ver_err;
        res.result_info = err_info;
        return res;
    }

    // 6. BeginAppUploadBatch
    CCloud_BeginAppUploadBatch_Request batch_req;
    batch_req.set_appid(app_id);
    batch_req.set_machine_name("Ready");
    batch_req.add_files_to_upload(std::string(name));

    protocol::JobResult batch_jr;
    if (!execute_cloud_rpc(
            cm_client,
            expected_account_steam_id,
            "Cloud.BeginAppUploadBatch#1",
            batch_req,
            cancel_flag,
            timeout,
            custom_rpc,
            opts.session_is_current,
            batch_jr,
            err_info)) {
        res.error = err_info.error;
        res.result_info = err_info;
        return res;
    }

    CCloud_BeginAppUploadBatch_Response batch_resp;
    if (!batch_resp.ParseFromArray(batch_jr.packet.body.data(), static_cast<int>(batch_jr.packet.body.size())) ||
        batch_resp.batch_id() == 0 ||
        !batch_resp.has_app_change_number()) {
        res.error = RS_ERR_PROTOCOL;
        res.result_info = core::make_result_info(
            RS_ERR_PROTOCOL, 0, RS_FAIL_REASON_NONE, 0, "cloud_invalid_response");
        return res;
    }

    bool upload_started = false;
    bool commit_sent = false;
    bool committed = false;

    auto finalize_batch = [&]() {
        std::atomic<bool> no_cancel{false};
        if (upload_started && !commit_sent) {
            CCloud_CommitHTTPUpload_Request abort_req;
            abort_req.set_transfer_succeeded(false);
            abort_req.set_appid(app_id);
            abort_req.set_filename(std::string(name));
            abort_req.set_file_sha(local_sha);
            protocol::JobResult abort_jr;
            rs_result_info_t ignored{};
            execute_cloud_rpc(
                cm_client,
                expected_account_steam_id,
                "Cloud.CommitHTTPUpload#1",
                abort_req,
                no_cancel,
                std::chrono::seconds(5),
                custom_rpc,
                opts.session_is_current,
                abort_jr,
                ignored);
        }

        CCloud_CompleteAppUploadBatch_Request fin_req;
        fin_req.set_appid(app_id);
        fin_req.set_batch_id(batch_resp.batch_id());
        fin_req.set_batch_eresult(static_cast<uint32_t>(
            committed ? core::EResult::OK : core::EResult::Fail));
        protocol::JobResult fin_jr;
        rs_result_info_t fin_info{};
        const bool fin_ok = execute_cloud_rpc(
            cm_client,
            expected_account_steam_id,
            "Cloud.CompleteAppUploadBatchBlocking#1",
            fin_req,
            no_cancel,
            std::chrono::seconds(10),
            custom_rpc,
            opts.session_is_current,
            fin_jr,
            fin_info);
        return fin_ok;
    };

    if (batch_resp.app_change_number() != cl_resp.current_change_number()) {
        finalize_batch();
        res.error = RS_ERR_CLOUD_VERSION_CHANGED;
        res.result_info = core::make_result_info(
            RS_ERR_CLOUD_VERSION_CHANGED, 0, RS_FAIL_REASON_NONE, 0, "cloud_version_changed");
        return res;
    }

    // 7. BeginHTTPUpload
    CCloud_BeginHTTPUpload_Request begin_req;
    begin_req.set_appid(app_id);
    begin_req.set_filename(std::string(name));
    begin_req.set_file_size(static_cast<uint32_t>(local_bytes.size()));
    begin_req.set_file_sha(local_sha);
    begin_req.set_is_public(false);
    begin_req.set_upload_batch_id(batch_resp.batch_id());
    for (const auto& p : remote_file.platforms_to_sync()) {
        begin_req.add_platforms_to_sync(p);
    }

    protocol::JobResult begin_jr;
    if (!execute_cloud_rpc(
            cm_client,
            expected_account_steam_id,
            "Cloud.BeginHTTPUpload#1",
            begin_req,
            cancel_flag,
            timeout,
            custom_rpc,
            opts.session_is_current,
            begin_jr,
            err_info)) {
        finalize_batch();
        res.error = err_info.error;
        res.result_info = err_info;
        return res;
    }

    CCloud_BeginHTTPUpload_Response target;
    if (!target.ParseFromArray(begin_jr.packet.body.data(), static_cast<int>(begin_jr.packet.body.size()))) {
        finalize_batch();
        res.error = RS_ERR_PROTOCOL;
        res.result_info = core::make_result_info(
            RS_ERR_PROTOCOL, 0, RS_FAIL_REASON_NONE, 0, "cloud_invalid_response");
        return res;
    }

    upload_started = true;

    // 8. Bounded HTTP PUT
    const rs_error_t put_err = upload_http_bytes(
        http_exec, target, local_bytes, cancel_flag, detail, opts);
    if (put_err != RS_OK) {
        finalize_batch();
        res.error = put_err;
        res.result_info = core::make_result_info(put_err, 0, RS_FAIL_REASON_NONE, 0, detail);
        return res;
    }

    // 9. Re-verify remote version before committing
    const rs_error_t mid_ver_err = verify_single_file_version(
        cm_client,
        expected_account_steam_id,
        app_id,
        name,
        expected_remote_sha1_hex,
        !has_expected_remote,
        cancel_flag,
        timeout,
        custom_rpc,
        opts.session_is_current,
        err_info);
    if (mid_ver_err != RS_OK) {
        finalize_batch();
        res.error = mid_ver_err;
        res.result_info = err_info;
        return res;
    }

    // 10. CommitHTTPUpload
    commit_sent = true;
    CCloud_CommitHTTPUpload_Request commit_req;
    commit_req.set_transfer_succeeded(true);
    commit_req.set_appid(app_id);
    commit_req.set_filename(std::string(name));
    commit_req.set_file_sha(local_sha);

    protocol::JobResult commit_jr;
    if (!execute_cloud_rpc(
            cm_client,
            expected_account_steam_id,
            "Cloud.CommitHTTPUpload#1",
            commit_req,
            cancel_flag,
            timeout,
            custom_rpc,
            opts.session_is_current,
            commit_jr,
            err_info)) {
        finalize_batch();
        res.error = err_info.error;
        res.result_info = err_info;
        return res;
    }

    CCloud_CommitHTTPUpload_Response commit_resp;
    if (!commit_resp.ParseFromArray(commit_jr.packet.body.data(), static_cast<int>(commit_jr.packet.body.size())) ||
        !commit_resp.file_committed()) {
        finalize_batch();
        res.error = RS_ERR_PROTOCOL;
        res.result_info = core::make_result_info(
            RS_ERR_PROTOCOL, 0, RS_FAIL_REASON_NONE, 0, "cloud_upload_unconfirmed");
        return res;
    }

    committed = true;
    if (!finalize_batch()) {
        res.error = RS_ERR_PROTOCOL;
        res.result_info = core::make_result_info(
            RS_ERR_PROTOCOL, 0, RS_FAIL_REASON_NONE, 0, "cloud_upload_unconfirmed");
        return res;
    }

    // 11. Confirm final remote state matches local_sha
    const rs_error_t post_ver_err = verify_single_file_version(
        cm_client,
        expected_account_steam_id,
        app_id,
        name,
        local_sha,
        false,
        cancel_flag,
        timeout,
        custom_rpc,
        opts.session_is_current,
        err_info);
    if (post_ver_err != RS_OK) {
        res.error = RS_ERR_PROTOCOL;
        res.result_info = core::make_result_info(
            RS_ERR_PROTOCOL, 0, RS_FAIL_REASON_NONE, 0, "cloud_upload_unconfirmed");
        return res;
    }

    res.error = RS_OK;
    res.result_info = core::make_ok_result_info();
    res.bytes_transferred = static_cast<uint32_t>(local_bytes.size());
    res.identical_noop = false;
    res.new_sha1_hex = local_sha;
    res.status = "uploaded";
    return res;
}

} // namespace readysteam::cloud
