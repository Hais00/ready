// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "Core/Logging.hpp"
#include "Networking/HttpClient.hpp"
#include "Networking/SteamCMClient.hpp"
#include "Protocol/JobRegistry.hpp"

#include <ReadySteam/ReadySteamTypes.h>

#include "steammessages_cloud.steamclient.pb.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace readysteam::cloud {

struct CloudFileInfoModel {
    uint32_t size_bytes{0};
    int64_t modified_unix{0};
    std::string name;
    std::string sha1_hex;
    std::string url;
    std::vector<std::string> platforms_to_sync;
};

struct CloudListResult {
    rs_error_t error{RS_OK};
    rs_result_info_t result_info{};
    uint32_t app_id{0};
    uint32_t offset{0};
    uint32_t next_offset{0};
    bool has_more{false};
    std::vector<CloudFileInfoModel> files;
};

struct CloudTransferResult {
    rs_error_t error{RS_OK};
    rs_result_info_t result_info{};
    uint32_t app_id{0};
    uint32_t bytes_transferred{0};
    bool identical_noop{false};
    std::string new_sha1_hex;
    std::string status;
};

enum class CloudSyncDecision {
    Current,
    Download,
    Upload,
    Conflict,
    Unavailable,
};

using CloudSessionCheck = std::function<bool()>;

struct CloudHttpOptions {
    bool allow_insecure_http_for_tests{false};
    bool allow_loopback_for_tests{false};
    std::filesystem::path allowed_local_root;
    CloudSessionCheck session_is_current;
};

class CloudService final {
public:
    using RpcSender = std::function<uint64_t(
        std::string_view method_name,
        std::span<const uint8_t> request_bytes,
        protocol::JobRegistry::Callback callback,
        std::chrono::milliseconds timeout)>;

    using HttpExecutor = std::function<networking::HttpResponse(const networking::HttpRequest&)>;

    static constexpr uint32_t kPageSize = 100u;
    static constexpr uint32_t kMaxOffset = 999900u;
    static constexpr size_t kMaxCloudFilenameBytes = 1024u;

    explicit CloudService(const core::Logger* logger = nullptr) noexcept : logger_(logger) {}

    // Pure validation, digest, endpoint, and path confinement helpers (testable offline)
    static bool is_valid_cloud_filename(std::string_view name) noexcept;
    static bool is_valid_sha1_hex(std::string_view hex) noexcept;
    static bool sha1_equals(std::string_view lhs, std::string_view rhs) noexcept;
    static std::string compute_sha1_hex(std::span<const uint8_t> data);

    static bool validate_endpoint_url(
        std::string_view url,
        const CloudHttpOptions& opts = {}) noexcept;

    static rs_error_t build_upload_request(
        const ::CCloud_BeginHTTPUpload_Response& target,
        std::span<const uint8_t> payload,
        std::atomic<bool>* cancel_flag,
        networking::HttpRequest& out_request,
        std::string& out_detail_code,
        const CloudHttpOptions& opts = {});

    static networking::HttpRequest build_download_request(
        std::string_view url,
        std::atomic<bool>* cancel_flag,
        const CloudHttpOptions& opts = {});

    static CloudSyncDecision decide_sync(
        const std::optional<std::string>& local_sha1,
        const std::optional<std::string>& remote_sha1,
        const std::optional<std::string>& baseline_sha1) noexcept;

    // Path confinement & atomic filesystem operations
    enum class PathMode {
        MustExistRegular,
        MustNotExist,
        AllowOverwrite,
    };

    static rs_error_t validate_confined_path(
        const std::filesystem::path& path,
        const std::filesystem::path& allowed_root,
        PathMode mode,
        std::string& out_detail_code);

    static rs_error_t read_local_file_checked(
        const std::filesystem::path& source_path,
        const std::filesystem::path& allowed_root,
        std::vector<uint8_t>& out_bytes,
        std::string& out_detail_code);

    static rs_error_t write_atomic_staged(
        const std::filesystem::path& destination_path,
        const std::filesystem::path& allowed_root,
        std::span<const uint8_t> bytes,
        bool overwrite_existing,
        std::string& out_detail_code,
        const std::function<bool()>& pre_commit_verify = {});

    // Bounded HTTP download/upload using HttpClient (follow_redirects=false, no_proxy=true, no_cookies=true)
    static rs_error_t download_verified_bytes(
        const HttpExecutor& http_exec,
        std::string_view url,
        uint32_t expected_size,
        std::string_view expected_sha1_hex,
        std::atomic<bool>& cancel_flag,
        std::vector<uint8_t>& out_bytes,
        std::string& out_detail_code,
        const CloudHttpOptions& opts = {});

    static rs_error_t upload_http_bytes(
        const HttpExecutor& http_exec,
        const ::CCloud_BeginHTTPUpload_Response& target,
        std::span<const uint8_t> payload,
        std::atomic<bool>& cancel_flag,
        std::string& out_detail_code,
        const CloudHttpOptions& opts = {});

    // ICloudService operations
    CloudListResult list_files(
        networking::SteamCMClient& cm_client,
        uint64_t expected_account_steam_id,
        uint32_t app_id,
        uint32_t offset,
        std::atomic<bool>& cancel_flag,
        std::chrono::milliseconds timeout = std::chrono::seconds(15),
        const RpcSender& custom_rpc = {},
        const CloudSessionCheck& session_is_current = {});

    CloudTransferResult download_file(
        networking::SteamCMClient& cm_client,
        networking::HttpClient& http_client,
        uint64_t expected_account_steam_id,
        uint32_t app_id,
        uint32_t offset,
        std::string_view name,
        std::string_view expected_sha1_hex,
        const std::filesystem::path& destination_path,
        std::atomic<bool>& cancel_flag,
        std::chrono::milliseconds timeout = std::chrono::seconds(30),
        const RpcSender& custom_rpc = {},
        const HttpExecutor& custom_http = {},
        const CloudHttpOptions& opts = {});

    CloudTransferResult upload_file(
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
        std::chrono::milliseconds timeout = std::chrono::seconds(30),
        const RpcSender& custom_rpc = {},
        const HttpExecutor& custom_http = {},
        const CloudHttpOptions& opts = {});

private:
    const core::Logger* logger_{nullptr};
    std::mutex upload_gate_;
};

} // namespace readysteam::cloud
