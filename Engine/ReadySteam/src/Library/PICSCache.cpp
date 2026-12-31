// SPDX-License-Identifier: GPL-3.0-only
#include "Library/PICSCache.hpp"
#include "Core/Crypto.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <fstream>
#include <system_error>

#if !defined(_WIN32)
#  include <cerrno>
#  include <fcntl.h>
#  include <sys/stat.h>
#  include <unistd.h>
#endif

namespace readysteam::library {

namespace {

constexpr std::array<uint8_t, 8> kMagic = {'R', 'S', 'P', 'I', 'C', 'S', '0', '1'};
constexpr size_t kHeaderBytes = 8 + 4 + 1 + 4 + 4 + 1 + 1 + 4 + 32; // 59 bytes

std::atomic<uint64_t> g_tmp_seq{0};

void append_u32_le(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>(v & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
}

uint32_t read_u32_le(const uint8_t* p) noexcept {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

bool write_all_atomic_file(const std::filesystem::path& tmp_path, const std::vector<uint8_t>& bytes) {
#if !defined(_WIN32)
    const int fd = ::open(tmp_path.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0) {
        return false;
    }
    size_t written = 0;
    bool ok = true;
    while (written < bytes.size()) {
        const ssize_t n = ::write(fd, bytes.data() + written, bytes.size() - written);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            ok = false;
            break;
        }
        written += static_cast<size_t>(n);
    }
    if (ok && ::fsync(fd) != 0) {
        ok = false;
    }
    if (::close(fd) != 0) {
        ok = false;
    }
    if (!ok) {
        std::error_code ec;
        std::filesystem::remove(tmp_path, ec);
    }
    return ok;
#else
    std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) {
        return false;
    }
    if (!bytes.empty()) {
        ofs.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    }
    ofs.flush();
    const bool ok = ofs.good();
    ofs.close();
    if (!ok) {
        std::error_code ec;
        std::filesystem::remove(tmp_path, ec);
    }
    return ok;
#endif
}

} // namespace

PICSCache::PICSCache(
    std::filesystem::path cache_dir,
    size_t max_entries,
    const core::Logger* logger,
    uint32_t schema_version)
    : max_entries_(std::clamp<size_t>(max_entries == 0 ? kMaxEntriesLimit : max_entries, 1, kMaxEntriesLimit)),
      logger_(logger),
      schema_version_(schema_version) {
    if (!cache_dir.empty()) {
        root_dir_ = std::move(cache_dir) / "SteamPICS";
    }
}

std::filesystem::path PICSCache::cache_root() const {
    return root_dir_;
}

size_t PICSCache::memory_entry_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return apps_.size() + packages_.size();
}

std::filesystem::path PICSCache::app_file_path(uint32_t app_id) const {
    return root_dir_ / ("app_" + std::to_string(app_id) + ".pics");
}

std::filesystem::path PICSCache::package_file_path(uint32_t package_id) const {
    return root_dir_ / ("pkg_" + std::to_string(package_id) + ".pics");
}

bool PICSCache::ensure_directory_locked() {
    if (root_dir_.empty()) {
        return false;
    }
    if (dir_ready_) {
        return true;
    }
    std::error_code ec;
    std::filesystem::create_directories(root_dir_, ec);
    if (ec) {
        if (logger_) {
            logger_->warn("PICSCache", "Failed to create SteamPICS cache directory");
        }
        return false;
    }
#if !defined(_WIN32)
    std::filesystem::permissions(
        root_dir_,
        std::filesystem::perms::owner_all,
        std::filesystem::perm_options::replace,
        ec);
#endif
    dir_ready_ = true;
    return true;
}

void PICSCache::touch_lru_locked(std::list<LruKey>::iterator it) {
    lru_.splice(lru_.begin(), lru_, it);
}

void PICSCache::evict_if_needed_locked() {
    while (apps_.size() + packages_.size() > max_entries_ && !lru_.empty()) {
        const LruKey victim = lru_.back();
        lru_.pop_back();
        if (victim.kind == RecordKind::App) {
            apps_.erase(victim.id);
        } else {
            packages_.erase(victim.id);
        }
    }
}

void PICSCache::insert_app_memory_locked(PICSAppRecord record) {
    auto it = apps_.find(record.app_id);
    if (it != apps_.end()) {
        it->second.record = std::move(record);
        touch_lru_locked(it->second.lru_it);
        return;
    }
    lru_.push_front(LruKey{RecordKind::App, record.app_id});
    apps_.emplace(record.app_id, AppSlot{std::move(record), lru_.begin()});
    evict_if_needed_locked();
}

