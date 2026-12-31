// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "Core/Logging.hpp"
#include "Library/PICSBasic.hpp"

#include <ReadySteam/ReadySteamTypes.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <list>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

namespace readysteam::library {

class PICSCache final {
public:
    static constexpr uint32_t kDefaultSchemaVersion = 1;
    static constexpr size_t kMaxEntriesLimit = RS_MAX_LIBRARY_ITEMS; // 20000
    static constexpr size_t kMaxRecordBytes = 16u * 1024u * 1024u;

    explicit PICSCache(
        std::filesystem::path cache_dir = {},
        size_t max_entries = kMaxEntriesLimit,
        const core::Logger* logger = nullptr,
        uint32_t schema_version = kDefaultSchemaVersion);

    PICSCache(const PICSCache&) = delete;
    PICSCache& operator=(const PICSCache&) = delete;

    std::filesystem::path cache_root() const;
    size_t max_entries() const noexcept { return max_entries_; }
    uint32_t schema_version() const noexcept { return schema_version_; }

    size_t memory_entry_count() const;

    std::optional<PICSAppRecord> get_app(uint32_t app_id, uint32_t expected_change_number = 0);
    bool put_app(const PICSAppRecord& record);
    bool invalidate_app(uint32_t app_id);

    std::optional<PICSPackageRecord> get_package(uint32_t package_id, uint32_t expected_change_number = 0);
    bool put_package(const PICSPackageRecord& record);
    bool invalidate_package(uint32_t package_id);

    size_t invalidate_stale_apps(const std::unordered_map<uint32_t, uint32_t>& latest_change_numbers);
    size_t invalidate_stale_packages(const std::unordered_map<uint32_t, uint32_t>& latest_change_numbers);

    void clear();

private:
    enum class RecordKind : uint8_t {
        App = 1,
        Package = 2,
    };

    struct LruKey {
        RecordKind kind{RecordKind::App};
        uint32_t id{0};
    };

    struct AppSlot {
        PICSAppRecord record;
        std::list<LruKey>::iterator lru_it;
    };

    struct PackageSlot {
        PICSPackageRecord record;
        std::list<LruKey>::iterator lru_it;
    };

    std::filesystem::path app_file_path(uint32_t app_id) const;
    std::filesystem::path package_file_path(uint32_t package_id) const;

    bool ensure_directory_locked();
    void touch_lru_locked(std::list<LruKey>::iterator it);
    void insert_app_memory_locked(PICSAppRecord record);
    void insert_package_memory_locked(PICSPackageRecord record);
    void evict_if_needed_locked();

    bool write_record_atomic_locked(
        const std::filesystem::path& target_path,
        RecordKind kind,
        uint32_t id,
        uint32_t change_number,
        bool missing_token,
        const protocol::KeyValue& kv);

    bool read_record_from_disk_locked(
        const std::filesystem::path& path,
        RecordKind expected_kind,
        uint32_t expected_id,
        uint32_t& out_change_number,
        bool& out_missing_token,
        protocol::KeyValue& out_kv) const;

    void remove_file_quietly(const std::filesystem::path& path) const noexcept;

    std::filesystem::path root_dir_;
    size_t max_entries_{kMaxEntriesLimit};
    const core::Logger* logger_{nullptr};
    uint32_t schema_version_{kDefaultSchemaVersion};

    mutable std::mutex mutex_;
    bool dir_ready_{false};
    std::list<LruKey> lru_;
    std::unordered_map<uint32_t, AppSlot> apps_;
    std::unordered_map<uint32_t, PackageSlot> packages_;
};

} // namespace readysteam::library
