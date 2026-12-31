// SPDX-License-Identifier: GPL-3.0-only
#include "ContentProvider/CDNClient.hpp"
#include "Core/ErrorMapping.hpp"
#include "Core/StringUtils.hpp"
#include "Protocol/EMsg.hpp"

#include "steammessages_clientserver_2.pb.h"
#include "steammessages_contentsystem.steamclient.pb.h"

#include <algorithm>
#include <cctype>
#include <condition_variable>
#include <mutex>

namespace readysteam::content_provider {

namespace {

struct ServiceWaitState {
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

rs_error_t await_cm_job(
    networking::SteamCMClient& cm_client,
    uint64_t job_id,
    const std::shared_ptr<ServiceWaitState>& wait_state,
    std::atomic<bool>& cancel_flag,
    std::chrono::milliseconds timeout,
    protocol::JobResult& out_result) {
    if (job_id == protocol::kInvalidJobId) {
        return cm_client.is_connected() ? RS_ERR_INTERNAL : RS_ERR_DISCONNECTED;
    }

    const auto deadline = std::chrono::steady_clock::now() +
        (timeout.count() > 0 ? timeout : std::chrono::seconds(15));

    std::unique_lock<std::mutex> lock(wait_state->mutex);
    while (!wait_state->done) {
        if (cancel_flag.load(std::memory_order_acquire)) {
            lock.unlock();
            cm_client.cancel_job(job_id);
            return RS_ERR_CANCELLED;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            lock.unlock();
            cm_client.cancel_job(job_id);
            return RS_ERR_TIMEOUT;
        }
        const auto slice = std::min<std::chrono::milliseconds>(
            std::chrono::milliseconds(50),
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now));
        wait_state->cv.wait_for(lock, slice);
    }

