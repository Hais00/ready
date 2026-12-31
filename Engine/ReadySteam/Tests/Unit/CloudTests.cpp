// SPDX-License-Identifier: GPL-3.0-only
#include <doctest/doctest.h>

#include "Cloud/CloudService.hpp"
#include "Core/StringUtils.hpp"
#include "Networking/HttpClient.hpp"
#include "Networking/SteamCMClient.hpp"

#include "steammessages_cloud.steamclient.pb.h"

#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>
#include <vector>

using namespace readysteam;
using namespace readysteam::cloud;

namespace {

std::filesystem::path fixtures_dir() {
    return std::filesystem::path(__FILE__).parent_path().parent_path() / "Fixtures" / "cloud";
}

std::vector<uint8_t> read_fixture_bytes(const std::string& filename) {
    const auto p = fixtures_dir() / filename;
    std::ifstream in(p, std::ios::binary);
    REQUIRE(in.good());
    return std::vector<uint8_t>(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

std::vector<uint8_t> serialize_msg(const google::protobuf::MessageLite& msg) {
    std::vector<uint8_t> out(msg.ByteSizeLong());
    if (!out.empty()) {
        msg.SerializeToArray(out.data(), static_cast<int>(out.size()));
    }
    return out;
}

class ScopedTempDir final {
public:
    ScopedTempDir() {
        const auto base = std::filesystem::canonical(std::filesystem::temp_directory_path());
        const auto unique = "rs_cloud_test_" + std::to_string(::getpid()) + "_" +
            std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
        path_ = base / unique;
        std::filesystem::create_directories(path_);
    }
    ~ScopedTempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }
    const std::filesystem::path& path() const noexcept { return path_; }

private:
    std::filesystem::path path_;
};

} // namespace

TEST_CASE("CloudService SHA-1 verification, endpoint validation, HTTP security flags, and 100 MB cap") {
    const auto v1_bytes = read_fixture_bytes("save_slot1.bin");
    const auto v2_bytes = read_fixture_bytes("save_slot1_v2.bin");

    std::ifstream mf_in(fixtures_dir() / "manifest.json");
    REQUIRE(mf_in.good());
    nlohmann::json manifest = nlohmann::json::parse(mf_in);
    const std::string v1_sha = manifest["files"][0]["sha1_hex"].get<std::string>();
    const std::string v2_sha = manifest["files"][1]["sha1_hex"].get<std::string>();

    CHECK(CloudService::is_valid_sha1_hex(v1_sha));
    CHECK(CloudService::compute_sha1_hex(v1_bytes) == v1_sha);
    CHECK(CloudService::compute_sha1_hex(v2_bytes) == v2_sha);
    CHECK(CloudService::sha1_equals(v1_sha, core::hex_encode(
        [&]() {
            std::vector<uint8_t> raw;
            core::hex_decode(v1_sha, raw);
            return raw;
        }(), true)));
    CHECK_FALSE(CloudService::is_valid_sha1_hex("short"));
    CHECK_FALSE(CloudService::is_valid_sha1_hex(std::string(40, 'z')));

    // Endpoint validation
    CHECK(CloudService::validate_endpoint_url("https://cloud.steamcontent.com/ugc/123"));
    CHECK_FALSE(CloudService::validate_endpoint_url("http://cloud.steamcontent.com/ugc/123"));
    CHECK_FALSE(CloudService::validate_endpoint_url("https://127.0.0.1/ugc/123"));
    CHECK_FALSE(CloudService::validate_endpoint_url("https://localhost/ugc/123"));
    CHECK_FALSE(CloudService::validate_endpoint_url("https://user@cloud.steamcontent.com/ugc/123"));
    CHECK_FALSE(CloudService::validate_endpoint_url("https://cloud.steamcontent.com:8443/ugc/123"));
    CHECK_FALSE(CloudService::validate_endpoint_url("https://cloud.steamcontent.com/ugc/123#frag"));

    // Download request security flags & 100 MB cap
    std::atomic<bool> cancel{false};
    const auto dl_req = CloudService::build_download_request(
        "https://cloud.steamcontent.com/ugc/123", &cancel);
    CHECK_FALSE(dl_req.follow_redirects);
    CHECK(dl_req.no_proxy);
    CHECK(dl_req.no_cookies);
    CHECK(dl_req.max_response_bytes == RS_MAX_CLOUD_FILE_BYTES);

    // Upload request explicit Host / Content-Length & header injection rejection
    CCloud_BeginHTTPUpload_Response target;
    target.set_url_host("upload.steamcontent.com");
    target.set_url_path("/put/item");
    target.set_use_https(true);
    auto* h1 = target.add_request_headers();
    h1->set_name("x-amz-meta-test");
    h1->set_value("1");

    networking::HttpRequest ul_req;
    std::string detail;
    REQUIRE(CloudService::build_upload_request(target, v1_bytes, &cancel, ul_req, detail) == RS_OK);
    CHECK_FALSE(ul_req.follow_redirects);
    CHECK(ul_req.no_proxy);
    CHECK(ul_req.no_cookies);
    bool saw_host = false;
    bool saw_len = false;
    for (const auto& [k, v] : ul_req.headers) {
        if (k == "Host") {
            CHECK(v == "upload.steamcontent.com");
            saw_host = true;
        }
        if (k == "Content-Length") {
            CHECK(v == std::to_string(v1_bytes.size()));
            saw_len = true;
        }
    }
    CHECK(saw_host);
    CHECK(saw_len);

    // Header CR/LF injection rejected
    auto* bad_hdr = target.add_request_headers();
    bad_hdr->set_name("X-Bad");
    bad_hdr->set_value("val\r\nInjected: yes");
    CHECK(CloudService::build_upload_request(target, v1_bytes, &cancel, ul_req, detail) == RS_ERR_PROTOCOL);

    // > 100 MB rejected on download & upload
    std::vector<uint8_t> out_bytes;
    auto noop_http = [](const networking::HttpRequest&) -> networking::HttpResponse {
        return {};
    };
    CHECK(CloudService::download_verified_bytes(
        noop_http,
        "https://cloud.steamcontent.com/ugc/big",
        RS_MAX_CLOUD_FILE_BYTES + 1u,
        v1_sha,
        cancel,
        out_bytes,
        detail) == RS_ERR_CLOUD_TOO_LARGE);

    auto too_large_http = [](const networking::HttpRequest&) -> networking::HttpResponse {
        networking::HttpResponse r;
        r.error = RS_ERR_CLOUD_TOO_LARGE;
        return r;
    };
    CHECK(CloudService::download_verified_bytes(
        too_large_http,
        "https://cloud.steamcontent.com/ugc/big",
        static_cast<uint32_t>(v1_bytes.size()),
        v1_sha,
        cancel,
        out_bytes,
        detail) == RS_ERR_CLOUD_TOO_LARGE);

    // SHA-1 integrity mismatch rejected with RS_ERR_CLOUD_INTEGRITY
    auto corrupt_http = [&](const networking::HttpRequest&) -> networking::HttpResponse {
        networking::HttpResponse r;
        r.error = RS_OK;
        r.status_code = 200;
        r.body = v2_bytes; // wrong bytes for v1_sha (even if same size adjusted)
        r.body.resize(v1_bytes.size());
        return r;
    };
    CHECK(CloudService::download_verified_bytes(
        corrupt_http,
        "https://cloud.steamcontent.com/ugc/corrupt",
        static_cast<uint32_t>(v1_bytes.size()),
        v1_sha,
        cancel,
        out_bytes,
        detail) == RS_ERR_CLOUD_INTEGRITY);
}

TEST_CASE("CloudService path confinement, symlink escape rejection, and atomic staging") {
    ScopedTempDir root;
    ScopedTempDir outside;
    const auto v1_bytes = read_fixture_bytes("save_slot1.bin");

    std::string detail;
    // Reject .. traversal
    CHECK(CloudService::validate_confined_path(
        root.path() / "sub" / ".." / "escape.bin",
        root.path(),
        CloudService::PathMode::MustNotExist,
        detail) == RS_ERR_INVALID_ARG);

    // Reject cloud filename traversal
    CHECK(CloudService::is_valid_cloud_filename("saves/slot1.bin"));
    CHECK_FALSE(CloudService::is_valid_cloud_filename("../etc/passwd"));
    CHECK_FALSE(CloudService::is_valid_cloud_filename("/abs/path"));
    CHECK_FALSE(CloudService::is_valid_cloud_filename("saves/../../secret"));

    // Reject symlink escape inside allowed_root
    const auto link_dir = root.path() / "evil_link";
    std::filesystem::create_directory_symlink(outside.path(), link_dir);
    CHECK(CloudService::validate_confined_path(
        link_dir / "escape.bin",
        root.path(),
        CloudService::PathMode::MustNotExist,
        detail) == RS_ERR_INVALID_ARG);

    // Atomic staging writes destination cleanly and leaves no staging temp files
    const auto dest = root.path() / "slot1.bin";
    REQUIRE(CloudService::write_atomic_staged(dest, root.path(), v1_bytes, false, detail) == RS_OK);
    std::vector<uint8_t> read_back;
    REQUIRE(CloudService::read_local_file_checked(dest, root.path(), read_back, detail) == RS_OK);
    CHECK(read_back == v1_bytes);

    for (const auto& entry : std::filesystem::directory_iterator(root.path())) {
        CHECK(entry.path().filename().string().rfind(".ready-steam-cloud-", 0) != 0);
    }

    // Existing destination rejected when overwrite_existing=false
    CHECK(CloudService::write_atomic_staged(dest, root.path(), v1_bytes, false, detail) ==
          RS_ERR_CLOUD_CONFLICT);
}

TEST_CASE("CloudService conflict policy, backup-before-replace, version-changed detection, and offline upload/download") {
    const auto v1_bytes = read_fixture_bytes("save_slot1.bin");
    const auto v2_bytes = read_fixture_bytes("save_slot1_v2.bin");
    const std::string v1_sha = CloudService::compute_sha1_hex(v1_bytes);
    const std::string v2_sha = CloudService::compute_sha1_hex(v2_bytes);

    // Three-way sync decision policy
    CHECK(CloudService::decide_sync(v1_sha, v1_sha, v1_sha) == CloudSyncDecision::Current);
    CHECK(CloudService::decide_sync(std::nullopt, v1_sha, std::nullopt) == CloudSyncDecision::Download);
    CHECK(CloudService::decide_sync(v1_sha, v2_sha, v1_sha) == CloudSyncDecision::Download);
    CHECK(CloudService::decide_sync(v2_sha, v1_sha, v1_sha) == CloudSyncDecision::Upload);
    CHECK(CloudService::decide_sync(v2_sha, v1_sha, std::string(40, '0')) == CloudSyncDecision::Conflict);
    CHECK(CloudService::decide_sync(v2_sha, v1_sha, std::nullopt) == CloudSyncDecision::Conflict);

    ScopedTempDir tmp;
    CloudHttpOptions opts;
    opts.allowed_local_root = tmp.path();

    networking::SteamCMClient cm;
    networking::HttpClient http;
    CloudService cloud;
    std::atomic<bool> cancel{false};

    const uint64_t acct = 76561198000000001ULL;
    const uint32_t app_id = 440;

    // Seed local v2 file for upload replacing remote v1
    const auto source_path = tmp.path() / "local_v2.bin";
    const auto backup_path = tmp.path() / "backup_v1.bin";
    {
        std::string detail;
        REQUIRE(CloudService::write_atomic_staged(source_path, tmp.path(), v2_bytes, false, detail) == RS_OK);
    }

    // Track remote state in synthetic in-memory server
    std::string remote_sha = v1_sha;
    std::vector<uint8_t> remote_bytes = v1_bytes;
    bool backup_existed_before_batch = false;
    bool batch_committed = false;

    auto mock_rpc = [&](std::string_view method, std::span<const uint8_t> req_bytes, protocol::JobRegistry::Callback cb, std::chrono::milliseconds) -> uint64_t {
        protocol::JobResult jr;
        jr.status = protocol::JobStatus::Completed;
        jr.packet.is_proto = true;
        jr.packet.proto_header.set_eresult(1);

        if (method == "Cloud.EnumerateUserFiles#1") {
            CCloud_EnumerateUserFiles_Response resp;
            resp.set_total_files(1);
            auto* f = resp.add_files();
            f->set_appid(app_id);
            f->set_filename("saves/slot1.bin");
            f->set_file_size(static_cast<uint32_t>(remote_bytes.size()));
            f->set_file_sha(remote_sha);
            f->set_timestamp(1700000001);
            f->set_url("https://cloud.steamcontent.com/ugc/slot1");
            jr.packet.body = serialize_msg(resp);
        } else if (method == "Cloud.GetAppFileChangelist#1") {
            CCloud_GetAppFileChangelist_Response resp;
            resp.set_current_change_number(42);
            jr.packet.body = serialize_msg(resp);
        } else if (method == "Cloud.GetSingleFileInfo#1") {
            CCloud_GetSingleFileInfo_Response resp;
            resp.set_app_id(app_id);
            resp.set_file_name("saves/slot1.bin");
            std::vector<uint8_t> sha_raw;
            core::hex_decode(remote_sha, sha_raw);
            resp.set_sha_file(sha_raw.data(), sha_raw.size());
            resp.set_is_explicit_delete(false);
            jr.packet.body = serialize_msg(resp);
        } else if (method == "Cloud.BeginAppUploadBatch#1") {
            // Mandatory invariant: backup must ALREADY exist on disk before batch starts!
            backup_existed_before_batch = std::filesystem::exists(backup_path);
            CCloud_BeginAppUploadBatch_Response resp;
            resp.set_batch_id(99);
            resp.set_app_change_number(42);
            jr.packet.body = serialize_msg(resp);
        } else if (method == "Cloud.BeginHTTPUpload#1") {
            CCloud_BeginHTTPUpload_Response resp;
            resp.set_url_host("upload.steamcontent.com");
            resp.set_url_path("/put/slot1");
            resp.set_use_https(true);
            jr.packet.body = serialize_msg(resp);
        } else if (method == "Cloud.CommitHTTPUpload#1") {
            CCloud_CommitHTTPUpload_Request req;
            req.ParseFromArray(req_bytes.data(), static_cast<int>(req_bytes.size()));
            CCloud_CommitHTTPUpload_Response resp;
            if (req.transfer_succeeded()) {
                remote_sha = req.file_sha();
                resp.set_file_committed(true);
            }
            jr.packet.body = serialize_msg(resp);
        } else if (method == "Cloud.CompleteAppUploadBatchBlocking#1") {
            CCloud_CompleteAppUploadBatch_Request req;
            req.ParseFromArray(req_bytes.data(), static_cast<int>(req_bytes.size()));
            batch_committed = (req.batch_eresult() == 1);
            CCloud_CompleteAppUploadBatch_Response resp;
            jr.packet.body = serialize_msg(resp);
        }

        cb(std::move(jr));
        return 1;
    };

    auto mock_http = [&](const networking::HttpRequest& req) -> networking::HttpResponse {
        networking::HttpResponse r;
        r.error = RS_OK;
        if (req.method == networking::HttpRequest::Method::Get) {
            r.status_code = 200;
            r.body = remote_bytes;
        } else if (req.method == networking::HttpRequest::Method::Put) {
            r.status_code = 200;
            remote_bytes.assign(req.body.begin(), req.body.end());
        }
        return r;
    };

    // Identical SHA-1 is a no-op
    const auto local_v1_path = tmp.path() / "local_v1.bin";
    const auto noop_backup = tmp.path() / "noop_backup.bin";
    {
        std::string detail;
        REQUIRE(CloudService::write_atomic_staged(local_v1_path, tmp.path(), v1_bytes, false, detail) == RS_OK);
    }
    const auto noop_res = cloud.upload_file(
        cm, http, acct, app_id, 0, "saves/slot1.bin", v1_sha,
        local_v1_path, noop_backup, cancel, std::chrono::seconds(5),
        mock_rpc, mock_http, opts);
    CHECK(noop_res.error == RS_OK);
    CHECK(noop_res.identical_noop);
    CHECK(noop_res.status == "identical");

    // Version mismatch detected before upload
    const auto stale_res = cloud.upload_file(
        cm, http, acct, app_id, 0, "saves/slot1.bin", std::string(40, '0'),
        source_path, backup_path, cancel, std::chrono::seconds(5),
        mock_rpc, mock_http, opts);
    CHECK(stale_res.error == RS_ERR_CLOUD_VERSION_CHANGED);
    CHECK_FALSE(std::filesystem::exists(backup_path));

    // Genuine upload backs up v1 to backup_path BEFORE batch begins, then uploads v2
    const auto ul_res = cloud.upload_file(
        cm, http, acct, app_id, 0, "saves/slot1.bin", v1_sha,
        source_path, backup_path, cancel, std::chrono::seconds(5),
        mock_rpc, mock_http, opts);
    CHECK(ul_res.error == RS_OK);
    CHECK(ul_res.status == "uploaded");
    CHECK(ul_res.new_sha1_hex == v2_sha);
    CHECK(backup_existed_before_batch);
    CHECK(batch_committed);

    std::string detail;
    std::vector<uint8_t> backed_up;
    REQUIRE(CloudService::read_local_file_checked(backup_path, tmp.path(), backed_up, detail) == RS_OK);
    CHECK(backed_up == v1_bytes);

    // List and download back the newly uploaded v2 file
    const auto list_res = cloud.list_files(
        cm, acct, app_id, 0, cancel, std::chrono::seconds(5), mock_rpc);
    CHECK(list_res.error == RS_OK);
    REQUIRE(list_res.files.size() == 1);
    CHECK(list_res.files[0].sha1_hex == v2_sha);

    const auto dl_dest = tmp.path() / "downloaded_v2.bin";
    const auto dl_res = cloud.download_file(
        cm, http, acct, app_id, 0, "saves/slot1.bin", v2_sha, dl_dest,
        cancel, std::chrono::seconds(5), mock_rpc, mock_http, opts);
    CHECK(dl_res.error == RS_OK);
    std::vector<uint8_t> dl_read;
    REQUIRE(CloudService::read_local_file_checked(dl_dest, tmp.path(), dl_read, detail) == RS_OK);
    CHECK(dl_read == v2_bytes);

    bool current = false;
    unsigned rpc_calls = 0;
    const auto counted_rpc = [&](std::string_view method, std::span<const uint8_t> request,
                                 protocol::JobRegistry::Callback callback, std::chrono::milliseconds timeout) {
        ++rpc_calls;
        return mock_rpc(method, request, std::move(callback), timeout);
    };
    const auto expired = cloud.list_files(cm, acct, app_id, 0, cancel, std::chrono::seconds(5),
                                          counted_rpc, [&] { return current; });
    CHECK(expired.error == RS_ERR_DISCONNECTED);
    CHECK(rpc_calls == 0);

    current = true;
    opts.session_is_current = [&] { return current; };
    const auto stale_destination = tmp.path() / "stale_download.bin";
    const auto switched_http = [&](const networking::HttpRequest& request) {
        auto result = mock_http(request);
        current = false;
        return result;
    };
    const auto stale_download = cloud.download_file(
        cm, http, acct, app_id, 0, "saves/slot1.bin", v2_sha, stale_destination,
        cancel, std::chrono::seconds(5), counted_rpc, switched_http, opts);
    CHECK(stale_download.error == RS_ERR_DISCONNECTED);
    CHECK(std::string(stale_download.result_info.detail_code) == "cloud_session_changed");
    CHECK_FALSE(std::filesystem::exists(stale_destination));

    current = true;
    bool began_batch = false;
    const auto switched_rpc = [&](std::string_view method, std::span<const uint8_t> request,
                                  protocol::JobRegistry::Callback callback, std::chrono::milliseconds timeout) {
        if (method == "Cloud.BeginAppUploadBatch#1") began_batch = true;
        if (method == "Cloud.GetAppFileChangelist#1") current = false;
        return mock_rpc(method, request, std::move(callback), timeout);
    };
    const auto stale_backup = tmp.path() / "preserved_backup.bin";
    const auto stale_upload = cloud.upload_file(cm, http, acct, app_id, 0, "saves/slot1.bin", v2_sha,
        local_v1_path, stale_backup, cancel, std::chrono::seconds(5), switched_rpc, mock_http, opts);
    CHECK(stale_upload.error == RS_ERR_DISCONNECTED);
    CHECK_FALSE(began_batch);
    CHECK(remote_sha == v2_sha);
    CHECK(std::filesystem::exists(stale_backup));
}
