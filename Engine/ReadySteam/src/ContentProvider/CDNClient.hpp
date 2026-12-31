// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "ContentProvider/DepotManifest.hpp"
#include "Core/Logging.hpp"
#include "Networking/HttpClient.hpp"
#include "Networking/SteamCMClient.hpp"

#include <ReadySteam/ReadySteamTypes.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace readysteam::content_provider {

struct CDNServerInfo {
    std::string type;
    int32_t source_id{0};
    int32_t cell_id{0};
    int32_t load{0};
    float weighted_load{0.0f};
    bool steam_china_only{false};
    std::string host;
    std::string vhost;
    bool use_as_proxy{false};
    std::string proxy_request_path_template;
    std::string https_support;
    std::vector<uint32_t> allowed_app_ids;
    uint32_t priority_class{0};
    std::vector<std::string> bypass_proxies_of_type;
    uint16_t port_override{0};

    std::string effective_host() const;
    bool supports_https() const noexcept;
    bool allows_app(uint32_t app_id) const noexcept;
};

struct CDNAuthToken {
    std::string token;
    uint32_t expiration_time{0};
};

class CDNClient final {
public:
    static constexpr size_t kDefaultMaxManifestBytes = DepotManifest::kMaxManifestBytes;
    static constexpr size_t kDefaultMaxChunkBytes = 32u * 1024u * 1024u;

    explicit CDNClient(const core::Logger* logger = nullptr) noexcept;

    // CM Unified Service calls (ContentServerDirectory.*)
    rs_error_t get_servers_for_steam_pipe(
        networking::SteamCMClient& cm_client,
        uint32_t cell_id,
        uint32_t max_servers,
        std::vector<CDNServerInfo>& out_servers,
        std::atomic<bool>& cancel_flag,
        std::chrono::milliseconds timeout = std::chrono::seconds(15)) const;

    rs_error_t get_cdn_auth_token(
        networking::SteamCMClient& cm_client,
        uint32_t app_id,
        uint32_t depot_id,
        std::string_view host_name,
        CDNAuthToken& out_token,
        std::atomic<bool>& cancel_flag,
        std::chrono::milliseconds timeout = std::chrono::seconds(15)) const;

    rs_error_t get_manifest_request_code(
        networking::SteamCMClient& cm_client,
        uint32_t app_id,
        uint32_t depot_id,
        uint64_t manifest_id,
        std::string_view app_branch,
        std::string_view branch_password_hash,
        uint64_t& out_request_code,
        std::atomic<bool>& cancel_flag,
        std::chrono::milliseconds timeout = std::chrono::seconds(15)) const;

    rs_error_t get_depot_decryption_key(
        networking::SteamCMClient& cm_client,
        uint32_t app_id,
        uint32_t depot_id,
        std::array<uint8_t, 32>& out_key,
        std::atomic<bool>& cancel_flag,
        std::chrono::milliseconds timeout = std::chrono::seconds(15)) const;

    // URL builders (pure, validated, safe against authority/path injection)
    static bool is_valid_host(std::string_view host) noexcept;
    static bool is_valid_sha1_hex(std::string_view sha_hex) noexcept;

    static std::string build_chunk_url(
        const CDNServerInfo& server,
        uint32_t depot_id,
        std::string_view sha_hex,
        std::string_view cdn_auth_token = {},
        const CDNServerInfo* proxy_server = nullptr,
        bool allow_insecure_http_for_tests = false);

    static std::string build_manifest_url(
        const CDNServerInfo& server,
        uint32_t depot_id,
        uint64_t manifest_id,
        uint64_t manifest_request_code = 0,
        std::string_view cdn_auth_token = {},
        const CDNServerInfo* proxy_server = nullptr,
        bool include_manifest_version = true,
        bool allow_insecure_http_for_tests = false);

    // Bounded HTTP fetch operations
    rs_error_t fetch_manifest_bytes(
        const CDNServerInfo& server,
        uint32_t depot_id,
        uint64_t manifest_id,
        uint64_t manifest_request_code,
        std::string_view cdn_auth_token,
        std::vector<uint8_t>& out_bytes,
        std::atomic<bool>& cancel_flag,
        std::chrono::milliseconds timeout = std::chrono::seconds(30),
        const CDNServerInfo* proxy_server = nullptr,
        bool allow_insecure_http_for_tests = false,
        size_t max_bytes = kDefaultMaxManifestBytes) const;

    rs_error_t fetch_manifest(
        const CDNServerInfo& server,
        uint32_t depot_id,
        uint64_t manifest_id,
        uint64_t manifest_request_code,
        std::string_view cdn_auth_token,
        const std::array<uint8_t, 32>* depot_key,
        DepotManifest& out_manifest,
        std::atomic<bool>& cancel_flag,
        std::chrono::milliseconds timeout = std::chrono::seconds(30),
        const CDNServerInfo* proxy_server = nullptr,
        bool allow_insecure_http_for_tests = false) const;

    rs_error_t fetch_chunk(
        const CDNServerInfo& server,
        uint32_t depot_id,
        std::string_view sha_hex,
        uint32_t expected_compressed_size,
        std::string_view cdn_auth_token,
        std::vector<uint8_t>& out_bytes,
        std::atomic<bool>& cancel_flag,
        std::chrono::milliseconds timeout = std::chrono::seconds(30),
        const CDNServerInfo* proxy_server = nullptr,
        bool allow_insecure_http_for_tests = false,
        size_t max_bytes = kDefaultMaxChunkBytes) const;

private:
    const core::Logger* logger_{nullptr};
    networking::HttpClient http_client_;
};

} // namespace readysteam::content_provider