void PICSCache::insert_package_memory_locked(PICSPackageRecord record) {
    auto it = packages_.find(record.package_id);
    if (it != packages_.end()) {
        it->second.record = std::move(record);
        touch_lru_locked(it->second.lru_it);
        return;
    }
    lru_.push_front(LruKey{RecordKind::Package, record.package_id});
    packages_.emplace(record.package_id, PackageSlot{std::move(record), lru_.begin()});
    evict_if_needed_locked();
}

void PICSCache::remove_file_quietly(const std::filesystem::path& path) const noexcept {
    if (path.empty()) {
        return;
    }
    std::error_code ec;
    std::filesystem::remove(path, ec);
}

bool PICSCache::write_record_atomic_locked(
    const std::filesystem::path& target_path,
    RecordKind kind,
    uint32_t id,
    uint32_t change_number,
    bool missing_token,
    const protocol::KeyValue& kv) {
    if (!ensure_directory_locked()) {
        return false;
    }

    const bool has_kv = kv.is_valid();
    std::vector<uint8_t> payload;
    if (has_kv) {
        if (!kv.serialize_binary(payload)) {
            return false;
        }
    }
    if (payload.size() > kMaxRecordBytes) {
        return false;
    }

    std::vector<uint8_t> buf;
    buf.reserve(kHeaderBytes + payload.size());
    buf.insert(buf.end(), kMagic.begin(), kMagic.end());
    append_u32_le(buf, schema_version_);
    buf.push_back(static_cast<uint8_t>(kind));
    append_u32_le(buf, id);
    append_u32_le(buf, change_number);
    buf.push_back(missing_token ? 1u : 0u);
    buf.push_back(has_kv ? 1u : 0u);
    append_u32_le(buf, static_cast<uint32_t>(payload.size()));

    // Digest covers header fields (27 bytes) + payload.
    std::vector<uint8_t> digest_input;
    digest_input.reserve(buf.size() + payload.size());
    digest_input.insert(digest_input.end(), buf.begin(), buf.end());
    digest_input.insert(digest_input.end(), payload.begin(), payload.end());

    std::array<uint8_t, 32> digest{};
    if (!core::sha256(digest_input, digest)) {
        return false;
    }

    buf.insert(buf.end(), digest.begin(), digest.end());
    buf.insert(buf.end(), payload.begin(), payload.end());

    const uint64_t seq = g_tmp_seq.fetch_add(1, std::memory_order_relaxed);
#if !defined(_WIN32)
    const uint64_t pid = static_cast<uint64_t>(::getpid());
#else
    const uint64_t pid = 0;
#endif
    const std::filesystem::path tmp_path = root_dir_ /
        (".tmp_" + std::to_string(id) + "_" + std::to_string(pid) + "_" + std::to_string(seq) + ".pics");

    if (!write_all_atomic_file(tmp_path, buf)) {
        return false;
    }

    std::error_code ec;
    std::filesystem::rename(tmp_path, target_path, ec);
    if (ec) {
        remove_file_quietly(tmp_path);
        return false;
    }
    return true;
}

