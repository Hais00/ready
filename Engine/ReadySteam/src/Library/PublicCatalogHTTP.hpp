// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "Core/Logging.hpp"
#include "Networking/HttpClient.hpp"

#include <ReadySteam/ReadySteamTypes.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace readysteam::library {

struct CatalogDetailsModel {
    uint32_t app_id{0};
    rs_library_kind_t library_kind{RS_LIBRARY_KIND_UNKNOWN};
    uint32_t platforms_mask{0};
    uint32_t achievements_count{0};
    uint64_t windows_min_storage_bytes{0};
    uint64_t macos_min_storage_bytes{0};

    bool is_free{false};
    bool metadata_complete{false};
    bool content_info_unavailable{true};
    bool description_unavailable{true};
    bool client_cache_bypassed{false};

    std::string title;
    std::string short_description;
    std::string description;
    std::string supported_languages;
    std::string release_date;
    std::string store_url;
    std::string icon_url;
    std::string capsule_url;
    std::string hero_url;
    std::string banner_url;
    std::string content_type;
    std::string controller_support;
    std::string classification_source;
    std::string description_source;

    std::vector<std::string> developers;
    std::vector<std::string> publishers;
    std::vector<std::string> genres;
    std::vector<std::string> categories;
};

struct CatalogDetailsResult {
    rs_error_t error{RS_OK};
    uint32_t retry_after_sec{0};
    std::string detail_code;
    std::optional<CatalogDetailsModel> details;
};

class PublicCatalogHTTP final {
public:
    static constexpr size_t kMaxResponseBytes = 4u * 1024u * 1024u;
    static constexpr size_t kMaxCachedEntries = 256u;
    static constexpr size_t kMaxConcurrentRequests = 2u;
    static constexpr std::chrono::hours kCacheTtl{6};
    static constexpr std::chrono::milliseconds kRequestTimeout{std::chrono::seconds(12)};

    explicit PublicCatalogHTTP(
        const networking::HttpClient* http_client = nullptr,
        const core::Logger* logger = nullptr);

    PublicCatalogHTTP(const PublicCatalogHTTP&) = delete;
    PublicCatalogHTTP& operator=(const PublicCatalogHTTP&) = delete;

    CatalogDetailsResult fetch_details(
        uint32_t app_id,
        std::string_view language = "english",
        bool bypass_cache = false,
        std::atomic<bool>* cancel_flag = nullptr);

    void clear_cache();

    // Pure offline helpers (matching SteamCatalogMetadata.cs & SteamInstallSizes.cs)
    static CatalogDetailsResult parse_appdetails_json(
        uint32_t app_id,
        std::string_view json_body,
        bool bypass_cache = false);

    static std::optional<std::string> normalize_language(std::string_view language);
    static std::string clean_text(std::string_view value, size_t maximum = 4096);
    static std::string clean_language_support(std::string_view value);
    static std::string sanitize_content_type(std::string_view value);
    static rs_library_kind_t classify_library_kind(std::string_view content_type) noexcept;
    static std::string validate_image_url(std::string_view value);
    static std::optional<uint64_t> parse_minimum_storage_bytes(std::string_view minimum_html);

private:
    struct CacheEntry {
        std::chrono::steady_clock::time_point fetched_at{};
        CatalogDetailsModel value;
    };

    std::optional<CatalogDetailsModel> get_cached(const std::string& key) const;
    void put_cached(const std::string& key, const CatalogDetailsModel& value);

    networking::HttpClient owned_http_;
    const networking::HttpClient* http_{nullptr};
    const core::Logger* logger_{nullptr};

    mutable std::mutex cache_mutex_;
    std::unordered_map<std::string, CacheEntry> cache_;

    std::mutex sem_mutex_;
    std::condition_variable sem_cv_;
    size_t in_flight_{0};
};

} // namespace readysteam::library
