// SPDX-License-Identifier: GPL-3.0-only
#include "ContentProvider/ContentInstall.hpp"

#include "ContentProvider/AntiCheatScanner.hpp"
#include "ContentProvider/CDNClient.hpp"
#include "ContentProvider/LaunchResolver.hpp"
#include "Core/Crypto.hpp"
#include "Core/StringUtils.hpp"

#include <nlohmann/json.hpp>
#include <openssl/crypto.h>
#include <openssl/evp.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <exception>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <set>
#include <span>
#include <utility>
#include <vector>

#if defined(__APPLE__)
#include "../../../../SessionHost/InstallationLease.h"
#include <copyfile.h>
#include <sys/attr.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <fcntl.h>
#include <unistd.h>
#endif

namespace readysteam::content {
namespace {

#if defined(__APPLE__)
namespace fs = std::filesystem;
using JSON = nlohmann::json;
using Stat = struct stat;
using namespace content_provider;

struct Failure { rs_error_t code; const char* detail; };
[[noreturn]] void reject(rs_error_t code, const char* detail) { throw Failure{code, detail}; }

constexpr size_t max_entries = 400000;
constexpr size_t max_index = 64 * 1024 * 1024;
constexpr size_t max_receipt = 8 * 1024 * 1024;
constexpr size_t max_result = 1024 * 1024;
constexpr const char* partial_directory = ".ready-steam-partial";

class FD {
public:
    explicit FD(int value = -1) noexcept : value_(value) {}
    FD(const FD&) = delete;
    FD& operator=(const FD&) = delete;
    FD(FD&& other) noexcept : value_(std::exchange(other.value_, -1)) {}
    FD& operator=(FD&& other) noexcept {
        if (value_ >= 0) close(value_);
        value_ = std::exchange(other.value_, -1);
        return *this;
    }
    ~FD() { if (value_ >= 0) close(value_); }
    int get() const noexcept { return value_; }
    explicit operator bool() const noexcept { return value_ >= 0; }
private:
    int value_;
};

class Lease {
public:
    Lease(const fs::path& target, const fs::path& data, bool write) {
        const auto lease = write ? ready_installation_write_lease : ready_installation_read_lease;
        const int error = lease(target.c_str(), (data / "InstallLocks").c_str(), &fds_, &count_);
        if (error) reject(error == 73 ? RS_ERR_BUSY : RS_ERR_IO,
                          error == 73 ? "installation_busy" : "unsafe_installation");
    }
    Lease(const Lease&) = delete;
    Lease& operator=(const Lease&) = delete;
    ~Lease() {
        for (size_t i = 0; i < count_; ++i) close(fds_[i]);
        free(fds_);
    }
private:
    int* fds_ = nullptr;
    size_t count_ = 0;
};

const JSON& field(const JSON& value, std::string_view name) {
    static const JSON missing;
    if (!value.is_object()) return missing;
    const auto item = value.find(std::string(name));
    return item != value.end() ? *item : missing;
}

std::string text(const JSON& value, std::string_view name) {
    const auto& item = field(value, name);
    return item.is_string() ? item.get<std::string>() : std::string{};
}

std::span<const uint8_t> bytes(std::string_view value) {
    return {reinterpret_cast<const uint8_t*>(value.data()), value.size()};
}

std::string sha256(std::string_view value) {
    std::array<uint8_t, 32> digest{};
    if (!core::sha256(bytes(value), digest)) reject(RS_ERR_INTERNAL, "steam_content_digest_failed");
    return core::hex_encode(digest);
}

bool valid_digest(std::string_view digest, size_t width) {
    return digest.size() == width && digest.find_first_not_of("0123456789abcdef") == digest.npos;
}

uint64_t add(uint64_t a, uint64_t b) {
    if (b > std::numeric_limits<uint64_t>::max() - a) reject(RS_ERR_PROTOCOL, "steam_content_size_overflow");
    return a + b;
}

Stat file_stat(const FD& fd) {
    Stat information{};
    if (!fd || fstat(fd.get(), &information)) reject(RS_ERR_IO, "unsafe_installation");
    return information;
}

bool same_inode(const Stat& a, const Stat& b) { return a.st_dev == b.st_dev && a.st_ino == b.st_ino; }

bool unchanged(const Stat& a, const Stat& b) {
    return same_inode(a, b) && a.st_mode == b.st_mode && a.st_uid == b.st_uid && a.st_nlink == b.st_nlink &&
        a.st_size == b.st_size && a.st_mtimespec.tv_sec == b.st_mtimespec.tv_sec &&
        a.st_mtimespec.tv_nsec == b.st_mtimespec.tv_nsec &&
        a.st_ctimespec.tv_sec == b.st_ctimespec.tv_sec && a.st_ctimespec.tv_nsec == b.st_ctimespec.tv_nsec;
}

FD directory(const fs::path& path) {
    std::error_code error;
    if (!path.is_absolute() || path == "/" || fs::canonical(path, error) != path || error)
        reject(RS_ERR_IO, "unsafe_installation");
    FD file(open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (!file) reject(RS_ERR_IO, "unsafe_installation");
    return file;
}

uint64_t device(const Stat& info) { return static_cast<unsigned int>(info.st_dev); }

JSON identity(const Stat& info) { return JSON::array({device(info), static_cast<uint64_t>(info.st_ino)}); }

std::string volume_uuid(const FD& directory) {
    struct attrlist attributes{};
    attributes.bitmapcount = ATTR_BIT_MAP_COUNT;
    attributes.volattr = ATTR_VOL_INFO | ATTR_VOL_UUID;
    std::array<uint8_t, sizeof(uint32_t) + 16> buffer{};
    if (fgetattrlist(directory.get(), &attributes, buffer.data(), buffer.size(), 0)) return {};
    uint32_t length = 0;
    std::memcpy(&length, buffer.data(), sizeof(length));
    if (length != buffer.size()) return {};
    return core::format_uuid(std::span<const uint8_t, 16>(buffer.data() + sizeof(length), 16));
}

bool identity_matches(const FD& fd, uint64_t expected_device, uint64_t inode, std::string_view volume) {
    const auto info = file_stat(fd);
    if (!inode || static_cast<uint64_t>(info.st_ino) != inode) return false;
    return volume.empty() ? device(info) == expected_device : core::ascii_iequals(volume_uuid(fd), volume);
}

bool receipt_identity(const FD& root, const JSON& receipt) {
    const auto& value = field(receipt, "targetIdentity");
    return value.is_array() && value.size() == 2 && value[0].is_number_unsigned() && value[1].is_number_unsigned() &&
        identity_matches(root, value[0].get<uint64_t>(), value[1].get<uint64_t>(), text(receipt, "volumeUUID"));
}

void sync(const FD& fd) {
    if (fsync(fd.get())) reject(RS_ERR_IO, "steam_content_sync_failed");
}

void write_all(const FD& fd, std::string_view remaining) {
    while (!remaining.empty()) {
        const auto count = write(fd.get(), remaining.data(), remaining.size());
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) reject(RS_ERR_IO, errno == ENOSPC ? "disk_full" : "local_io");
        remaining.remove_prefix(static_cast<size_t>(count));
    }
}

std::string read_private(const FD& root, const std::string& name, size_t max_bytes) {
    const FD file(openat(root.get(), name.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
    if (!file && errno == ENOENT) return {};
    const auto before = file_stat(file);
    if (!S_ISREG(before.st_mode) || before.st_uid != geteuid() || (before.st_mode & 0777) != 0600 ||
        before.st_nlink != 1 || before.st_size <= 0 || static_cast<uint64_t>(before.st_size) > max_bytes)
        reject(RS_ERR_IO, "unsafe_state_path");
    std::string result(static_cast<size_t>(before.st_size), '\0');
    for (size_t offset = 0; offset < result.size();) {
        const auto count = read(file.get(), result.data() + offset, result.size() - offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) reject(RS_ERR_IO, "steam_content_receipt_failed");
        offset += static_cast<size_t>(count);
    }
    if (!unchanged(before, file_stat(file))) reject(RS_ERR_IO, "steam_content_receipt_changed");
    return result;
}

JSON read_json(const FD& root, const std::string& name, size_t max_bytes = max_receipt) {
    const auto raw = read_private(root, name, max_bytes);
    return raw.empty() ? JSON{} : JSON::parse(raw);
}

void atomic_file(const FD& root, const std::string& name, std::string_view contents, size_t limit = max_receipt) {
    if (contents.empty() || contents.size() > limit) reject(RS_ERR_PROTOCOL, "steam_content_receipt_too_large");
    std::array<uint8_t, 12> nonce{};
    if (!core::random_bytes(nonce)) reject(RS_ERR_INTERNAL, "steam_content_random_failed");
    const auto temporary = ".ready-steam-write-" + core::hex_encode(nonce);
    const FD file(openat(root.get(), temporary.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
    if (!file) reject(RS_ERR_IO, "steam_content_receipt_failed");
    try {
        write_all(file, contents);
        sync(file);
        if (renameat(root.get(), temporary.c_str(), root.get(), name.c_str()))
            reject(RS_ERR_IO, "steam_content_receipt_failed");
        sync(root);
    } catch (...) {
        unlinkat(root.get(), temporary.c_str(), 0);
        throw;
    }
}

FD private_state(const ContentInstallRequest& request, bool create) {
    auto root = request.state_root;
    for (const auto& step : {std::string("Profiles"), request.profile_id, std::string("Stores"), std::string("steam"),
             std::string("NativeContent"), std::to_string(request.selection.app_id),
             DepotSelector::platform_to_string(request.selection.platform)}) {
        root /= step;
        if (create && mkdir(root.c_str(), 0700) && errno != EEXIST) reject(RS_ERR_IO, "unsafe_state_path");
        const auto fd = directory(root);
        const auto info = file_stat(fd);
        if (info.st_uid != geteuid() || (info.st_mode & 0022)) reject(RS_ERR_IO, "unsafe_state_path");
        if (step == DepotSelector::platform_to_string(request.selection.platform) &&
            (info.st_mode & 0077)) reject(RS_ERR_IO, "unsafe_state_path");
    }
    return directory(root);
}

using Components = std::vector<std::string>;

Components path_parts(std::string_view path) {
    Components result;
    if (path.size() > 4096 || !ChunkDownloader::is_safe_relative_path(path, result) ||
        std::any_of(result.begin(), result.end(), [](const auto& part) { return part.size() > 255; }))
        reject(RS_ERR_PROTOCOL, "unsafe_manifest_path");
    std::string normalized;
    for (const auto& part : result) {
        if (!normalized.empty()) normalized += '/';
        normalized += part;
    }
    if (normalized != path) reject(RS_ERR_PROTOCOL, "unsafe_manifest_path");
    return result;
}

FD parent_fd(const FD& root, const Components& parts, bool create) {
    FD fd(dup(root.get()));
    for (auto iter = parts.begin(); fd && iter + 1 != parts.end(); ++iter) {
        if (create && mkdirat(fd.get(), iter->c_str(), 0755) && errno != EEXIST)
            reject(RS_ERR_IO, "local_io");
        fd = FD(openat(fd.get(), iter->c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    }
    return fd;
}

std::string confined_link(const Components& parts, std::string target) {
    std::replace(target.begin(), target.end(), '\\', '/');
    if (target.empty() || target.size() > 4096 || target.front() == '/' ||
        target.find_first_of(":\r\n") != target.npos || target.find('\0') != target.npos)
        reject(RS_ERR_PROTOCOL, "unsafe_manifest_path");
    auto resolved = fs::path();
    for (auto i = parts.begin(); i + 1 != parts.end(); ++i) resolved /= *i;
    resolved = (resolved / fs::path(target)).lexically_normal();
    if (resolved.empty() || resolved == "." || resolved.is_absolute() || *resolved.begin() == "..")
        reject(RS_ERR_PROTOCOL, "unsafe_manifest_path");
    return target;
}

void checkpoint(const ContentInstall::Authorized& authorized, std::atomic<bool>& cancel) {
    if (cancel.load(std::memory_order_acquire)) reject(RS_ERR_CANCELLED, "cancelled");
    if (!authorized()) reject(RS_ERR_DISCONNECTED, "steam_content_session_changed");
}

std::string file_hash(const FD& fd, const EVP_MD* digest, std::atomic<bool>& cancel) {
    const auto before = file_stat(fd);
    if (!S_ISREG(before.st_mode) || before.st_nlink != 1 || before.st_uid != geteuid())
        reject(RS_ERR_IO, "unsafe_installation");
    const auto context = std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)>(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    if (!context || EVP_DigestInit_ex(context.get(), digest, nullptr) != 1)
        reject(RS_ERR_INTERNAL, "steam_content_digest_failed");
    std::array<uint8_t, 256 * 1024> buffer{};
    for (off_t position = 0; position < before.st_size;) {
        if (cancel.load(std::memory_order_acquire)) reject(RS_ERR_CANCELLED, "cancelled");
        const auto count = pread(fd.get(), buffer.data(),
            static_cast<size_t>(std::min<off_t>(before.st_size - position, buffer.size())), position);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0 || EVP_DigestUpdate(context.get(), buffer.data(), static_cast<size_t>(count)) != 1)
            reject(RS_ERR_IO, "steam_content_verification_failed");
        position += count;
    }
    std::array<uint8_t, EVP_MAX_MD_SIZE> output{};
    unsigned length = 0;
    if (!unchanged(before, file_stat(fd)) || EVP_DigestFinal_ex(context.get(), output.data(), &length) != 1)
        reject(RS_ERR_IO, "steam_content_file_changed");
    return core::hex_encode(std::span<const uint8_t>(output.data(), length));
}

struct File {
    Components parts;
    uint64_t size{0};
    uint32_t flags{0};
    std::string digest, link;
    const DepotFileEntry* depot_file{nullptr};
    const InstallDepotPayload* depot{nullptr};

    bool is_directory() const { return has_depot_flag(flags, DepotFileFlag::Directory); }
    bool is_symlink() const { return has_depot_flag(flags, DepotFileFlag::Symlink); }
    bool same_payload(const File& other) const {
        return size == other.size && flags == other.flags && digest == other.digest && link == other.link;
    }
};

using Files = std::map<std::string, File>;

void validate_chunks(const DepotFileEntry& source) {
    std::map<uint64_t, uint64_t> ranges;
    for (const auto& chunk : source.chunks) {
        if (!chunk.cb_original || !chunk.cb_compressed ||
            chunk.cb_original > ChunkDownloader::kMaxChunkUncompressedBytes ||
            chunk.cb_compressed > CDNClient::kDefaultMaxChunkBytes || chunk.offset > source.size ||
            chunk.cb_original > source.size - chunk.offset || !ranges.emplace(chunk.offset, chunk.cb_original).second)
            reject(RS_ERR_PROTOCOL, "steam_invalid_chunk_ranges");
    }
    uint64_t end = 0;
    for (const auto& [offset, size] : ranges) {
        if (offset != end) reject(RS_ERR_PROTOCOL, "steam_invalid_chunk_ranges");
        end += size;
    }
    if (end != source.size) reject(RS_ERR_PROTOCOL, "steam_invalid_chunk_ranges");
}

void validate_hierarchy(const Files& files) {
    std::map<std::string, bool> canonical;
    for (const auto& [name, file] : files) {
        auto copy = name;
        for (char& byte : copy) if (byte >= 'A' && byte <= 'Z') byte += 'a' - 'A';
        if (!canonical.emplace(std::move(copy), file.is_directory()).second)
            reject(RS_ERR_PROTOCOL, "steam_conflicting_depot_paths");
    }
    for (const auto& [name, _] : canonical) {
        for (size_t at = name.find('/'); at != name.npos; at = name.find('/', at + 1)) {
            const auto upper = canonical.find(name.substr(0, at));
            if (upper != canonical.end() && !upper->second)
                reject(RS_ERR_PROTOCOL, "steam_conflicting_depot_paths");
        }
    }
}

Files build_file_index(const std::vector<std::unique_ptr<InstallDepotPayload>>& depots) {
    Files result;
    for (const auto& depot : depots) {
        for (const auto& source : depot->manifest.files) {
            File file;
            file.parts = path_parts(source.filename);
            if (core::ascii_iequals(file.parts.front(), partial_directory))
                reject(RS_ERR_PROTOCOL, "steam_conflicting_depot_paths");
            file.size = source.size;
            file.flags = source.flags;
            if (file.is_directory() && file.is_symlink()) reject(RS_ERR_PROTOCOL, "unsafe_manifest_path");
            if (file.is_symlink()) {
                file.link = confined_link(file.parts, source.linktarget);
            } else if (!file.is_directory()) {
                if (source.sha_content == std::array<uint8_t, 20>{} && source.size)
                    reject(RS_ERR_CLOUD_INTEGRITY, "steam_manifest_file_hash_missing");
                file.digest = source.sha_content == std::array<uint8_t, 20>{} ?
                    "da39a3ee5e6b4b0d3255bfef95601890afd80709" : core::hex_encode(source.sha_content);
                validate_chunks(source);
            }
            file.depot = depot.get();
            file.depot_file = &source;
            const auto duplicate = result.find(source.filename);
            if (duplicate != result.end()) {
                if (!duplicate->second.same_payload(file))
                    reject(RS_ERR_PROTOCOL, "steam_conflicting_depot_paths");
                continue;
            }
            if (result.size() >= max_entries) reject(RS_ERR_PROTOCOL, "steam_content_manifest_too_large");
            result.emplace(source.filename, std::move(file));
        }
    }
    if (result.empty()) reject(RS_ERR_PROTOCOL, "steam_content_empty_manifest");
    validate_hierarchy(result);
    return result;
}

enum class Match { verified, missing, different };

Match match_file(const FD& root, const File& expected, std::atomic<bool>& cancel) {
    const auto parent = parent_fd(root, expected.parts, false);
    if (!parent) return Match::missing;
    const auto& name = expected.parts.back();
    Stat observed{};
    if (fstatat(parent.get(), name.c_str(), &observed, AT_SYMLINK_NOFOLLOW)) {
        if (errno == ENOENT) return Match::missing;
        reject(RS_ERR_IO, "steam_content_verification_failed");
    }
    if (expected.is_directory()) return S_ISDIR(observed.st_mode) ? Match::verified : Match::different;
    if (expected.is_symlink()) {
        if (!S_ISLNK(observed.st_mode)) return Match::different;
        std::array<char, 4097> link{};
        const auto count = readlinkat(parent.get(), name.c_str(), link.data(), link.size());
        if (count <= 0 || static_cast<size_t>(count) == link.size()) return Match::different;
        return std::string_view(link.data(), static_cast<size_t>(count)) == expected.link ?
            Match::verified : Match::different;
    }

    if (!S_ISREG(observed.st_mode) || observed.st_nlink != 1 || observed.st_size < 0 ||
        static_cast<uint64_t>(observed.st_size) != expected.size) return Match::different;
    const FD file(openat(parent.get(), name.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK));
    if (!unchanged(observed, file_stat(file))) reject(RS_ERR_IO, "steam_content_file_changed");
    return file_hash(file, EVP_sha1(), cancel) == expected.digest ? Match::verified : Match::different;
}

using Tree = std::map<std::string, Stat>;

Tree inventory(const fs::path& path, const FD& fd) {
    Tree result{{".", file_stat(fd)}};
    for (const auto& entry : fs::recursive_directory_iterator(path)) {
        const auto relative = entry.path().lexically_relative(path).generic_string();
        path_parts(relative);
        Stat info{};
        if (lstat(entry.path().c_str(), &info) || info.st_dev != result.begin()->second.st_dev ||
            info.st_uid != geteuid() || result.size() >= max_entries ||
            (!S_ISREG(info.st_mode) && !S_ISDIR(info.st_mode) && !S_ISLNK(info.st_mode)) ||
            (S_ISREG(info.st_mode) && info.st_nlink != 1))
            reject(RS_ERR_IO, "unsafe_installation");
        result.emplace(relative, info);
    }
    return result;
}

bool unmodified(const Tree& before, const Tree& after) {
    return before.size() == after.size() && std::equal(before.begin(), before.end(), after.begin(),
        [](const auto& x, const auto& y) { return x.first == y.first && unchanged(x.second, y.second); });
}

std::string export_index(const Files& files) {
    auto output = JSON::array();
    for (const auto& [name, file] : files)
        output.push_back(JSON::array({name, file.size, file.flags, file.digest, file.link}));
    return output.dump();
}

Files import_index(std::string_view input) {
    const auto json = JSON::parse(input);
    if (!json.is_array() || json.empty() || json.size() > max_entries)
        reject(RS_ERR_PROTOCOL, "steam_content_receipt_invalid");
    Files result;
    for (const auto& item : json) {
        if (!item.is_array() || item.size() != 5 || !item[0].is_string() || !item[1].is_number_unsigned() ||
            !item[2].is_number_unsigned() || !item[3].is_string() || !item[4].is_string() ||
            item[2].get<uint64_t>() > std::numeric_limits<uint32_t>::max())
            reject(RS_ERR_PROTOCOL, "steam_content_receipt_invalid");
        const auto name = item[0].get<std::string>();
        File file{path_parts(name), item[1].get<uint64_t>(), item[2].get<uint32_t>(),
                  item[3].get<std::string>(), item[4].get<std::string>()};
        if ((!file.is_directory() && !file.is_symlink() && !valid_digest(file.digest, 40)) ||
            (file.is_symlink() && confined_link(file.parts, file.link) != file.link) ||
            !result.emplace(name, std::move(file)).second)
            reject(RS_ERR_PROTOCOL, "steam_content_receipt_invalid");
    }
    validate_hierarchy(result);
    return result;
}

bool same_scope(const JSON& receipt, const ContentInstallRequest& request) {
    return field(receipt, "schema") == 1 && field(receipt, "appID") == request.selection.app_id &&
        text(receipt, "steamID") == std::to_string(request.steam_id) && text(receipt, "profileID") == request.profile_id &&
        text(receipt, "platform") == DepotSelector::platform_to_string(request.selection.platform) &&
        text(receipt, "installDir") == request.target.generic_string();
}

void verify_receipt(const JSON& receipt, const ContentInstallRequest& request, const FD& target, std::string_view pin) {
    if (!same_scope(receipt, request) || text(receipt, "manifestFingerprint") != pin || !receipt_identity(target, receipt))
        reject(RS_ERR_NOT_AUTHORIZED, "steam_content_receipt_mismatch");
}

struct Verification {
    uint64_t verified{}, different{}, missing{};
    JSON sample = JSON::array();

    bool complete() const { return different == 0 && missing == 0; }

    void push(const std::string& path, Match match, uint64_t size) {
        if (match == Match::verified) {
            ++verified;
            return;
        }
        if (match == Match::missing) ++missing;
        else ++different;
        if (sample.size() < 32)
            sample.push_back({{"path", path}, {"state", match == Match::missing ? "missing" : "different"}, {"bytes", size}});
    }

    JSON result() const {
        return {{"verifiedFiles", verified}, {"differentFiles", different}, {"missingFiles", missing},
                {"differences", sample}, {"verification", complete() ? "verified" : "incomplete"}};
    }
};

bool resolves_inside(const fs::path& root, const std::string& path) {
    std::error_code error;
    const auto resolved = fs::canonical(root / path, error);
    return !error && resolved.generic_string().starts_with(root.generic_string() + "/");
}

Verification verify_files(const fs::path& path, const FD& root, const Files& files, const ContentInstall::Authorized& authorized,
                          const ContentInstall::Delivery& progress, std::atomic<bool>& cancel) {
    Verification verified;
    uint64_t done = 0, total = 0;
    for (const auto& [_, file] : files) total = add(total, file.size);
    for (const auto& [name, file] : files) {
        checkpoint(authorized, cancel);
        auto match = match_file(root, file, cancel);
        if (match == Match::verified && file.is_symlink() && !resolves_inside(path, name))
            match = Match::different;
        verified.push(name, match, file.size);
        done = add(done, file.size);
        if (progress) progress({"verifying", done, total, 0});
    }
    return verified;
}

struct LaunchInfo { JSON resolution, pins; };

LaunchInfo resolve_launch(const fs::path& staged_root, const fs::path& target,
                          const FD& stage, const Files& files, const InstallPlanModel& plan,
                          bool set_executable, std::atomic<bool>& cancel) {
    const bool mac = plan.platform == RS_PLATFORM_MACOS;
    const auto platform = mac ? LaunchPlatform::MacOS : LaunchPlatform::Windows;
    std::vector<SteamLaunchEntry> pics;
    for (const auto& item : plan.launch_entries)
        pics.push_back({item.executable, item.arguments, item.working_dir, item.launch_type,
                        item.description, item.os_list, item.os_arch});
    std::vector<std::string> bundles;
    if (mac) {
        constexpr std::string_view suffix = ".app/Contents/Info.plist";
        for (const auto& [name, file] : files) {
            if (file.is_directory() || file.is_symlink() || !name.ends_with(suffix)) continue;
            const auto directory = name.substr(0, name.size() - std::string_view("/Contents/Info.plist").size());
            if (directory.find(".app/") == directory.npos) bundles.push_back(directory);
        }
    }

    auto found = LaunchResolver::resolve_steam_launches(staged_root, platform, pics, bundles, !set_executable);
    std::vector<std::optional<AntiCheatLaunchEntry>> scan;
    for (const auto& candidate : found.launch_candidates) scan.push_back(
        AntiCheatLaunchEntry{candidate.executable, candidate.platform});
    const auto reports = mac ? std::vector<AntiCheatReport>{} :
        AntiCheatScanner::scan_launches(staged_root, "steam", scan);

    auto output = JSON::array();
    auto pins = JSON::object();
    JSON selected;
    for (size_t i = 0; i < found.launch_candidates.size(); ++i) {
        const auto& candidate = found.launch_candidates[i];
        const auto relative = fs::path(candidate.executable).lexically_relative(staged_root);
        const auto path = relative.generic_string();
        const auto manifest_entry = files.find(path);
        if (manifest_entry == files.end() || manifest_entry->second.is_symlink() ||
            manifest_entry->second.is_directory()) continue;
        const auto cwd = fs::path(candidate.working_directory).lexically_relative(staged_root);
        Components cwd_parts;
        if (cwd != "." && !ChunkDownloader::is_safe_relative_path(cwd.generic_string(), cwd_parts)) {
            continue;
        }
        const auto parts = path_parts(path);
        const auto parent = parent_fd(stage, parts, false);
        if (!parent) continue;
        const FD executable(openat(parent.get(), parts.back().c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
        const auto information = file_stat(executable);
        if (mac && set_executable && !(information.st_mode & S_IXUSR)) {
            if (fchmod(executable.get(), (information.st_mode & 0777) | S_IXUSR))
                reject(RS_ERR_IO, "steam_native_launcher_permissions");
            sync(executable);
        }
        pins[path] = file_hash(executable, EVP_sha256(), cancel);
        JSON converted = {{"id", candidate.id}, {"platform", DepotSelector::platform_to_string(plan.platform)},
            {"architecture", candidate.architecture == "arm64ec" ? "unknown" : candidate.architecture},
            {"executable", (target / relative).generic_string()}, {"installationRoot", target.generic_string()},
            {"workingDirectory", cwd == "." ? target.generic_string() : (target / cwd).generic_string()},
            {"arguments", candidate.arguments}, {"installed", true}, {"verification", candidate.verification},
            {"label", candidate.label}, {"source", candidate.source}, {"primary", candidate.primary}};
        if (i < reports.size()) {
            const auto& report = reports[i];
            auto providers = JSON::array();
            for (const auto& provider : report.providers)
                if (provider == "easyAntiCheat" || provider == "battlEye") providers.push_back(provider);
            JSON anti_cheat = {{"providers", providers}, {"scanComplete", report.scan_complete},
                {"protectedBootstrap", report.protected_bootstrap}};
            if (report.linux_x64_launcher) anti_cheat["linuxX64Launcher"] = *report.linux_x64_launcher;
            if (report.linux_x64_launcher_sha256) anti_cheat["linuxX64LauncherSHA256"] = *report.linux_x64_launcher_sha256;
            converted["antiCheat"] = std::move(anti_cheat);
        }
        if (found.installed_variant && candidate.id == found.installed_variant->id) selected = converted;
        output.push_back(std::move(converted));
    }
    return {{{"installedVariant", selected}, {"launchCandidates", output}, {"launchSelectionRequired", selected.is_null()}}, pins};
}

uint64_t total_bytes(const Files& files) {
    uint64_t result = 0;
    for (const auto& [_, file] : files) if (!file.is_directory() && !file.is_symlink()) result = add(result, file.size);
    return result;
}

void copy_owned(const FD& original, const FD& stage, const Components& parts, const Stat& expected) {
    const auto source_parent = parent_fd(original, parts, false);
    const auto stage_parent = parent_fd(stage, parts, true);
    if (!source_parent || !stage_parent) reject(RS_ERR_IO, "steam_content_file_changed");
    const auto& name = parts.back();
    const FD source(openat(source_parent.get(), name.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
    if (!unchanged(expected, file_stat(source))) reject(RS_ERR_IO, "steam_content_file_changed");
    const FD target(openat(stage_parent.get(), name.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
    if (!target || fcopyfile(source.get(), target.get(), nullptr, COPYFILE_ALL))
        reject(RS_ERR_IO, errno == ENOSPC ? "disk_full" : "steam_content_copy_failed");
    if (!unchanged(expected, file_stat(source))) reject(RS_ERR_IO, "steam_content_file_changed");
    sync(target);
    sync(stage_parent);
}

void copy_extras(const FD& original, const FD& stage, const Tree& tree, const Files& previous,
                 const Files& next, std::atomic<bool>& cancel) {
    for (const auto& [name, info] : tree) {
        if (name == "." || previous.contains(name)) continue;
        const auto parts = path_parts(name);
        const auto found = next.find(name);
        if (S_ISDIR(info.st_mode)) {
            const auto parent = parent_fd(stage, parts, true);
            if (!parent || (mkdirat(parent.get(), parts.back().c_str(), info.st_mode & 0777) && errno != EEXIST))
                reject(RS_ERR_IO, "steam_content_local_conflict");
            Stat state{};
            if (fstatat(parent.get(), parts.back().c_str(), &state, AT_SYMLINK_NOFOLLOW) || !S_ISDIR(state.st_mode))
                reject(RS_ERR_IO, "steam_content_local_conflict");
            continue;
        }
        if (!S_ISREG(info.st_mode) || found != next.end())
            reject(RS_ERR_IO, "steam_content_local_conflict");
        auto staged_parent = parent_fd(stage, parts, false);
        const FD saved(staged_parent ?
            openat(staged_parent.get(), parts.back().c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK) : -1);
        if (saved) {
            const auto original_parent = parent_fd(original, parts, false);
            const FD source(original_parent ?
                openat(original_parent.get(), parts.back().c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK) : -1);
            if (!unchanged(info, file_stat(source)) ||
                file_hash(source, EVP_sha256(), cancel) != file_hash(saved, EVP_sha256(), cancel))
                reject(RS_ERR_IO, "steam_content_local_conflict");
        } else {
            copy_owned(original, stage, parts, info);
        }
    }
}

std::string partial_name(std::string_view path, const File& manifest_file) {
    return sha256(std::string(path) + "\n" + manifest_file.digest) + ".part";
}

FD partial_root(const FD& stage) {
    if (mkdirat(stage.get(), partial_directory, 0700) && errno != EEXIST)
        reject(RS_ERR_IO, "local_io");
    FD folder(openat(stage.get(), partial_directory, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    const auto info = file_stat(folder);
    if (info.st_uid != geteuid() || (info.st_mode & 0777) != 0700)
        reject(RS_ERR_IO, "steam_content_stage_conflict");
    return folder;
}

bool verified_chunk(const FD& source, const DepotChunkData& expected, std::vector<uint8_t>& data) {
    if (!source) return false;
    data.resize(expected.cb_original);
    for (size_t read_bytes = 0; read_bytes < data.size();) {
        const auto count = pread(source.get(), data.data() + read_bytes, data.size() - read_bytes,
            static_cast<off_t>(expected.offset + read_bytes));
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return false;
        read_bytes += static_cast<size_t>(count);
    }
    std::array<uint8_t, 20> digest{};
    return core::sha1(data, digest) && digest == expected.sha;
}

void write_chunk(const FD& destination, uint64_t offset, std::span<const uint8_t> data) {
    while (!data.empty()) {
        const auto count = pwrite(destination.get(), data.data(), data.size(), static_cast<off_t>(offset));
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) reject(RS_ERR_IO, errno == ENOSPC ? "disk_full" : "local_io");
        offset += static_cast<uint64_t>(count);
        data = data.subspan(static_cast<size_t>(count));
    }
}

struct VerifiedChunk {
    size_t index;
    bool present{};
    size_t received{};
    std::vector<uint8_t> bytes;
};

// One group per installation keeps each worker's HTTP connection warm across
// files. Only the installer thread checks the account, writes and calls back.
// The number of chunks being read or awaiting delivery never exceeds the limit.
class ChunkReaders final {
    using Read = std::function<VerifiedChunk(size_t, std::atomic<bool>&)>;
    std::mutex lock_;
    std::condition_variable issued_, changed_;
    std::vector<std::thread> threads_;
    std::vector<VerifiedChunk> ready_;
    std::atomic<bool> stop_{false};
    const Read* read_{nullptr};
    size_t next_{}, limit_{}, active_{};
    bool closing_{};
    std::exception_ptr failure_;

    void fail(std::exception_ptr error) {
        if (!failure_) failure_ = error;
        // Never set the caller's cancel flag on a local failure: doing so
        // would turn an integrity error into an apparent user cancellation.
        stop_.store(true, std::memory_order_release);
        read_ = nullptr;
    }

    void worker() {
        std::unique_lock lock(lock_);
        for (;;) {
            issued_.wait(lock, [&] { return closing_ || (read_ && next_ < limit_); });
            if (closing_) return;
            const auto* read = read_;
            const auto index = next_++;
            ++active_;
            lock.unlock();
            try {
                auto chunk = (*read)(index, stop_);
                lock.lock();
                if (!failure_) ready_.push_back(std::move(chunk));
            } catch (...) {
                if (!lock.owns_lock()) lock.lock();
                fail(std::current_exception());
            }
            --active_;
            changed_.notify_one();
        }
    }

public:
    ~ChunkReaders() {
        {
            std::lock_guard guard(lock_);
            closing_ = true;
        }
        issued_.notify_all();
        for (auto& thread : threads_) thread.join();
    }

    void run(size_t count, size_t lanes, const Read& read, const std::function<void(const VerifiedChunk&)>& consume,
             const ContentInstall::Authorized& authorized, std::atomic<bool>& cancel) {
        // Allocation and thread creation happen before publishing the job.
        // Even a partial launch is owned by the destructor during unwinding.
        if (lanes > 1) {
            ready_.reserve(lanes);
            threads_.reserve(lanes);
            while (threads_.size() < lanes) {
                try { threads_.emplace_back([this] { worker(); }); }
                catch (const std::system_error&) { break; }
            }
        }
        lanes = std::min(lanes, threads_.size());
        if (lanes < 2) {
            for (size_t i = 0; i < count; ++i) {
                checkpoint(authorized, cancel);
                const auto chunk = read(i, cancel);
                checkpoint(authorized, cancel);
                consume(chunk);
            }
            return;
        }

        checkpoint(authorized, cancel);
        std::unique_lock lock(lock_);
        next_ = 0;
        limit_ = std::min(count, lanes);
        read_ = &read;
        issued_.notify_all();
        try {
            for (size_t delivered = 0; delivered < count;) {
                // Check user cancellation and account changes even while every
                // request is in flight. All HTTP and CM waits observe stop_.
                changed_.wait_for(lock, std::chrono::milliseconds(25), [&] { return failure_ || !ready_.empty(); });
                if (failure_) break;
                checkpoint(authorized, cancel);
                if (ready_.empty()) continue;
                auto chunk = std::move(ready_.front());
                ready_.erase(ready_.begin());
                lock.unlock();
                consume(chunk);
                lock.lock();
                ++delivered;
                if (!failure_ && limit_ < count) {
                    checkpoint(authorized, cancel);
                    ++limit_;
                    issued_.notify_one();
                }
            }
        } catch (...) {
            if (!lock.owns_lock()) lock.lock();
            fail(std::current_exception());
        }
        read_ = nullptr;
        changed_.wait(lock, [&] { return active_ == 0; });
        if (failure_) std::rethrow_exception(failure_);
    }
};

void write_regular_file(ChunkReaders& readers, const FD& stage, const FD& original, const Tree& old_tree, const File& file,
                        const std::string& path, bool may_reuse_original, uint64_t& network,
                        const std::function<void(uint64_t)>& progress, const ContentInstall::Authorized& authorized,
                        std::atomic<bool>& cancel) {
    if (file.size > static_cast<uint64_t>(std::numeric_limits<off_t>::max()))
        reject(RS_ERR_PROTOCOL, "steam_content_size_overflow");
    const auto folder = partial_root(stage);
    const auto name = partial_name(path, file);
    const auto parent = parent_fd(stage, file.parts, true);
    if (!parent) reject(RS_ERR_IO, "unsafe_installation");
    const auto& leaf = file.parts.back();
    const FD partial(openat(folder.get(), name.c_str(), O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600));
    const auto observed = file_stat(partial);
    if (!S_ISREG(observed.st_mode) || observed.st_uid != geteuid() || observed.st_nlink != 1)
        reject(RS_ERR_IO, "steam_content_stage_conflict");
    if (ftruncate(partial.get(), static_cast<off_t>(file.size)))
        reject(RS_ERR_IO, errno == ENOSPC ? "disk_full" : "local_io");

    FD reusable;
    if (may_reuse_original && old_tree.contains(path)) {
        const auto source_parent = parent_fd(original, file.parts, false);
        if (!source_parent) reject(RS_ERR_IO, "steam_content_file_changed");
        reusable = FD(openat(source_parent.get(), leaf.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
        if (!unchanged(old_tree.at(path), file_stat(reusable))) reject(RS_ERR_IO, "steam_content_file_changed");
    }

    // The verified manifest covers the file with disjoint intervals.
    // Readers pread only their chunk. The installer uses pwrite and verifies
    // the complete staging file before it can replace any installed file.
    const auto& chunks = file.depot_file->chunks;
    size_t largest = 1;
    for (const auto& chunk : chunks) {
        // Both the encrypted and compressed inputs can coexist with the
        // decoded payload. Leave room for both verification buffers too.
        largest = std::max(largest, 2 * (static_cast<size_t>(chunk.cb_compressed) + chunk.cb_original));
    }
    const auto workers = std::max<size_t>(1, std::min<size_t>({chunks.size(), 12,
        file.depot->max_parallel_fetches, (96u << 20) / largest}));
    uint64_t done = 0;
    readers.run(chunks.size(), workers, [&](size_t index, std::atomic<bool>& stopped) {
        const auto& chunk = chunks[index];
        VerifiedChunk result{};
        result.index = index;
        // ftruncate also extends a brand-new staging file. Only ranges that
        // already existed before it can possibly be resumed from disk.
        const auto end = chunk.offset + chunk.cb_original; // validated against file.size above
        result.present = observed.st_size > 0 && end <= static_cast<uint64_t>(observed.st_size) &&
            verified_chunk(partial, chunk, result.bytes);
        if (!result.present && !verified_chunk(reusable, chunk, result.bytes)) {
            if (stopped.load(std::memory_order_acquire)) reject(RS_ERR_CANCELLED, "cancelled");
            std::vector<uint8_t> encrypted;
            auto status = file.depot->fetch_chunk(chunk, encrypted, stopped);
            if (status != RS_OK) reject(status, "steam_content_transfer_failed");
            result.received = encrypted.size();
            status = ChunkDownloader::decode_chunk(chunk, encrypted, file.depot->depot_key, result.bytes);
            if (status != RS_OK) reject(status, "integrity_error");
        }
        return result;
    }, [&](const VerifiedChunk& result) {
        const auto& chunk = chunks[result.index];
        if (!result.present) write_chunk(partial, chunk.offset, result.bytes);
        network = add(network, result.received);
        done += chunk.cb_original;
        progress(done);
    }, authorized, cancel);
    checkpoint(authorized, cancel);
    if (reusable && !unchanged(old_tree.at(path), file_stat(reusable)))
        reject(RS_ERR_IO, "steam_content_file_changed");
    if (file_hash(partial, EVP_sha1(), cancel) != file.digest)
        reject(RS_ERR_CLOUD_INTEGRITY, "integrity_error");
    if (fchmod(partial.get(), has_depot_flag(file.flags, DepotFileFlag::Executable) ? 0755 : 0644))
        reject(RS_ERR_IO, "steam_content_file_permissions");
    sync(partial);
    Stat previous{};
    if (fstatat(parent.get(), leaf.c_str(), &previous, AT_SYMLINK_NOFOLLOW) == 0 &&
        (!S_ISREG(previous.st_mode) || previous.st_uid != geteuid() || previous.st_nlink != 1))
        reject(RS_ERR_IO, "steam_content_stage_conflict");
    if (renameat(folder.get(), name.c_str(), parent.get(), leaf.c_str()))
        reject(RS_ERR_IO, "steam_content_stage_conflict");
    sync(folder);
    sync(parent);
    // The complete digest was verified on the open descriptor above. Check
    // the renamed entry still denotes that exact file without rereading it.
    Stat staged{};
    if (fstatat(parent.get(), leaf.c_str(), &staged, AT_SYMLINK_NOFOLLOW) ||
        !unchanged(staged, file_stat(partial)) || staged.st_nlink != 1)
        reject(RS_ERR_IO, "steam_content_file_changed");
}

uint64_t write_files(const fs::path& stage_path, const FD& stage, const FD& original, const Files& files,
                 const Files* previous, const Tree& old_tree, const ContentInstall::Authorized& authorized,
                 const ContentInstall::Delivery& progress, std::atomic<bool>& cancel) {
    const uint64_t total = total_bytes(files);
    uint64_t completed = 0, network = 0;
    ChunkDownloader writer;
    ChunkReaders readers;
    for (const auto& [name, file] : files) {
        checkpoint(authorized, cancel);
        if (match_file(stage, file, cancel) != Match::verified) {
            bool verified_after_write = false;
            if (previous && !file.is_directory() && !file.is_symlink() && previous->contains(name) &&
                previous->at(name).same_payload(file) && old_tree.contains(name)) {
                copy_owned(original, stage, file.parts, old_tree.at(name));
            } else if (!file.is_directory() && !file.is_symlink()) {
                const bool reuse = previous && previous->contains(name) &&
                    !previous->at(name).is_directory() && !previous->at(name).is_symlink();
                write_regular_file(readers, stage, original, old_tree, file, name, reuse, network,
                    [&](uint64_t count) {
                        if (progress) progress({"downloading", add(completed, count), total, network});
                    }, authorized, cancel);
                verified_after_write = true;
            } else {
                DepotManifest entry;
                entry.depot_id = file.depot->selection.depot_id;
                entry.files.push_back(*file.depot_file);
                if (file.is_symlink()) entry.files.front().linktarget = file.link;
                ChunkDownloadSummary summary;
                const auto fetch = [&](const DepotChunkData& chunk, std::vector<uint8_t>& data, std::atomic<bool>& stop) {
                    if (!authorized()) return RS_ERR_DISCONNECTED;
                    return file.depot->fetch_chunk(chunk, data, stop);
                };
                const auto code = writer.download_manifest_files(entry, file.depot->depot_key, stage_path, fetch,
                    [&](const ChunkDownloadProgress& chunk) {
                        if (progress) progress({"downloading", add(completed, chunk.bytes_completed), total,
                                                add(network, chunk.network_bytes_received)});
                    }, cancel, &summary);
                if (code != RS_OK) reject(code, code == RS_ERR_CLOUD_INTEGRITY ? "integrity_error" : "steam_content_transfer_failed");
                network = add(network, summary.network_bytes_received);
            }
            // Copies and links still need validation here. The final tree
            // verification before publication always covers every file.
            if (!verified_after_write && match_file(stage, file, cancel) != Match::verified)
                reject(RS_ERR_CLOUD_INTEGRITY, "integrity_error");
        }
        completed = add(completed, file.size);
        if (progress) progress({"downloading", completed, total, network});
    }
    if (unlinkat(stage.get(), partial_directory, AT_REMOVEDIR) && errno != ENOENT)
        reject(RS_ERR_IO, "steam_content_stage_conflict");
    sync(stage);
    return network;
}

std::string tree_seal(const Tree& tree) {
    std::string proof;
    for (const auto& [name, info] : tree) {
        const auto top = name == ".";
        proof += JSON::array({name, info.st_ino, info.st_mode, info.st_nlink, info.st_uid,
            top ? 0 : info.st_size, top ? 0 : info.st_mtimespec.tv_sec, top ? 0 : info.st_mtimespec.tv_nsec,
            top ? 0 : info.st_ctimespec.tv_sec, top ? 0 : info.st_ctimespec.tv_nsec}).dump();
        proof += '\n';
    }
    return sha256(proof);
}

void verify_stage_names(const Tree& tree, const Files& files, const Files* previous, const Tree& original) {
    std::set<std::string> admitted{"."};
    for (const auto& [name, _] : files) {
        if (!tree.contains(name)) reject(RS_ERR_CLOUD_INTEGRITY, "steam_manifest_path_alias");
        admitted.insert(name);
        for (auto parent = fs::path(name).parent_path(); !parent.empty(); parent = parent.parent_path())
            admitted.insert(parent.generic_string());
    }
    if (previous) {
        for (const auto& [name, _] : original)
            if (!previous->contains(name)) admitted.insert(name);
    }
    for (const auto& [name, _] : tree)
        if (!admitted.contains(name)) reject(RS_ERR_IO, "steam_content_stage_conflict");
}

void disk_space(const FD& stage, const Files& files, const Files* previous,
                const Tree& original_tree, uint64_t reserved, std::atomic<bool>& cancel) {
    auto logical = total_bytes(files);
    auto needed = uint64_t{0};
    struct statvfs space{};
    if (fstatvfs(stage.get(), &space) || !space.f_frsize) reject(RS_ERR_IO, "local_io");
    const auto block = static_cast<uint64_t>(space.f_frsize);
    const FD partial(openat(stage.get(), partial_directory, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    for (const auto& [name, file] : files) {
        if (match_file(stage, file, cancel) == Match::verified) continue;
        auto remaining = file.size;
        Stat info{};
        if (partial && !file.is_directory() && !file.is_symlink() &&
            fstatat(partial.get(), partial_name(name, file).c_str(), &info, AT_SYMLINK_NOFOLLOW) == 0 &&
            S_ISREG(info.st_mode) && info.st_uid == geteuid() && info.st_nlink == 1) {
            remaining -= std::min(remaining, static_cast<uint64_t>(info.st_blocks) * 512u);
        }
        needed = add(needed, add(remaining, block));
    }
    if (previous) {
        for (const auto& [name, info] : original_tree) {
            if (!S_ISREG(info.st_mode) || previous->contains(name)) continue;
            const auto size = static_cast<uint64_t>(info.st_size);
            logical = add(logical, size);
            const auto parts = path_parts(name);
            const auto parent = parent_fd(stage, parts, false);
            Stat existing{};
            if (!parent || fstatat(parent.get(), parts.back().c_str(), &existing, AT_SYMLINK_NOFOLLOW))
                needed = add(needed, add(size, block));
        }
    }
    if ((reserved && logical > reserved) || needed / block > space.f_bavail)
        reject(RS_ERR_IO, "disk_full");
}

std::string stage_name(const ContentInstallRequest& request) { return ".ready-steam-update-" + request.job_id; }
std::string transit_name(const ContentInstallRequest& request) { return ".ready-steam-displaced-" + request.job_id; }
std::string stage_state_name(const ContentInstallRequest& request) { return "stage-" + request.job_id + ".json"; }

fs::path receipt_directory(const ContentInstallRequest& request) {
    return request.state_root / "Profiles" / request.profile_id / "Stores/steam/NativeContent" /
        std::to_string(request.selection.app_id) / DepotSelector::platform_to_string(request.selection.platform);
}

void validate_target_scope(const ContentInstallRequest& request) {
    (void)directory(request.state_root);
    const auto target = request.target.generic_string();
    const auto root = request.state_root.generic_string();
    if (request.target.filename().empty() || request.target.parent_path() == "/" || target == root ||
        root.starts_with(target + "/")) reject(RS_ERR_IO, "unsafe_installation");
    for (const auto* protected_root : {"Profiles", "Storage", "InstallLocks", "Tools", "Runtimes", "Migration"}) {
        const auto guarded = (request.state_root / protected_root).generic_string();
        if (target == guarded || target.starts_with(guarded + "/"))
            reject(RS_ERR_IO, "unsafe_installation");
    }
}

FD operation_lock(const FD& state) {
    FD fd(openat(state.get(), "operation.lock", O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600));
    const auto info = file_stat(fd);
    if (!S_ISREG(info.st_mode) || info.st_uid != geteuid() || (info.st_mode & 0777) != 0600 || info.st_nlink != 1)
        reject(RS_ERR_IO, "unsafe_state_path");
    if (flock(fd.get(), LOCK_EX | LOCK_NB)) reject(RS_ERR_BUSY, "installation_busy");
    return fd;
}

JSON slot(const FD& parent, const std::string& path) {
    Stat information{};
    if (fstatat(parent.get(), path.c_str(), &information, AT_SYMLINK_NOFOLLOW)) {
        if (errno == ENOENT) return nullptr;
        reject(RS_ERR_IO, "steam_publication_identity_failed");
    }
    if (!S_ISDIR(information.st_mode) || information.st_dev != file_stat(parent).st_dev)
        reject(RS_ERR_IO, "steam_publication_conflict");
    return identity(information);
}

enum class RenameMode { swap, exclusive };

int rename_child(const FD& folder, const std::string& from, const std::string& to, RenameMode mode) {
    if (!renameatx_np(folder.get(), from.c_str(), folder.get(), to.c_str(),
                      mode == RenameMode::swap ? RENAME_SWAP : RENAME_EXCL)) return 0;
    return errno;
}

RenameMode probe_publication(const fs::path& parent) {
    auto probe = (parent / ".ready-steam-probe-XXXXXX").generic_string();
    if (!mkdtemp(probe.data())) reject(RS_ERR_IO, "steam_publication_unavailable");
    const auto clear = [&] {
        rmdir((fs::path(probe) / "first").c_str());
        rmdir((fs::path(probe) / "second").c_str());
        rmdir((fs::path(probe) / "temporary").c_str());
        rmdir(probe.c_str());
    };
    try {
        const auto fd = directory(probe);
        if (mkdirat(fd.get(), "first", 0700) || mkdirat(fd.get(), "second", 0700))
            reject(RS_ERR_IO, "steam_publication_unavailable");
        const auto initial = slot(fd, "first");
        const auto alternate = slot(fd, "second");
        const auto error = rename_child(fd, "first", "second", RenameMode::swap);
        if (!error) {
            if (slot(fd, "first") != alternate || slot(fd, "second") != initial)
                reject(RS_ERR_IO, "steam_publication_identity_failed");
            clear();
            return RenameMode::swap;
        }
        if ((error != ENOTSUP && error != EOPNOTSUPP && error != ENOSYS) ||
            rename_child(fd, "first", "second", RenameMode::exclusive) != EEXIST ||
            rename_child(fd, "first", "temporary", RenameMode::exclusive) ||
            slot(fd, "temporary") != initial || slot(fd, "second") != alternate)
            reject(RS_ERR_IO, "steam_publication_unavailable");
        sync(fd);
        clear();
        return RenameMode::exclusive;
    } catch (...) {
        clear();
        throw;
    }
}

enum class Place { initial, displaced, promoted, complete };

struct Publication {
    const ContentInstallRequest& request;
    const FD& parent;
    const JSON parent_identity, old_identity, new_identity;
    const std::string target, stage, transit;

    static JSON rebind(const FD& folder, const JSON& journal, std::string_view key) {
        auto pin = field(journal, key);
        const auto volume = text(journal, "volumeUUID");
        if (!volume.empty()) {
            if (!pin.is_array() || pin.size() != 2 || !core::ascii_iequals(volume_uuid(folder), volume))
                reject(RS_ERR_IO, "steam_publication_conflict");
            pin[0] = device(file_stat(folder));
        }
        return pin;
    }

    Publication(const ContentInstallRequest& input, const FD& folder, const JSON& journal)
        : request(input), parent(folder), parent_identity(rebind(folder, journal, "parent")),
          old_identity(rebind(folder, journal, "original")), new_identity(rebind(folder, journal, "replacement")),
          target(input.target.filename().generic_string()), stage(stage_name(input)), transit(transit_name(input)) {
        if (!old_identity.is_array() || !new_identity.is_array() || old_identity.size() != 2 ||
            new_identity.size() != 2 || old_identity == new_identity || parent_identity != identity(file_stat(parent)))
            reject(RS_ERR_IO, "steam_publication_conflict");
    }

    Place location() const {
        if (identity(file_stat(directory(request.target.parent_path()))) != parent_identity)
            reject(RS_ERR_IO, "steam_publication_conflict");
        const auto current = slot(parent, target), staging = slot(parent, stage), moving = slot(parent, transit);
        if (current == old_identity && staging == new_identity && moving.is_null()) return Place::initial;
        if (current.is_null() && staging == new_identity && moving == old_identity) return Place::displaced;
        if (current == new_identity && staging.is_null() && moving == old_identity) return Place::promoted;
        if (current == new_identity && staging == old_identity && moving.is_null()) return Place::complete;
        reject(RS_ERR_IO, "steam_publication_conflict");
    }

    void move(Place before, Place after, const std::string& from, const std::string& to) const {
        if (location() != before || rename_child(parent, from, to, RenameMode::exclusive))
            reject(RS_ERR_IO, "steam_publication_conflict");
        sync(parent);
        if (location() != after) reject(RS_ERR_IO, "steam_publication_conflict");
    }

    void rollback() const {
        if (location() == Place::complete) move(Place::complete, Place::promoted, stage, transit);
        if (location() == Place::promoted) move(Place::promoted, Place::displaced, target, stage);
        if (location() == Place::displaced) move(Place::displaced, Place::initial, transit, target);
    }

    void commit(RenameMode mode) const {
        if (mode == RenameMode::swap) {
            if (location() == Place::initial) {
                if (rename_child(parent, target, stage, mode)) reject(RS_ERR_IO, "steam_publication_conflict");
                sync(parent);
            }
            if (location() != Place::complete) reject(RS_ERR_IO, "steam_publication_conflict");
            return;
        }
        try {
            if (location() == Place::initial) move(Place::initial, Place::displaced, target, transit);
            if (location() == Place::displaced) move(Place::displaced, Place::promoted, stage, target);
            if (location() == Place::promoted) move(Place::promoted, Place::complete, transit, stage);
        } catch (...) {
            rollback();
            throw;
        }
    }
};

JSON completion(const ContentInstallRequest& request, const FD& root, const InstallPlanModel& plan,
                JSON verified, const LaunchInfo& launch) {
    auto manifests = JSON::object();
    for (const auto& depot : plan.depots) manifests[std::to_string(depot.depot_id)] = std::to_string(depot.manifest_id);
    verified.update(launch.resolution);
    verified["type"] = "result";
    verified["manifestFingerprint"] = request.expected_fingerprint;
    verified["manifests"] = manifests;
    verified["targetIdentity"] = identity(file_stat(root));
    const auto volume = volume_uuid(root);
    if (!volume.empty()) verified["volumeUUID"] = volume;
    verified["downloadComplete"] = text(verified, "verification") == "verified";
    return verified;
}

JSON make_receipt(const ContentInstallRequest& request, const JSON& result, std::string index,
                  const LaunchInfo& launch) {
    JSON receipt = {{"schema", 1}, {"steamID", std::to_string(request.steam_id)}, {"profileID", request.profile_id},
        {"appID", request.selection.app_id}, {"platform", DepotSelector::platform_to_string(request.selection.platform)},
        {"installDir", request.target.generic_string()}, {"jobID", request.job_id},
        {"targetIdentity", field(result, "targetIdentity")}, {"manifestFingerprint", request.expected_fingerprint},
        {"manifests", field(result, "manifests")}, {"contentIndexSHA256", std::move(index)},
        {"previousManifestFingerprint", request.previous_fingerprint},
        {"launchResolution", launch.resolution}, {"launcherPins", launch.pins}, {"result", result}};
    if (!text(result, "volumeUUID").empty()) receipt["volumeUUID"] = text(result, "volumeUUID");
    return receipt;
}

void clear_journal(const FD& state) {
    if (unlinkat(state.get(), "publishing.json", 0)) reject(RS_ERR_IO, "steam_publication_receipt_failed");
    sync(state);
}

JSON finish_publication(const ContentInstallRequest& request, const FD& state, const JSON& receipt) {
    atomic_file(state, "installed.json", receipt.dump());
    const auto stage_state = stage_state_name(request);
    if (unlinkat(state.get(), stage_state.c_str(), 0) && errno != ENOENT)
        reject(RS_ERR_IO, "steam_publication_receipt_failed");
    clear_journal(state);
    return field(receipt, "result");
}

Files read_index(const FD& state, const JSON& receipt) {
    const auto digest = text(receipt, "contentIndexSHA256");
    if (!valid_digest(digest, 64)) reject(RS_ERR_PROTOCOL, "steam_content_receipt_invalid");
    const auto index = read_private(state, "index-" + digest + ".json", max_index);
    if (index.empty() || sha256(index) != digest) reject(RS_ERR_CLOUD_INTEGRITY, "steam_content_receipt_changed");
    return import_index(index);
}

JSON cached_launch(const FD& target, const JSON& receipt, std::atomic<bool>& cancel) {
    const auto& pins = field(receipt, "launcherPins");
    const auto& resolution = field(receipt, "launchResolution");
    if (!pins.is_object() || !resolution.is_object() || !field(resolution, "launchCandidates").is_array())
        reject(RS_ERR_PROTOCOL, "steam_content_receipt_invalid");
    for (const auto& [path, digest] : pins.items()) {
        auto parts = path_parts(path);
        const auto parent = parent_fd(target, parts, false);
        if (!parent) reject(RS_ERR_IO, "steam_content_launcher_changed");
        const FD file(openat(parent.get(), parts.back().c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
        if (!file || digest != file_hash(file, EVP_sha256(), cancel))
            reject(RS_ERR_CLOUD_INTEGRITY, "steam_content_launcher_changed");
    }
    return field(receipt, "result");
}

std::optional<JSON> recover_or_resolve(const ContentInstallRequest& request, const ContentInstall::Authorized& authorized,
                                        std::atomic<bool>& cancel) {
    const auto location = receipt_directory(request);
    if (request.mode == RS_CONTENT_RESOLVE_LAUNCH || request.mode == RS_CONTENT_INSPECT_UPDATE) {
        validate_target_scope(request);
        const auto lease = Lease(request.target, request.state_root, false);
        const auto target = directory(request.target);
        const auto state = private_state(request, false);
        if (!read_json(state, "publishing.json").is_null()) reject(RS_ERR_BUSY, "installation_busy");
        const auto receipt = read_json(state, "installed.json");
        verify_receipt(receipt, request, target, request.expected_fingerprint);
        checkpoint(authorized, cancel);
        if (request.mode == RS_CONTENT_RESOLVE_LAUNCH) return cached_launch(target, receipt, cancel);
        if (request.target_inode && !identity_matches(target, request.target_device, request.target_inode,
                                                      request.target_volume_uuid))
            reject(RS_ERR_IO, "installation_changed");
        const auto files = read_index(state, receipt);
        const auto tree = inventory(request.target, target);
        uint64_t extra_bytes = 0, extra_files = 0;
        for (const auto& [name, info] : tree) {
            checkpoint(authorized, cancel);
            if (files.contains(name) || S_ISDIR(info.st_mode)) continue;
            if (!S_ISREG(info.st_mode)) reject(RS_ERR_IO, "steam_content_local_conflict");
            extra_bytes = add(extra_bytes, static_cast<uint64_t>(info.st_size));
            ++extra_files;
        }
        if (!unmodified(tree, inventory(request.target, directory(request.target))))
            reject(RS_ERR_IO, "steam_content_file_changed");
        checkpoint(authorized, cancel);
        auto result = JSON{{"type", "result"}, {"extraBytes", extra_bytes}, {"extraFiles", extra_files},
            {"manifestFingerprint", request.expected_fingerprint}, {"targetIdentity", identity(file_stat(target))}};
        const auto volume = volume_uuid(target);
        if (!volume.empty()) result["volumeUUID"] = volume;
        return result;
    }
    if (request.mode != RS_CONTENT_INSTALL && request.mode != RS_CONTENT_UPDATE) return {};
    std::error_code error;
    if (!fs::exists(fs::symlink_status(location / "publishing.json", error))) {
        if (error && error != std::errc::no_such_file_or_directory)
            reject(RS_ERR_IO, "unsafe_state_path");
        error.clear();
        if (!fs::exists(fs::symlink_status(location / "installed.json", error))) {
            if (error && error != std::errc::no_such_file_or_directory)
                reject(RS_ERR_IO, "unsafe_state_path");
            return {};
        }
        validate_target_scope(request);
        const auto state = private_state(request, false);
        const auto existing = read_json(state, "installed.json");
        if (!same_scope(existing, request) || text(existing, "jobID") != request.job_id ||
            text(existing, "manifestFingerprint") != request.expected_fingerprint) return {};
        const auto lease = Lease(request.target, request.state_root, false);
        const auto target = directory(request.target);
        const auto receipt = read_json(state, "installed.json");
        const auto previous = field(receipt, "previousManifestFingerprint");
        if (existing != receipt || (!previous.is_null() && previous != request.previous_fingerprint) ||
            !read_json(state, "publishing.json").is_null())
            reject(RS_ERR_IO, "steam_content_receipt_changed");
        verify_receipt(receipt, request, target, request.expected_fingerprint);
        checkpoint(authorized, cancel);
        return cached_launch(target, receipt, cancel);
    }
    validate_target_scope(request);
    const auto lease = Lease(request.target.parent_path(), request.state_root, true);
    const auto folder = directory(request.target.parent_path());
    const auto state = private_state(request, false);
    const auto lock = operation_lock(state);
    const auto journal = read_json(state, "publishing.json");
    if (journal.is_null()) return {};
    auto receipt = field(journal, "receipt");
    if (!same_scope(receipt, request) || text(receipt, "jobID") != request.job_id ||
        text(receipt, "manifestFingerprint") != request.expected_fingerprint ||
        text(journal, "previousFingerprint") != request.previous_fingerprint)
        reject(RS_ERR_NOT_AUTHORIZED, "steam_publication_receipt_mismatch");
    const auto method = text(journal, "method");
    if (method != "swap" && method != "exclusive") reject(RS_ERR_PROTOCOL, "steam_publication_conflict");
    const auto mode = method == "swap" ? RenameMode::swap : RenameMode::exclusive;
    const Publication transaction(request, folder, journal);
    const auto place = transaction.location();
    const auto replacement_path = request.target.parent_path() /
        (place == Place::initial || place == Place::displaced ? transaction.stage : transaction.target);
    const auto replacement = directory(replacement_path);
    const auto original_path = request.target.parent_path() /
        (place == Place::initial ? transaction.target : place == Place::complete ? transaction.stage : transaction.transit);
    const auto old_tree = inventory(original_path, directory(original_path));
    const auto new_tree = inventory(replacement_path, replacement);
    if (text(journal, "originalSeal") != tree_seal(old_tree) ||
        text(journal, "replacementSeal") != tree_seal(new_tree)) {
        if (read_json(state, "installed.json") != receipt) {
            if (mode == RenameMode::exclusive) transaction.rollback();
            else if (place == Place::complete) {
                if (rename_child(folder, transaction.target, transaction.stage, RenameMode::swap))
                    reject(RS_ERR_IO, "steam_publication_conflict");
                sync(folder);
            }
            clear_journal(state);
        }
        reject(RS_ERR_CLOUD_INTEGRITY, "steam_content_file_changed");
    }
    const auto files = read_index(state, receipt);
    if (!verify_files(replacement_path, replacement, files, authorized, {}, cancel).complete() || transaction.location() != place)
        reject(RS_ERR_CLOUD_INTEGRITY, "integrity_error");
    checkpoint(authorized, cancel);
    transaction.commit(mode);
    const auto installed = directory(request.target);
    receipt["targetIdentity"] = identity(file_stat(installed));
    receipt["result"]["targetIdentity"] = receipt["targetIdentity"];
    return finish_publication(request, state, receipt);
}

ContentInstallResult execute(const ContentInstallRequest& request, const InstallPlanModel& plan,
                             const ContentInstall::LoadDepot& load_depot,
                             const ContentInstall::Authorized& authorized, const ContentInstall::Delivery& progress,
                             std::atomic<bool>& cancel) {
    checkpoint(authorized, cancel);
    if (!plan.verified || !plan.available || plan.app_id != request.selection.app_id ||
        plan.platform != request.selection.platform || plan.branch != request.selection.branch ||
        plan.language != request.selection.language || plan.architecture != request.selection.architecture ||
        !valid_digest(request.expected_fingerprint, 64) || plan.fingerprint_sha256 != request.expected_fingerprint ||
        plan.depots.empty() || plan.depots.size() > DepotSelector::kMaxCandidateDepots)
        reject(RS_ERR_NOT_AUTHORIZED, "steam_plan_changed");
    if (request.mode == RS_CONTENT_UPDATE && (!valid_digest(request.previous_fingerprint, 64) || !request.reserved_bytes))
        reject(RS_ERR_INVALID_ARG, "steam_update_baseline_required");
    if (request.mode == RS_CONTENT_UPDATE && request.previous_fingerprint == request.expected_fingerprint)
        reject(RS_ERR_INVALID_ARG, "steam_content_already_current");

    const bool mutate = request.mode == RS_CONTENT_INSTALL || request.mode == RS_CONTENT_UPDATE;
    validate_target_scope(request);
    const auto lease = Lease(request.target, request.state_root, mutate);
    const auto original = directory(request.target);
    const auto observed = file_stat(original);
    const bool stores_receipt = mutate || request.mode == RS_CONTENT_IMPORT;
    const auto state = stores_receipt ? private_state(request, true) : FD{};
    const auto lock = stores_receipt ? operation_lock(state) : FD{};
    if (stores_receipt && !read_json(state, "publishing.json").is_null()) reject(RS_ERR_BUSY, "installation_busy");
    const auto receipt = stores_receipt ? read_json(state, "installed.json") : JSON{};
    if (stores_receipt && !receipt.is_null() && !same_scope(receipt, request))
        reject(RS_ERR_NOT_AUTHORIZED, "steam_content_receipt_mismatch");

    if (mutate && same_scope(receipt, request) && receipt_identity(original, receipt) &&
        text(receipt, "jobID") == request.job_id && text(receipt, "manifestFingerprint") == request.expected_fingerprint) {
        return {RS_OK, {}, cached_launch(original, receipt, cancel).dump()};
    }
    if ((mutate || request.target_inode) &&
        !identity_matches(original, request.target_device, request.target_inode, request.target_volume_uuid))
        reject(RS_ERR_IO, "installation_changed");

    const auto old_tree = inventory(request.target, original);
    std::optional<Files> previous;
    if (request.mode == RS_CONTENT_UPDATE) {
        verify_receipt(receipt, request, original, request.previous_fingerprint);
        previous = read_index(state, receipt);
        if (!verify_files(request.target, original, *previous, authorized, {}, cancel).complete())
            reject(RS_ERR_CLOUD_INTEGRITY, "steam_content_local_changes");
    } else if (mutate && old_tree.size() != 1) {
        reject(RS_ERR_IO, "steam_existing_installation_requires_import");
    }

    std::set<uint32_t> ids;
    std::vector<std::unique_ptr<InstallDepotPayload>> depots;
    size_t entries = 0;
    for (const auto& selected : plan.depots) {
        checkpoint(authorized, cancel);
        if (!selected.depot_id || !selected.manifest_id || !ids.insert(selected.depot_id).second)
            reject(RS_ERR_PROTOCOL, "steam_invalid_manifest_selection");
        auto depot = std::make_unique<InstallDepotPayload>();
        const auto code = load_depot(selected, *depot, cancel);
        if (code != RS_OK) reject(code, "steam_depot_unavailable");
        if (depot->manifest.filenames_encrypted || depot->manifest.depot_id != selected.depot_id ||
            depot->manifest.manifest_gid != selected.manifest_id ||
            depot->manifest.files.size() > max_entries - entries || (mutate && !depot->fetch_chunk))
            reject(RS_ERR_CLOUD_INTEGRITY, "steam_manifest_selection_mismatch");
        entries += depot->manifest.files.size();
        depots.push_back(std::move(depot));
    }
    const auto files = build_file_index(depots);

    if (!mutate) {
        const auto result = verify_files(request.target, original, files, authorized, progress, cancel);
        const auto launch = result.complete() ? resolve_launch(request.target, request.target, original, files, plan, false, cancel) :
            LaunchInfo{JSON{{"installedVariant", nullptr}, {"launchCandidates", JSON::array()}, {"launchSelectionRequired", true}}, JSON::object()};
        auto output = completion(request, original, plan, result.result(), launch);
        if (!unmodified(old_tree, inventory(request.target, directory(request.target))))
            reject(RS_ERR_IO, "steam_content_file_changed");
        if (request.mode == RS_CONTENT_IMPORT && result.complete()) {
            const auto index = export_index(files), digest = sha256(index);
            checkpoint(authorized, cancel);
            atomic_file(state, "index-" + digest + ".json", index, max_index);
            atomic_file(state, "installed.json", make_receipt(request, output, digest, launch).dump());
        }
        return {RS_OK, {}, output.dump()};
    }

    const auto parent_path = request.target.parent_path();
    const auto parent = directory(parent_path);
    const auto name = stage_name(request);
    const auto stage_path = parent_path / name;
    const auto proof_name = stage_state_name(request);
    const auto proof = read_json(state, proof_name);
    const auto rename_mode = probe_publication(parent_path);
    if (proof.is_null()) {
        if (mkdirat(parent.get(), name.c_str(), 0700))
            reject(RS_ERR_IO, "steam_content_stage_conflict");
        atomic_file(state, proof_name, JSON{{"identity", identity(file_stat(directory(stage_path)))},
                    {"original", identity(observed)}, {"volumeUUID", volume_uuid(original)},
                    {"steamID", std::to_string(request.steam_id)}, {"fingerprint", request.expected_fingerprint},
                    {"previousFingerprint", request.previous_fingerprint}}.dump());
        sync(parent);
    }
    const auto stage = directory(stage_path);
    const auto stage_lease = Lease(stage_path, request.state_root, true);
    const auto stage_proof = read_json(state, proof_name);
    if (Publication::rebind(stage, stage_proof, "identity") != identity(file_stat(stage)) ||
        Publication::rebind(original, stage_proof, "original") != identity(observed) ||
        text(stage_proof, "steamID") != std::to_string(request.steam_id) ||
        text(stage_proof, "fingerprint") != request.expected_fingerprint ||
        text(stage_proof, "previousFingerprint") != request.previous_fingerprint)
        reject(RS_ERR_IO, "steam_content_stage_conflict");

    disk_space(stage, files, previous ? &*previous : nullptr, old_tree, request.reserved_bytes, cancel);
    const auto network = write_files(stage_path, stage, original, files, previous ? &*previous : nullptr,
                                     old_tree, authorized, progress, cancel);
    if (previous) copy_extras(original, stage, old_tree, *previous, files, cancel);
    const auto total = total_bytes(files);
    if (progress) progress({"verifying", total, total, network});
    const auto result = verify_files(stage_path, stage, files, authorized, {}, cancel);
    if (!result.complete()) reject(RS_ERR_CLOUD_INTEGRITY, "integrity_error");
    const auto launch = resolve_launch(stage_path, request.target, stage, files, plan, true, cancel);
    const auto staged_tree = inventory(stage_path, stage);
    verify_stage_names(staged_tree, files, previous ? &*previous : nullptr, old_tree);
    auto output = completion(request, stage, plan, result.result(), launch);
    output["networkBytesReceived"] = network;
    if (output.dump().size() > max_result) reject(RS_ERR_PROTOCOL, "steam_content_result_too_large");
    const auto index = export_index(files), digest = sha256(index);
    atomic_file(state, "index-" + digest + ".json", index, max_index);
    const auto publishing = make_receipt(request, output, digest, launch);
    const JSON journal = {{"original", identity(observed)}, {"replacement", identity(file_stat(stage))},
        {"parent", identity(file_stat(parent))}, {"receipt", publishing}, {"previousFingerprint", request.previous_fingerprint},
        {"volumeUUID", volume_uuid(parent)},
        {"originalSeal", tree_seal(old_tree)}, {"replacementSeal", tree_seal(staged_tree)},
        {"method", rename_mode == RenameMode::swap ? "swap" : "exclusive"}};
    const Publication transaction(request, parent, journal);
    sync(stage);
    sync(parent);
    if (transaction.location() != Place::initial ||
        !unmodified(old_tree, inventory(request.target, directory(request.target))) ||
        !unmodified(staged_tree, inventory(stage_path, directory(stage_path))))
        reject(RS_ERR_IO, "steam_content_file_changed");
    checkpoint(authorized, cancel);
    atomic_file(state, "publishing.json", journal.dump());
    try {
        if (!unmodified(old_tree, inventory(request.target, directory(request.target))) ||
            !unmodified(staged_tree, inventory(stage_path, directory(stage_path))))
            reject(RS_ERR_IO, "steam_content_file_changed");
        if (progress) progress({"publishing", total, total, network});
        checkpoint(authorized, cancel);
        transaction.commit(rename_mode);
    } catch (...) {
        // Keep the journal only when a rename remains to be reconciled.
        if (transaction.location() == Place::initial) clear_journal(state);
        throw;
    }
    return {RS_OK, {}, finish_publication(request, state, publishing).dump()};
}

#endif // __APPLE__

} // namespace

InstallDepotPayload::~InstallDepotPayload() { OPENSSL_cleanse(depot_key.data(), depot_key.size()); }

std::optional<ContentInstallResult> ContentInstall::recover(
    const ContentInstallRequest& request, const Authorized& still_authorized, std::atomic<bool>& cancelled) {
#if defined(__APPLE__)
    try {
        if (!still_authorized) return ContentInstallResult{RS_ERR_INVALID_ARG, "steam_content_session_required", {}};
        checkpoint(still_authorized, cancelled);
        if (auto local = recover_or_resolve(request, still_authorized, cancelled))
            return ContentInstallResult{RS_OK, {}, local->dump()};
        return std::nullopt;
    } catch (const Failure& error) {
        return ContentInstallResult{error.code, error.detail, {}};
    } catch (const JSON::exception&) {
        return ContentInstallResult{RS_ERR_PROTOCOL, "steam_content_receipt_invalid", {}};
    } catch (const fs::filesystem_error&) {
        return ContentInstallResult{RS_ERR_IO, "local_io", {}};
    }
#else
    (void)request;
    (void)still_authorized;
    (void)cancelled;
    return ContentInstallResult{RS_ERR_NOT_IMPLEMENTED, "steam_content_requires_apple_host", {}};
#endif
}

ContentInstallResult ContentInstall::run(
    const ContentInstallRequest& request, const InstallPlanModel& verified_plan, const LoadDepot& load_depot,
    const Authorized& still_authorized, const Delivery& progress, std::atomic<bool>& cancelled) {
#if defined(__APPLE__)
    try {
        if (auto local = recover(request, still_authorized, cancelled)) return *local;
        if (!load_depot) return {RS_ERR_INVALID_ARG, "steam_content_source_required", {}};
        return execute(request, verified_plan, load_depot, still_authorized, progress, cancelled);
    } catch (const Failure& error) {
        return {error.code, error.detail, {}};
    } catch (const JSON::exception&) {
        return {RS_ERR_PROTOCOL, "steam_content_receipt_invalid", {}};
    } catch (const fs::filesystem_error&) {
        return {RS_ERR_IO, "local_io", {}};
    }
#else
    (void)request;
    (void)verified_plan;
    (void)load_depot;
    (void)still_authorized;
    (void)progress;
    (void)cancelled;
    return {RS_ERR_NOT_IMPLEMENTED, "steam_content_requires_apple_host", {}};
#endif
}

} // namespace readysteam::content