    out_result = std::move(wait_state->result);
    switch (out_result.status) {
        case protocol::JobStatus::Completed:
            return RS_OK;
        case protocol::JobStatus::TimedOut:
            return RS_ERR_TIMEOUT;
        case protocol::JobStatus::Cancelled:
            return RS_ERR_CANCELLED;
        case protocol::JobStatus::Disconnected:
            return RS_ERR_DISCONNECTED;
        case protocol::JobStatus::RemoteFailed:
            return RS_ERR_NETWORK;
    }
    return RS_ERR_INTERNAL;
}

rs_error_t map_http_status(const networking::HttpResponse& resp) noexcept {
    if (resp.error != RS_OK) {
        return resp.error;
    }
    if (resp.status_code >= 200 && resp.status_code < 300) {
        return RS_OK;
    }
    if (resp.status_code == 401 || resp.status_code == 403) {
        return RS_ERR_NOT_AUTHORIZED;
    }
    if (resp.status_code == 404) {
        return RS_ERR_NOT_FOUND;
    }
    if (resp.status_code == 429 || resp.status_code == 503) {
        return RS_ERR_RATE_LIMITED;
    }
    return RS_ERR_NETWORK;
}

std::string build_cdn_url_internal(
    const CDNServerInfo& server,
    std::string_view relative_path,
    std::string_view cdn_auth_token,
    const CDNServerInfo* proxy_server,
    bool allow_insecure_http_for_tests) {
    const std::string origin_host = server.effective_host();
    if (!CDNClient::is_valid_host(origin_host) || relative_path.empty()) {
        return {};
    }

    const bool use_https = server.supports_https() || !allow_insecure_http_for_tests;
    if (!use_https && !allow_insecure_http_for_tests) {
        return {};
    }

    std::string scheme = use_https ? "https" : "http";
    std::string authority = origin_host;
    if (server.port_override != 0) {
        authority.push_back(':');
        authority.append(std::to_string(server.port_override));
    }

    std::string path;
    if (relative_path.front() != '/') {
        path.push_back('/');
    }
    path.append(relative_path);

    if (proxy_server != nullptr &&
        proxy_server->use_as_proxy &&
        !proxy_server->proxy_request_path_template.empty()) {
        const std::string proxy_host = proxy_server->effective_host();
        if (!CDNClient::is_valid_host(proxy_host)) {
            return {};
        }
        const bool proxy_https = proxy_server->supports_https() || !allow_insecure_http_for_tests;
        scheme = proxy_https ? "https" : "http";
        authority = proxy_host;
        if (proxy_server->port_override != 0) {
            authority.push_back(':');
            authority.append(std::to_string(proxy_server->port_override));
        }

        std::string templated = proxy_server->proxy_request_path_template;
        auto replace_all = [](std::string& target, std::string_view needle, std::string_view repl) {
            size_t pos = 0;
            while ((pos = target.find(needle, pos)) != std::string::npos) {
                target.replace(pos, needle.size(), repl);
                pos += repl.size();
            }
        };
        replace_all(templated, "%host%", origin_host);
        replace_all(templated, "%path%", path);
        if (templated.empty() || templated.front() != '/') {
            path = "/" + templated;
        } else {
            path = std::move(templated);
        }
    }

    std::string url = scheme + "://" + authority + path;
    std::string_view token = core::trim(cdn_auth_token);
    if (!token.empty()) {
        if (token.front() == '?' || token.front() == '&') {
            token.remove_prefix(1);
        }
        if (!token.empty()) {
            // Reject control characters or whitespace in token query
            for (unsigned char ch : token) {
                if (ch <= 0x20 || ch == '#') {
                    return {};
                }
            }
            url.push_back(url.find('?') == std::string::npos ? '?' : '&');
            url.append(token);
        }
    }
    return url;
}

} // namespace

std::string CDNServerInfo::effective_host() const {
    return !vhost.empty() ? vhost : host;
}

bool CDNServerInfo::supports_https() const noexcept {
    return !core::ascii_iequals(https_support, "unavailable");
}

bool CDNServerInfo::allows_app(uint32_t app_id) const noexcept {
    if (allowed_app_ids.empty()) {
        return true;
    }
    return std::find(allowed_app_ids.begin(), allowed_app_ids.end(), app_id) != allowed_app_ids.end();
}

CDNClient::CDNClient(const core::Logger* logger) noexcept
    : logger_(logger), http_client_(logger) {}

bool CDNClient::is_valid_host(std::string_view host) noexcept {
    if (host.empty() || host.size() > 255 || host.find("..") != std::string_view::npos) {
        return false;
    }
    if (host.front() == '[') {
        if (host.back() != ']' || host.size() < 3) {
            return false;
        }
        for (size_t i = 1; i + 1 < host.size(); ++i) {
            const unsigned char ch = static_cast<unsigned char>(host[i]);
            if (!std::isxdigit(ch) && ch != ':' && ch != '.') {
                return false;
            }
        }
        return true;
    }
    for (unsigned char ch : host) {
        if (!std::isalnum(ch) && ch != '.' && ch != '-') {
            return false;
        }
    }
    return host.front() != '.' && host.back() != '.' && host.front() != '-';
}

bool CDNClient::is_valid_sha1_hex(std::string_view sha_hex) noexcept {
    if (sha_hex.size() != 40u) {
        return false;
    }
    for (unsigned char ch : sha_hex) {
        if (!std::isxdigit(ch)) {
            return false;
        }
    }
    return true;
}

rs_error_t CDNClient::get_servers_for_steam_pipe(
    networking::SteamCMClient& cm_client,
    uint32_t cell_id,
    uint32_t max_servers,
    std::vector<CDNServerInfo>& out_servers,
    std::atomic<bool>& cancel_flag,
    std::chrono::milliseconds timeout) const {
    if (cancel_flag.load(std::memory_order_acquire)) {
        return RS_ERR_CANCELLED;
    }
    if (!cm_client.is_connected()) {
        return RS_ERR_NOT_ONLINE;
    }

    CContentServerDirectory_GetServersForSteamPipe_Request req;
    req.set_cell_id(cell_id);
    req.set_max_servers(max_servers == 0 ? 20u : std::min<uint32_t>(max_servers, 100u));

    std::vector<uint8_t> bytes;
    if (!serialize_proto(req, bytes)) {
        return RS_ERR_INTERNAL;
    }

    auto wait_state = std::make_shared<ServiceWaitState>();
    const uint64_t job_id = cm_client.send_service_method(
        "ContentServerDirectory.GetServersForSteamPipe#1",
        bytes,
        true,
        [wait_state](protocol::JobResult&& jr) {
            std::lock_guard<std::mutex> lock(wait_state->mutex);
            wait_state->result = std::move(jr);
            wait_state->done = true;
            wait_state->cv.notify_all();
        },
        timeout);

    protocol::JobResult jr;
    const rs_error_t wait_err = await_cm_job(cm_client, job_id, wait_state, cancel_flag, timeout, jr);
    if (wait_err != RS_OK) {
        return wait_err;
    }

    const auto eresult = static_cast<core::EResult>(jr.packet.proto_header.eresult());
    if (jr.packet.proto_header.has_eresult() && eresult != core::EResult::OK) {
        return core::map_eresult_to_rs_error(eresult);
    }

    CContentServerDirectory_GetServersForSteamPipe_Response resp;
    if (!resp.ParseFromArray(jr.packet.body.data(), static_cast<int>(jr.packet.body.size()))) {
        return RS_ERR_PROTOCOL;
    }

    std::vector<CDNServerInfo> servers;
    servers.reserve(static_cast<size_t>(resp.servers_size()));
    for (const auto& s : resp.servers()) {
        if (s.steam_china_only()) {
            continue;
        }
        CDNServerInfo info;
        info.type = s.type();
        info.source_id = s.source_id();
        info.cell_id = s.cell_id();
        info.load = s.load();
        info.weighted_load = s.weighted_load();
        info.steam_china_only = s.steam_china_only();
        info.host = s.host();
        info.vhost = s.vhost();
        info.use_as_proxy = s.use_as_proxy();
        info.proxy_request_path_template = s.proxy_request_path_template();
        info.https_support = s.https_support();
        info.priority_class = s.priority_class();
        for (uint32_t app_id : s.allowed_app_ids()) {
            info.allowed_app_ids.push_back(app_id);
        }
        for (const auto& bypass : s.bypass_proxies_of_type()) {
            info.bypass_proxies_of_type.push_back(bypass);
        }
        if (!is_valid_host(info.effective_host())) {
            continue;
        }
        servers.push_back(std::move(info));
    }

    std::stable_sort(
        servers.begin(),
        servers.end(),
        [](const CDNServerInfo& a, const CDNServerInfo& b) {
            if (a.priority_class != b.priority_class) {
                return a.priority_class < b.priority_class;
            }
            return a.weighted_load < b.weighted_load;
        });

    out_servers = std::move(servers);
    return RS_OK;
}

rs_error_t CDNClient::get_cdn_auth_token(
    networking::SteamCMClient& cm_client,
    uint32_t app_id,
    uint32_t depot_id,
    std::string_view host_name,
    CDNAuthToken& out_token,
    std::atomic<bool>& cancel_flag,
    std::chrono::milliseconds timeout) const {
    if (cancel_flag.load(std::memory_order_acquire)) {
        return RS_ERR_CANCELLED;
    }
    if (depot_id == 0 || !is_valid_host(host_name)) {
        return RS_ERR_INVALID_ARG;
    }
    if (!cm_client.is_connected()) {
        return RS_ERR_NOT_ONLINE;
    }

    CContentServerDirectory_GetCDNAuthToken_Request req;
    req.set_depot_id(depot_id);
    req.set_host_name(std::string(host_name));
    if (app_id != 0) {
        req.set_app_id(app_id);
    }

    std::vector<uint8_t> bytes;
    if (!serialize_proto(req, bytes)) {
        return RS_ERR_INTERNAL;
    }

    auto wait_state = std::make_shared<ServiceWaitState>();
    const uint64_t job_id = cm_client.send_service_method(
        "ContentServerDirectory.GetCDNAuthToken#1",
        bytes,
        true,
        [wait_state](protocol::JobResult&& jr) {
            std::lock_guard<std::mutex> lock(wait_state->mutex);
            wait_state->result = std::move(jr);
            wait_state->done = true;
            wait_state->cv.notify_all();
        },
        timeout);

    protocol::JobResult jr;
    const rs_error_t wait_err = await_cm_job(cm_client, job_id, wait_state, cancel_flag, timeout, jr);
    if (wait_err != RS_OK) {
        return wait_err;
    }

    const auto eresult = static_cast<core::EResult>(jr.packet.proto_header.eresult());
    if (jr.packet.proto_header.has_eresult() && eresult != core::EResult::OK) {
        return core::map_eresult_to_rs_error(eresult);
    }

    CContentServerDirectory_GetCDNAuthToken_Response resp;
    if (!resp.ParseFromArray(jr.packet.body.data(), static_cast<int>(jr.packet.body.size()))) {
        return RS_ERR_PROTOCOL;
    }

    out_token.token = resp.token();
    out_token.expiration_time = resp.expiration_time();
    return RS_OK;
}

rs_error_t CDNClient::get_manifest_request_code(
    networking::SteamCMClient& cm_client,
    uint32_t app_id,
    uint32_t depot_id,
    uint64_t manifest_id,
    std::string_view app_branch,
    std::string_view branch_password_hash,
    uint64_t& out_request_code,
    std::atomic<bool>& cancel_flag,
    std::chrono::milliseconds timeout) const {
    if (cancel_flag.load(std::memory_order_acquire)) {
        return RS_ERR_CANCELLED;
    }
    if (app_id == 0 || depot_id == 0 || manifest_id == 0) {
        return RS_ERR_INVALID_ARG;
    }
    if (!cm_client.is_connected()) {
        return RS_ERR_NOT_ONLINE;
    }

    CContentServerDirectory_GetManifestRequestCode_Request req;
    req.set_app_id(app_id);
    req.set_depot_id(depot_id);
    req.set_manifest_id(manifest_id);
    if (!app_branch.empty()) {
        req.set_app_branch(std::string(app_branch));
    }
    if (!branch_password_hash.empty()) {
        req.set_branch_password_hash(std::string(branch_password_hash));
    }

    std::vector<uint8_t> bytes;
    if (!serialize_proto(req, bytes)) {
        return RS_ERR_INTERNAL;
    }

    auto wait_state = std::make_shared<ServiceWaitState>();
    const uint64_t job_id = cm_client.send_service_method(
        "ContentServerDirectory.GetManifestRequestCode#1",
        bytes,
        true,
        [wait_state](protocol::JobResult&& jr) {
            std::lock_guard<std::mutex> lock(wait_state->mutex);
            wait_state->result = std::move(jr);
            wait_state->done = true;
            wait_state->cv.notify_all();
        },
        timeout);

    protocol::JobResult jr;
    const rs_error_t wait_err = await_cm_job(cm_client, job_id, wait_state, cancel_flag, timeout, jr);
    if (wait_err != RS_OK) {
        return wait_err;
    }

    const auto eresult = static_cast<core::EResult>(jr.packet.proto_header.eresult());
    if (jr.packet.proto_header.has_eresult() && eresult != core::EResult::OK) {
        return core::map_eresult_to_rs_error(eresult);
    }

    CContentServerDirectory_GetManifestRequestCode_Response resp;
    if (!resp.ParseFromArray(jr.packet.body.data(), static_cast<int>(jr.packet.body.size()))) {
        return RS_ERR_PROTOCOL;
    }

    out_request_code = resp.manifest_request_code();
    return RS_OK;
}

rs_error_t CDNClient::get_depot_decryption_key(
    networking::SteamCMClient& cm_client,
    uint32_t app_id,
    uint32_t depot_id,
    std::array<uint8_t, 32>& out_key,
    std::atomic<bool>& cancel_flag,
    std::chrono::milliseconds timeout) const {
    if (cancel_flag.load(std::memory_order_acquire)) {
        return RS_ERR_CANCELLED;
    }
    if (depot_id == 0) {
        return RS_ERR_INVALID_ARG;
    }
    if (!cm_client.is_connected()) {
        return RS_ERR_NOT_ONLINE;
    }

    CMsgClientGetDepotDecryptionKey req;
    req.set_depot_id(depot_id);
    if (app_id != 0) {
        req.set_app_id(app_id);
    }

    std::vector<uint8_t> bytes;
    if (!serialize_proto(req, bytes)) {
        return RS_ERR_INTERNAL;
    }

    ::CMsgProtoBufHeader hdr;
    auto wait_state = std::make_shared<ServiceWaitState>();
    const uint64_t job_id = cm_client.send_proto_job(
        protocol::EMsg::ClientGetDepotDecryptionKey,
        std::move(hdr),
        bytes,
        [wait_state](protocol::JobResult&& jr) {
            std::lock_guard<std::mutex> lock(wait_state->mutex);
            wait_state->result = std::move(jr);
            wait_state->done = true;
            wait_state->cv.notify_all();
        },
        timeout);

    protocol::JobResult jr;
    const rs_error_t wait_err = await_cm_job(cm_client, job_id, wait_state, cancel_flag, timeout, jr);
    if (wait_err != RS_OK) {
        return wait_err;
    }

    CMsgClientGetDepotDecryptionKeyResponse resp;
    if (!resp.ParseFromArray(jr.packet.body.data(), static_cast<int>(jr.packet.body.size()))) {
        return RS_ERR_PROTOCOL;
    }

    const auto eresult = static_cast<core::EResult>(resp.eresult());
    if (eresult != core::EResult::OK) {
        return core::map_eresult_to_rs_error(eresult);
    }
    if (resp.depot_id() != depot_id || resp.depot_encryption_key().size() != 32u) {
        return RS_ERR_PROTOCOL;
    }

    std::copy_n(
        reinterpret_cast<const uint8_t*>(resp.depot_encryption_key().data()),
        32,
        out_key.begin());
    return RS_OK;
}

std::string CDNClient::build_chunk_url(
    const CDNServerInfo& server,
    uint32_t depot_id,
    std::string_view sha_hex,
    std::string_view cdn_auth_token,
    const CDNServerInfo* proxy_server,
    bool allow_insecure_http_for_tests) {
    if (depot_id == 0 || !is_valid_sha1_hex(sha_hex)) {
        return {};
    }
    const std::string lower_sha = core::ascii_tolower(sha_hex);
    const std::string rel = "depot/" + std::to_string(depot_id) + "/chunk/" + lower_sha;
    return build_cdn_url_internal(server, rel, cdn_auth_token, proxy_server, allow_insecure_http_for_tests);
}

std::string CDNClient::build_manifest_url(
    const CDNServerInfo& server,
    uint32_t depot_id,
    uint64_t manifest_id,
    uint64_t manifest_request_code,
    std::string_view cdn_auth_token,
    const CDNServerInfo* proxy_server,
    bool include_manifest_version,
    bool allow_insecure_http_for_tests) {
    if (depot_id == 0 || manifest_id == 0) {
        return {};
    }
    std::string rel = "depot/" + std::to_string(depot_id) + "/manifest/" + std::to_string(manifest_id);
    if (include_manifest_version) {
        rel.append("/5");
    }
    if (manifest_request_code > 0) {
        rel.push_back('/');
        rel.append(std::to_string(manifest_request_code));
    }
    return build_cdn_url_internal(server, rel, cdn_auth_token, proxy_server, allow_insecure_http_for_tests);
}

rs_error_t CDNClient::fetch_manifest_bytes(
    const CDNServerInfo& server,
    uint32_t depot_id,
    uint64_t manifest_id,
    uint64_t manifest_request_code,
    std::string_view cdn_auth_token,
    std::vector<uint8_t>& out_bytes,
    std::atomic<bool>& cancel_flag,
    std::chrono::milliseconds timeout,
    const CDNServerInfo* proxy_server,
    bool allow_insecure_http_for_tests,
    size_t max_bytes) const {
    if (cancel_flag.load(std::memory_order_acquire)) {
        return RS_ERR_CANCELLED;
    }
    if (max_bytes == 0 || max_bytes > kDefaultMaxManifestBytes) {
        return RS_ERR_INVALID_ARG;
    }

    const std::string url = build_manifest_url(
        server,
        depot_id,
        manifest_id,
        manifest_request_code,
        cdn_auth_token,
        proxy_server,
        true,
        allow_insecure_http_for_tests);
    if (url.empty()) {
        return RS_ERR_INVALID_ARG;
    }

    networking::HttpRequest req;
    req.method = networking::HttpRequest::Method::Get;
    req.url = url;
    req.max_response_bytes = max_bytes;
    req.total_timeout = timeout.count() > 0 ? timeout : std::chrono::seconds(30);
    req.allow_insecure_http_for_tests = allow_insecure_http_for_tests;
    req.cancel_flag = &cancel_flag;

    networking::HttpResponse resp = http_client_.execute(req);
    const rs_error_t err = map_http_status(resp);
    if (err != RS_OK) {
        if (logger_) {
            logger_->warn(
                "CDNClient",
                "Manifest fetch failed for depot " + std::to_string(depot_id) +
                    " (status=" + std::to_string(resp.status_code) + ")");
        }
        return err;
    }

    out_bytes = std::move(resp.body);
    return RS_OK;
}

rs_error_t CDNClient::fetch_manifest(
    const CDNServerInfo& server,
    uint32_t depot_id,
    uint64_t manifest_id,
    uint64_t manifest_request_code,
    std::string_view cdn_auth_token,
    const std::array<uint8_t, 32>* depot_key,
    DepotManifest& out_manifest,
    std::atomic<bool>& cancel_flag,
    std::chrono::milliseconds timeout,
    const CDNServerInfo* proxy_server,
    bool allow_insecure_http_for_tests) const {
    std::vector<uint8_t> raw;
    const rs_error_t err = fetch_manifest_bytes(
        server,
        depot_id,
        manifest_id,
        manifest_request_code,
        cdn_auth_token,
        raw,
        cancel_flag,
        timeout,
        proxy_server,
        allow_insecure_http_for_tests);
    if (err != RS_OK) {
        return err;
    }

    rs_error_t parse_err = RS_OK;
    DepotManifest manifest;
    if (!DepotManifest::parse(raw, manifest, &parse_err)) {
        return parse_err != RS_OK ? parse_err : RS_ERR_PROTOCOL;
    }
    if (manifest.depot_id != depot_id || manifest.manifest_gid != manifest_id) {
        return RS_ERR_PROTOCOL;
    }
    if (manifest.filenames_encrypted && depot_key != nullptr) {
        if (!manifest.decrypt_filenames(*depot_key)) {
            return RS_ERR_CLOUD_INTEGRITY;
        }
    }

    out_manifest = std::move(manifest);
    return RS_OK;
}

rs_error_t CDNClient::fetch_chunk(
    const CDNServerInfo& server,
    uint32_t depot_id,
    std::string_view sha_hex,
    uint32_t expected_compressed_size,
    std::string_view cdn_auth_token,
    std::vector<uint8_t>& out_bytes,
    std::atomic<bool>& cancel_flag,
    std::chrono::milliseconds timeout,
    const CDNServerInfo* proxy_server,
    bool allow_insecure_http_for_tests,
    size_t max_bytes) const {
    if (cancel_flag.load(std::memory_order_acquire)) {
        return RS_ERR_CANCELLED;
    }
    if (max_bytes == 0 || max_bytes > kDefaultMaxChunkBytes) {
        return RS_ERR_INVALID_ARG;
    }

    const std::string url = build_chunk_url(
        server,
        depot_id,
        sha_hex,
        cdn_auth_token,
        proxy_server,
        allow_insecure_http_for_tests);
    if (url.empty()) {
        return RS_ERR_INVALID_ARG;
    }

    networking::HttpRequest req;
    req.method = networking::HttpRequest::Method::Get;
    req.url = url;
    req.reuse_chunk_connection = true;
    req.max_response_bytes = (expected_compressed_size > 0)
        ? std::min<size_t>(max_bytes, static_cast<size_t>(expected_compressed_size))
        : max_bytes;
    req.total_timeout = timeout.count() > 0 ? timeout : std::chrono::seconds(30);
    req.allow_insecure_http_for_tests = allow_insecure_http_for_tests;
    req.cancel_flag = &cancel_flag;

    networking::HttpResponse resp = http_client_.execute(req);
    const rs_error_t err = map_http_status(resp);
    if (err != RS_OK) {
        return err;
    }
    if (expected_compressed_size > 0 && resp.body.size() != expected_compressed_size) {
        return RS_ERR_PROTOCOL;
    }

    out_bytes = std::move(resp.body);
    return RS_OK;
}

} // namespace readysteam::content_provider