bool PICSCache::read_record_from_disk_locked(
    const std::filesystem::path& path,
    RecordKind expected_kind,
    uint32_t expected_id,
    uint32_t& out_change_number,
    bool& out_missing_token,
    protocol::KeyValue& out_kv) const {
    if (path.empty()) {
        return false;
    }

    std::error_code ec;
    if (!std::filesystem::exists(path, ec) || ec) {
        return false;
    }
    const auto fsize = std::filesystem::file_size(path, ec);
    if (ec || fsize < kHeaderBytes || fsize > kHeaderBytes + kMaxRecordBytes) {
        return false;
    }

    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) {
        return false;
    }
    std::vector<uint8_t> buf(static_cast<size_t>(fsize));
    ifs.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
    if (!ifs || static_cast<size_t>(ifs.gcount()) != buf.size()) {
        return false;
    }

    if (std::memcmp(buf.data(), kMagic.data(), kMagic.size()) != 0) {
        return false;
    }
    const uint32_t schema = read_u32_le(buf.data() + 8);
    if (schema != schema_version_) {
        return false;
    }
    const uint8_t kind = buf[12];
    if (kind != static_cast<uint8_t>(expected_kind)) {
        return false;
    }
    const uint32_t id = read_u32_le(buf.data() + 13);
    if (id != expected_id) {
        return false;
    }
    const uint32_t change_num = read_u32_le(buf.data() + 17);
    const bool missing_token = (buf[21] != 0u);
    const bool has_kv = (buf[22] != 0u);
    const uint32_t payload_len = read_u32_le(buf.data() + 23);

    if (static_cast<size_t>(payload_len) > kMaxRecordBytes ||
        buf.size() != kHeaderBytes + static_cast<size_t>(payload_len)) {
        return false;
    }

    std::vector<uint8_t> digest_input;
    digest_input.reserve(27 + payload_len);
    digest_input.insert(digest_input.end(), buf.begin(), buf.begin() + 27);
    digest_input.insert(digest_input.end(), buf.begin() + kHeaderBytes, buf.end());

    std::array<uint8_t, 32> computed{};
    if (!core::sha256(digest_input, computed)) {
        return false;
    }
    if (!core::constant_time_equal(
            std::span<const uint8_t>(buf.data() + 27, 32),
            computed)) {
        return false;
    }

    protocol::KeyValue kv;
    if (has_kv) {
        const auto payload_span = std::span<const uint8_t>(buf.data() + kHeaderBytes, payload_len);
        if (!protocol::KeyValue::parse_binary(payload_span, kv)) {
            return false;
        }
    }

    out_change_number = change_num;
    out_missing_token = missing_token;
    out_kv = std::move(kv);
    return true;
}

std::optional<PICSAppRecord> PICSCache::get_app(uint32_t app_id, uint32_t expected_change_number) {
    if (app_id == 0) {
        return std::nullopt;
    }
    std::lock_guard<std::mutex> lock(mutex_);

    auto it = apps_.find(app_id);
    if (it != apps_.end()) {
        if (expected_change_number != 0 && it->second.record.change_number != expected_change_number) {
            lru_.erase(it->second.lru_it);
            apps_.erase(it);
            remove_file_quietly(app_file_path(app_id));
            return std::nullopt;
        }
        touch_lru_locked(it->second.lru_it);
        return it->second.record;
    }

    if (root_dir_.empty()) {
        return std::nullopt;
    }

    const auto path = app_file_path(app_id);
    uint32_t change_num = 0;
    bool missing_token = false;
    protocol::KeyValue kv;
    if (!read_record_from_disk_locked(
            path, RecordKind::App, app_id, change_num, missing_token, kv) || kv.children.empty()) {
        // Corrupt or unreadable cache entry: gracefully remove and return miss.
        remove_file_quietly(path);
        return std::nullopt;
    }
    if (expected_change_number != 0 && change_num != expected_change_number) {
        remove_file_quietly(path);
        return std::nullopt;
    }

    PICSAppRecord rec;
    rec.app_id = app_id;
    rec.change_number = change_num;
    rec.missing_token = missing_token;
    rec.kv = std::move(kv);
    insert_app_memory_locked(rec);
    return rec;
}

bool PICSCache::put_app(const PICSAppRecord& record) {
    // is_valid() distinguishes the sentinel returned by a failed lookup.
    // A default-constructed root (empty or unparseable PICS response) also
    // passes that test. Never let it displace a usable app or block a refetch.
    if (record.app_id == 0 || record.kv.children.empty()) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    insert_app_memory_locked(record);
    if (root_dir_.empty()) {
        return true;
    }
    return write_record_atomic_locked(
        app_file_path(record.app_id),
        RecordKind::App,
        record.app_id,
        record.change_number,
        record.missing_token,
        record.kv);
}

bool PICSCache::invalidate_app(uint32_t app_id) {
    if (app_id == 0) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    bool removed = false;
    auto it = apps_.find(app_id);
    if (it != apps_.end()) {
        lru_.erase(it->second.lru_it);
        apps_.erase(it);
        removed = true;
    }
    if (!root_dir_.empty()) {
        std::error_code ec;
        if (std::filesystem::remove(app_file_path(app_id), ec) && !ec) {
            removed = true;
        }
    }
    return removed;
}

std::optional<PICSPackageRecord> PICSCache::get_package(uint32_t package_id, uint32_t expected_change_number) {
    if (package_id == 0) {
        return std::nullopt;
    }
    std::lock_guard<std::mutex> lock(mutex_);

    auto it = packages_.find(package_id);
    if (it != packages_.end()) {
        if (expected_change_number != 0 && it->second.record.change_number != expected_change_number) {
            lru_.erase(it->second.lru_it);
            packages_.erase(it);
            remove_file_quietly(package_file_path(package_id));
            return std::nullopt;
        }
        touch_lru_locked(it->second.lru_it);
        return it->second.record;
    }

    if (root_dir_.empty()) {
        return std::nullopt;
    }

    const auto path = package_file_path(package_id);
    uint32_t change_num = 0;
    bool missing_token = false;
    protocol::KeyValue kv;
    if (!read_record_from_disk_locked(
            path, RecordKind::Package, package_id, change_num, missing_token, kv)) {
        remove_file_quietly(path);
        return std::nullopt;
    }
    if (expected_change_number != 0 && change_num != expected_change_number) {
        remove_file_quietly(path);
        return std::nullopt;
    }

    PICSPackageRecord rec;
    rec.package_id = package_id;
    rec.change_number = change_num;
    rec.missing_token = missing_token;
    rec.kv = std::move(kv);
    insert_package_memory_locked(rec);
    return rec;
}

bool PICSCache::put_package(const PICSPackageRecord& record) {
    if (record.package_id == 0) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    insert_package_memory_locked(record);
    if (root_dir_.empty()) {
        return true;
    }
    return write_record_atomic_locked(
        package_file_path(record.package_id),
        RecordKind::Package,
        record.package_id,
        record.change_number,
        record.missing_token,
        record.kv);
}

bool PICSCache::invalidate_package(uint32_t package_id) {
    if (package_id == 0) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    bool removed = false;
    auto it = packages_.find(package_id);
    if (it != packages_.end()) {
        lru_.erase(it->second.lru_it);
        packages_.erase(it);
        removed = true;
    }
    if (!root_dir_.empty()) {
        std::error_code ec;
        if (std::filesystem::remove(package_file_path(package_id), ec) && !ec) {
            removed = true;
        }
    }
    return removed;
}

size_t PICSCache::invalidate_stale_apps(const std::unordered_map<uint32_t, uint32_t>& latest_change_numbers) {
    std::lock_guard<std::mutex> lock(mutex_);
    size_t count = 0;
    for (const auto& [app_id, latest] : latest_change_numbers) {
        if (app_id == 0 || latest == 0) {
            continue;
        }
        bool stale = false;
        auto it = apps_.find(app_id);
        if (it != apps_.end()) {
            if (it->second.record.change_number != latest) {
                lru_.erase(it->second.lru_it);
                apps_.erase(it);
                stale = true;
            }
        } else if (!root_dir_.empty()) {
            uint32_t cn = 0;
            bool mt = false;
            protocol::KeyValue kv;
            if (!read_record_from_disk_locked(app_file_path(app_id), RecordKind::App, app_id, cn, mt, kv) ||
                cn != latest) {
                stale = true;
            }
        }
        if (stale) {
            remove_file_quietly(app_file_path(app_id));
            ++count;
        }
    }
    return count;
}

size_t PICSCache::invalidate_stale_packages(const std::unordered_map<uint32_t, uint32_t>& latest_change_numbers) {
    std::lock_guard<std::mutex> lock(mutex_);
    size_t count = 0;
    for (const auto& [pkg_id, latest] : latest_change_numbers) {
        if (pkg_id == 0 || latest == 0) {
            continue;
        }
        bool stale = false;
        auto it = packages_.find(pkg_id);
        if (it != packages_.end()) {
            if (it->second.record.change_number != latest) {
                lru_.erase(it->second.lru_it);
                packages_.erase(it);
                stale = true;
            }
        } else if (!root_dir_.empty()) {
            uint32_t cn = 0;
            bool mt = false;
            protocol::KeyValue kv;
            if (!read_record_from_disk_locked(package_file_path(pkg_id), RecordKind::Package, pkg_id, cn, mt, kv) ||
                cn != latest) {
                stale = true;
            }
        }
        if (stale) {
            remove_file_quietly(package_file_path(pkg_id));
            ++count;
        }
    }
    return count;
}

void PICSCache::clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    apps_.clear();
    packages_.clear();
    lru_.clear();
    if (!root_dir_.empty()) {
        std::error_code ec;
        if (std::filesystem::exists(root_dir_, ec)) {
            for (const auto& entry : std::filesystem::directory_iterator(root_dir_, ec)) {
                if (ec) {
                    break;
                }
                if (entry.is_regular_file(ec)) {
                    std::filesystem::remove(entry.path(), ec);
                }
            }
        }
    }
}

} // namespace readysteam::library
