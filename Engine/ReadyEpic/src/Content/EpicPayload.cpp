// SPDX-License-Identifier: GPL-3.0-only
// Service and BuildPatch interoperability reference: Legendary 0.20.43, GPL-3.0.
#include "EpicPayload.hpp"
#include "EpicContent.hpp"
#include "BuildPatch.hpp"

#include <algorithm>
#include <atomic>
#include <memory>
#include <optional>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <future>
#include <thread>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <limits>
#include <list>
#include <map>
#include <set>
#include <system_error>
#include <utility>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <sys/statvfs.h>
#include <unistd.h>

#ifdef __APPLE__
#include "../../../../SessionHost/InstallationLease.h"
#include <CommonCrypto/CommonDigest.h>
#include <copyfile.h>
#else
#include <openssl/evp.h>
#endif

namespace ready::epic {
namespace {
namespace fs = std::filesystem;
using namespace content;

constexpr std::string_view assetHost = "https://launcher-public-service-prod06.ol.epicgames.com";
constexpr std::string_view assetTicket = "https://launcher-public-service-prod.ak.epicgames.com/launcher/api/public/assets/v2/ticket";
constexpr std::string_view delivery = "https://artifact-delivery-service-public-prod.ol.epicgames.com/artifact-delivery/api/public/v1/delivery/account/";
constexpr std::string_view installRecord = "ready-epic-installed.json";
constexpr std::string_view pendingRecord = "ready-epic-pending.json";
constexpr std::size_t smallMetadata = 1024 * 1024;
constexpr std::uint64_t workspaceMargin = 128 * 1024 * 1024;
// The network count of a progress report while installed files are verified, before any transfer.
constexpr std::uint64_t verifyingProgress = ~std::uint64_t{0};
// The network count of the one report that gives the bytes an install will really transfer.
constexpr std::uint64_t plannedTransferProgress = ~std::uint64_t{0} - 1;

[[noreturn]] void reject(std::string code, std::string message) {
    throw Error(std::move(code), std::move(message));
}

const JSON& field(const JSON& value, std::string_view name) {
    static const JSON missing;
    if (!value.is_object()) return missing;
    const auto item = value.find(std::string(name));
    return item != value.end() ? *item : missing;
}

bool truth(const JSON& value, std::string_view name) { return field(value, name) == true; }

std::string required(const JSON& value, std::string_view name, std::size_t maximum = 1024) {
    auto text = stringField(value, name);
    if (text.empty() || text.size() > maximum ||
        std::any_of(text.begin(), text.end(), [](unsigned char ch) { return ch <= 0x1f || ch == 0x7f; }))
        reject("invalid_request", "Required Epic content identity is missing or malformed");
    return text;
}

std::string lowerASCII(std::string value) {
    for (auto& ch : value) if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
    return value;
}

struct Selection {
    std::string app, platform, nativePlatform, nameSpace, item, version;
};

Selection selectionFor(Session& session, const JSON& options) {
    Selection selection;
    selection.app = required(options, "gameID", 200);
    selection.platform = required(options, "platform", 7);
    if (selection.platform == "windows") selection.nativePlatform = "Windows";
    else if (selection.platform == "macOS") selection.nativePlatform = "Mac";
    else reject("invalid_platform", "Choose Windows or macOS for Epic content");
    if (!relativePath(selection.app) || selection.app.find('/') != selection.app.npos || selection.app == "1" ||
        truth(options, "includeDLC"))
        reject("invalid_game_id", "Only an entitled Epic base game can be installed");
    const auto& metadata = field(options, "metadata");
    const auto providedNamespace = stringField(metadata, "namespace");
    const auto providedItem = stringField(metadata, "catalogItemId");
    const auto expectedVersion = stringField(options, "buildVersion");
    const auto available = fetchAssets(session, selection.nativePlatform);
    bool found = false;
    for (const auto& asset : available) {
        if (stringField(asset, "appName") != selection.app) continue;
        const auto candidatePlatform = stringField(asset, "platform");
        if (!candidatePlatform.empty() && candidatePlatform != selection.nativePlatform) continue;
        const auto candidateNamespace = required(asset, "namespace");
        const auto candidateItem = required(asset, "catalogItemId");
        const auto candidateVersion = required(asset, "buildVersion");
        if (found && (selection.item != candidateItem || selection.nameSpace != candidateNamespace ||
                      selection.version != candidateVersion)) {
            reject("ambiguous_asset", "Epic returned conflicting assets for this edition");
        }
        selection.nameSpace = candidateNamespace;
        selection.item = candidateItem;
        selection.version = candidateVersion;
        found = true;
    }
    if (!found || selection.nameSpace == "ue" ||
        (!providedNamespace.empty() && providedNamespace != selection.nameSpace) ||
        (!providedItem.empty() && providedItem != selection.item))
        reject("not_authorized", "Epic did not confirm the selected title and edition");
    if (!expectedVersion.empty() && expectedVersion != selection.version)
        reject("epic_build_changed", "Epic changed the Live build; check for updates again");
    return selection;
}

bool validCDN(std::string_view url) {
    if (!url.starts_with("https://") || url.size() > 16000 ||
        url.find_first_of("\\#\r\n\t ") != url.npos) return false;
    const auto slash = url.find('/', 8);
    if (slash == url.npos || slash == 8) return false;
    const auto host = url.substr(8, slash - 8);
    if (!std::all_of(host.begin(), host.end(), [](unsigned char ch) {
            return (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '-' || ch == '.';
        })) return false;
    return host.ends_with(".epicgames.com") || host.ends_with(".epicgamescdn.com") ||
           host.ends_with(".akamaized.net") ||
           host.ends_with(".cloudfront.net") || host.ends_with(".fastly.net") ||
           host.ends_with(".fastly-edge.com");
}

// Epic supplies CDN-signed query components. Preserve the bytes of
// embedded '=' and '/' and already escaped sequences (Legendary 0.20.43,
// get_cdn_urls). Re-encoding changes the signed path. Reject separators
// that could inject a second key, fragments, controls and malformed escapes.
bool signedComponent(std::string_view text, bool key) {
    constexpr std::string_view hex = "0123456789abcdefABCDEF";
    if (text.empty() && key) return false;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const auto c = static_cast<unsigned char>(text[i]);
        if (c == '%') {
            if (i + 2 >= text.size() || hex.find(text[i + 1]) == hex.npos ||
                hex.find(text[i + 2]) == hex.npos) return false;
            i += 2;
        } else if (c <= 32 || c >= 127 || c == '&' || c == '#' || c == '\\' ||
                   (key && (c == '=' || c == '?'))) {
            return false;
        }
    }
    return true;
}

struct Artifact {
    Selection selection;
    std::string bytes;
    Manifest manifest;
    std::string digest;
    std::vector<std::string> bases;
    bool signedChunks = false;
    bool requiresOwnershipToken = false;
};

Artifact artifactFor(Session& session, const JSON& options) {
    Artifact artifact;
    artifact.selection = selectionFor(session, options);
    const auto& selected = artifact.selection;
    const auto url = std::string(assetHost) + "/launcher/api/public/assets/v2/platform/" + selected.nativePlatform +
        "/namespace/" + urlEncode(selected.nameSpace) + "/catalogItem/" + urlEncode(selected.item) +
        "/app/" + urlEncode(selected.app) + "/label/Live";
    auto reply = session.authenticatedJSON("GET", url);
    const auto& elements = field(reply, "elements");
    if (!elements.is_array() || elements.size() != 1)
        reject("manifest_unavailable", "Epic returned an ambiguous content artifact");
    const auto& element = elements.front();
    if (truth(element, "isPreloaded"))
        reject("manifest_unavailable", "The Epic Live build is still a preload");
    const auto elementApp = stringField(element, "appName");
    const auto elementVersion = stringField(element, "buildVersion");
    if ((!elementApp.empty() && elementApp != selected.app) ||
        (!elementVersion.empty() && elementVersion != selected.version))
        reject("epic_build_changed", "Epic changed the selected build manifest");
    const auto sha = lowerASCII(required(element, "hash", 40));
    if (sha.size() != 40 || sha.find_first_not_of("0123456789abcdef") != sha.npos)
        reject("manifest_unavailable", "Epic did not confirm the manifest hash");

    artifact.signedChunks = truth(element, "useSignedUrl");
    const auto& endpoints = field(element, "manifests");
    if (!endpoints.is_array() || endpoints.empty() || endpoints.size() > 32)
        reject("manifest_unavailable", "Epic did not provide a manifest transfer");
    for (const auto& endpoint : endpoints) {
        const auto uri = stringField(endpoint, "uri");
        if (!validCDN(uri)) continue;
        auto download = uri;
        const auto base = uri.substr(0, uri.rfind('/', uri.find('?')));
        const auto& query = field(endpoint, "queryParams");
        if (!query.is_null() && (!query.is_array() || query.size() > 64)) continue;
        bool valid = true;
        for (const auto& param : query) {
            const auto key = stringField(param, "name");
            const auto value = stringField(param, "value");
            if (!field(param, "value").is_string() || key.size() > 256 || value.size() > 8192 ||
                !signedComponent(key, true) || !signedComponent(value, false) ||
                download.size() + key.size() + value.size() + 2 > 16000) {
                valid = false;
                break;
            }
            download += (download.find('?') == download.npos ? '?' : '&') + key + "=" + value;
        }
        if (!valid) continue;
        if (std::find(artifact.bases.begin(), artifact.bases.end(), base) == artifact.bases.end())
            artifact.bases.push_back(base);
        if (!artifact.bytes.empty()) continue;
        HTTPResponse received{};
        try { received = session.trustedTransfer({"GET", download, {}, {}, manifestLimit}); }
        catch (const Error& error) {
            if (error.code == "cancelled") throw;
            continue;
        }
        if (received.status != 200) continue;
        if (hex(sha1(received.body)) != sha)
            reject("integrity_error", "Epic manifest did not match the authorized digest");
        artifact.bytes = std::move(received.body);
    }
    if (artifact.bytes.empty()) reject("manifest_unavailable", "Epic manifest could not be downloaded");
    artifact.digest = hex(sha256(artifact.bytes));
    const auto expectedDigest = stringField(options, "manifestSHA256");
    if (!expectedDigest.empty() && expectedDigest != artifact.digest)
        reject("epic_build_changed", "Epic changed the authorized manifest; create a new plan");
    artifact.manifest = parseManifest(artifact.bytes, selected.platform == "windows");
    if (selected.platform == "windows")
        std::replace(artifact.manifest.launchExecutable.begin(), artifact.manifest.launchExecutable.end(), '\\', '/');
    if (artifact.manifest.buildVersion != selected.version || artifact.manifest.files.empty() ||
        !relativePath(artifact.manifest.launchExecutable))
        reject("manifest_unavailable", "Epic manifest does not describe the selected executable build");
    const auto catalog = session.authenticatedJSON("GET",
        "https://catalog-public-service-prod06.ol.epicgames.com/catalog/api/shared/namespace/" +
        urlEncode(selected.nameSpace) + "/bulk/items?id=" + urlEncode(selected.item) +
        "&includeDLCDetails=true&includeMainGameDetails=true&country=US&locale=en");
    const auto& details = field(catalog, selected.item);
    if (!details.is_object() || (!field(details, "mainGameItem").is_null() &&
        !field(details, "mainGameItem").empty())) reject("not_authorized", "Epic did not confirm an installable base game");
    const auto& token = field(field(field(details, "customAttributes"), "OwnershipToken"), "value");
    artifact.requiresOwnershipToken = token == true || token == "true";
    return artifact;
}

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

using Stat = struct stat;

Stat fileStat(const FD& file) {
    Stat info{};
    if (!file || fstat(file.get(), &info))
        reject("local_io", "Could not read the Epic file identity");
    return info;
}

bool sameIdentity(const Stat& a, const Stat& b) {
    return a.st_dev == b.st_dev && a.st_ino == b.st_ino;
}

bool sameFile(const Stat& a, const Stat& b) {
#ifdef __APPLE__
    const bool times = a.st_mtimespec.tv_sec == b.st_mtimespec.tv_sec && a.st_mtimespec.tv_nsec == b.st_mtimespec.tv_nsec &&
                       a.st_ctimespec.tv_sec == b.st_ctimespec.tv_sec && a.st_ctimespec.tv_nsec == b.st_ctimespec.tv_nsec;
#else
    const bool times = a.st_mtim.tv_sec == b.st_mtim.tv_sec && a.st_mtim.tv_nsec == b.st_mtim.tv_nsec &&
                       a.st_ctim.tv_sec == b.st_ctim.tv_sec && a.st_ctim.tv_nsec == b.st_ctim.tv_nsec;
#endif
    return sameIdentity(a, b) && times && a.st_mode == b.st_mode && a.st_size == b.st_size && a.st_nlink == b.st_nlink;
}

FD directory(const fs::path& path) {
    std::error_code error;
    if (!path.is_absolute() || path == "/" || fs::canonical(path, error) != path || error)
        reject("unsafe_installation", "Epic content requires an existing canonical directory");
    FD file(open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (!file) reject("unsafe_installation", "Could not open the Epic installation directory");
    return file;
}

std::pair<FD, std::string> parentFile(const FD& root, std::string_view path, bool create) {
    if (!relativePath(path)) reject("unsafe_manifest", "Epic manifest contains an unsafe path");
    FD fd(dup(root.get()));
    if (!fd) reject("local_io", "Could not retain the Epic directory");
    for (;;) {
        const auto sep = path.find('/');
        auto leaf = std::string(path.substr(0, sep));
        if (sep == path.npos) return {std::move(fd), std::move(leaf)};
        if (create && mkdirat(fd.get(), leaf.c_str(), 0755) && errno != EEXIST)
            reject("local_io", "Could not create an Epic content directory");
        FD next(openat(fd.get(), leaf.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        if (!next) return {FD{}, std::string{}};
        fd = std::move(next);
        path.remove_prefix(sep + 1);
    }
}

FD regular(const FD& root, std::string_view path) {
    auto [parent, name] = parentFile(root, path, false);
    if (!parent) return FD{};
    FD file(openat(parent.get(), name.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
    if (file) {
        const auto info = fileStat(file);
        if (!S_ISREG(info.st_mode) || info.st_uid != geteuid() || info.st_nlink != 1) return FD{};
    }
    return file;
}

void writeAll(const FD& file, std::string_view bytes) {
    while (!bytes.empty()) {
        const auto count = write(file.get(), bytes.data(), bytes.size());
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) reject(errno == ENOSPC ? "disk_full" : "local_io", "Could not write Epic content");
        bytes.remove_prefix(static_cast<std::size_t>(count));
    }
}

void syncFile(const FD& fd) {
    if (fsync(fd.get())) reject("local_io", "Could not make Epic content durable");
}

std::string readSmall(const FD& root, std::string_view name, std::size_t limit) {
    const auto file = regular(root, name);
    if (!file) return {};
    const auto info = fileStat(file);
    if (info.st_size < 0 || static_cast<std::uint64_t>(info.st_size) > limit)
        reject("invalid_local_state", "Epic local metadata is too large");
    std::string bytes(static_cast<std::size_t>(info.st_size), '\0');
    for (std::size_t offset = 0; offset < bytes.size();) {
        const auto count = read(file.get(), bytes.data() + offset, bytes.size() - offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) reject("invalid_local_state", "Epic local metadata changed while reading");
        offset += static_cast<std::size_t>(count);
    }
    if (!sameFile(info, fileStat(file))) reject("invalid_local_state", "Epic local metadata changed while reading");
    return bytes;
}

struct FileDigests { SHA1 sha{}; SHA256 sha256{}; };

FileDigests fileDigests(Session& session, const FD& file, std::uint64_t size) {
    FileDigests result;
#ifdef __APPLE__
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    CC_SHA1_CTX first;
    CC_SHA256_CTX second;
    CC_SHA1_Init(&first);
    CC_SHA256_Init(&second);
#else
    const std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> first(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    const std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> second(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    if (!first || !second || !EVP_DigestInit_ex(first.get(), EVP_sha1(), nullptr) ||
        !EVP_DigestInit_ex(second.get(), EVP_sha256(), nullptr))
        reject("local_io", "Could not initialize Epic file verification");
#endif
    std::array<char, 128 * 1024> buffer{};
    const auto before = fileStat(file);
    for (std::uint64_t offset = 0; offset < size;) {
        session.checkCancelled();
        const auto capacity = std::min<std::uint64_t>(buffer.size(), size - offset);
        const auto count = pread(file.get(), buffer.data(), capacity, static_cast<off_t>(offset));
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) reject("integrity_error", "Epic content changed during verification");
#ifdef __APPLE__
        CC_SHA1_Update(&first, buffer.data(), static_cast<CC_LONG>(count));
        CC_SHA256_Update(&second, buffer.data(), static_cast<CC_LONG>(count));
#else
        if (!EVP_DigestUpdate(first.get(), buffer.data(), count) || !EVP_DigestUpdate(second.get(), buffer.data(), count))
            reject("integrity_error", "Epic content verification failed");
#endif
        offset += static_cast<std::uint64_t>(count);
    }
    if (!sameFile(before, fileStat(file))) reject("integrity_error", "Epic content changed during verification");
#ifdef __APPLE__
    CC_SHA1_Final(result.sha.data(), &first);
    CC_SHA256_Final(result.sha256.data(), &second);
#pragma clang diagnostic pop
#else
    if (!EVP_DigestFinal_ex(first.get(), result.sha.data(), nullptr) ||
        !EVP_DigestFinal_ex(second.get(), result.sha256.data(), nullptr))
        reject("integrity_error", "Epic content verification failed");
#endif
    return result;
}

FD verifiedFile(Session& session, const FD& root, const File& expected, FileDigests* digests = nullptr) {
    auto file = regular(root, expected.path);
    if (!file) return FD{};
    const auto info = fileStat(file);
    if (info.st_size < 0 || static_cast<std::uint64_t>(info.st_size) != expected.size) return FD{};
    const auto found = fileDigests(session, file, expected.size);
    if (found.sha != expected.sha || (expected.sha256 != SHA256{} && found.sha256 != expected.sha256) ||
        !sameFile(info, fileStat(file))) return FD{};
    if (digests) *digests = found;
    return file;
}

bool fileMatches(Session& session, const FD& root, const File& expected) {
    return static_cast<bool>(verifiedFile(session, root, expected));
}

std::uint64_t addBytes(std::uint64_t a, std::uint64_t b) {
    constexpr auto safeLimit = std::uint64_t{1} << 53;
    if (a > safeLimit || b > safeLimit - a) reject("invalid_buildpatch", "Epic file sizes exceed supported limits");
    return a + b;
}

struct Size { std::uint64_t installed{}, required{}, download{}; };

Size manifestSize(const Manifest& manifest) {
    Size counts{0, workspaceMargin, 0};
    std::set<Guid> chunks;
    std::set<std::string> paths;
    for (const auto& file : manifest.files) {
        if (!file.symlink.empty()) reject("unsafe_manifest", "An Epic manifest contains a symbolic link");
        if (!paths.insert(lowerASCII(file.path)).second)
            reject("unsafe_manifest", "Epic manifest paths conflict on case-insensitive storage");
        counts.installed = addBytes(counts.installed, file.size);
        counts.required = addBytes(counts.required, ((file.size + 65535) / 65536 + 2) * 65536);
        for (const auto& part : file.parts) chunks.insert(part.guid);
    }
    for (const auto& guid : chunks) counts.download = addBytes(counts.download, manifest.chunks.at(guid).downloadSize);
    return counts;
}

void diskSpace(const FD& root, std::uint64_t required) {
    struct statvfs space{};
    if (fstatvfs(root.get(), &space) || !space.f_frsize ||
        required / space.f_frsize > space.f_bavail)
        reject("disk_full", "There is insufficient free space to stage the Epic content");
}

class ChunkOrder {
public:
    bool miss(const Chunk& chunk) {
        if (const auto found = index_.find(chunk.guid); found != index_.end()) {
            recent_.splice(recent_.begin(), recent_, found->second);
            return false;
        }
        while (!recent_.empty() && size_ + chunk.windowSize > chunkLimit) {
            size_ -= recent_.back().second;
            index_.erase(recent_.back().first);
            recent_.pop_back();
        }
        recent_.emplace_front(chunk.guid, chunk.windowSize);
        index_.emplace(chunk.guid, recent_.begin());
        size_ += chunk.windowSize;
        return true;
    }

private:
    std::list<std::pair<Guid, std::uint32_t>> recent_;
    std::map<Guid, decltype(recent_)::iterator> index_;
    std::size_t size_ = 0;
};

struct DownloadedChunk {
    std::string bytes;
    std::uint64_t network = 0;
};

class ChunkWorkers {
public:
    explicit ChunkWorkers(std::size_t capacity) {
        try {
            for (std::size_t i = 0; i < capacity; ++i) workers_.emplace_back([this] { work(); });
        } catch (...) {
            stop();
            throw;
        }
    }

    ~ChunkWorkers() { stop(); }

    template<class Callable>
    std::future<DownloadedChunk> submit(Callable function) {
        std::packaged_task<DownloadedChunk()> task(std::move(function));
        auto result = task.get_future();
        {
            std::lock_guard lock(mutex_);
            waiting_.push_back(std::move(task));
        }
        ready_.notify_one();
        return result;
    }

    bool stopped() const { return stopping_.load(); }

private:
    void stop() {
        stopping_.store(true);
        {
            std::lock_guard lock(mutex_);
            waiting_.clear();
        }
        ready_.notify_all();
        workers_.clear();
    }

    void work() {
        for (;;) {
            std::packaged_task<DownloadedChunk()> task;
            {
                std::unique_lock lock(mutex_);
                ready_.wait(lock, [this] { return stopped() || !waiting_.empty(); });
                if (stopped()) return;
                task = std::move(waiting_.front());
                waiting_.pop_front();
            }
            task();
        }
    }

    std::atomic<bool> stopping_{false};
    std::mutex mutex_;
    std::condition_variable ready_;
    std::deque<std::packaged_task<DownloadedChunk()>> waiting_;
    std::vector<std::jthread> workers_;
};

class Transfers {
public:
    Transfers(Session& session, const Artifact& artifact, std::vector<Guid> order, std::size_t workers)
        : session_(session), artifact_(artifact), order_(std::move(order)), concurrency_(workers),
          pool_(std::min(concurrency_, order_.size())) {
        fill();
    }

    const std::string& chunk(const Guid& guid) {
        for (auto it = cache_.begin(); it != cache_.end(); ++it) {
            if (it->first == guid) {
                cache_.splice(cache_.begin(), cache_, it);
                return cache_.front().second;
            }
        }
        session_.checkCancelled();
        if (pending_.empty() || pending_.front().guid != guid)
            reject("integrity_error", "The Epic chunk order changed during staging");
        auto head = std::move(pending_.front());
        pending_.pop_front();
        const auto& expected = artifact_.manifest.chunks.at(guid);
        DownloadedChunk result;
        try {
            result = head.result.get();
        } catch (const Error& error) {
            if (error.code != "epic_cdn_signature_expired") throw;
            ticket_.clear();
            signed_.clear();
            const auto path = expected.path(artifact_.manifest.feature);
            sign({path});
            result = enqueue(expected, takeSignature(path)).get();
        }
        inFlightBytes_ -= head.bytes;
        network_ = addBytes(network_, result.network);
        while (!cache_.empty() && size_ + result.bytes.size() > chunkLimit) {
            size_ -= cache_.back().second.size();
            cache_.pop_back();
        }
        size_ += result.bytes.size();
        cache_.emplace_front(guid, std::move(result.bytes));
        fill();
        return cache_.front().second;
    }

    std::uint64_t network() const { return network_; }

private:
    struct Pending {
        Guid guid;
        std::size_t bytes;
        std::future<DownloadedChunk> result;
    };

    std::future<DownloadedChunk> enqueue(const Chunk& expected, std::string url) {
        return pool_.submit([this, &expected, url = std::move(url)] {
            if (artifact_.signedChunks) {
                auto response = get(expected, url);
                if (response.status == 401 || response.status == 403)
                    reject("epic_cdn_signature_expired", "The Epic CDN chunk signature expired");
                if (response.status == 200) return decode(expected, response.body);
            } else {
                const auto path = expected.path(artifact_.manifest.feature);
                for (const auto& base : artifact_.bases) {
                    HTTPResponse response{};
                    try { response = get(expected, base + "/" + path); }
                    catch (const Error& error) {
                        if (error.code == "cancelled") throw;
                        continue;
                    }
                    if (response.status == 200) return decode(expected, response.body);
                }
            }
            reject("network_error", "Epic could not deliver an authenticated content chunk");
        });
    }

    HTTPResponse get(const Chunk& expected, const std::string& url) const {
        // Retry only transient, idempotent reads in this worker. A single
        // failed chunk should not restart a multi-gigabyte file. The caller
        // handles ticket renewal. Do not retry policy or integrity errors.
        for (unsigned attempt = 0; ; ++attempt) {
            session_.checkCancelled();
            if (pool_.stopped()) reject("cancelled", "Epic transfer stopped");
            try {
                auto reply = session_.trustedTransfer({"GET", url, {}, {}, static_cast<std::size_t>(expected.downloadSize),
                    [this] { return pool_.stopped(); }, true});
                if (attempt >= 2 || (reply.status != 408 && reply.status != 502 &&
                                     reply.status != 503 && reply.status != 504)) return reply;
            } catch (const Error& error) {
                if (attempt >= 2 || error.code != "network_error") throw;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(200u << attempt));
        }
    }

    DownloadedChunk decode(const Chunk& expected, const std::string& wire) const {
        session_.checkCancelled();
        return {parseChunk(wire, expected), wire.size()};
    }

    std::string takeSignature(const std::string& path) {
        auto signedURL = signed_.extract(path);
        if (signedURL.empty()) reject("not_authorized", "Epic did not sign the selected content chunk");
        return std::move(signedURL.mapped());
    }

    void fill() {
        constexpr std::size_t prefetchBytes = 128 * 1024 * 1024;
        while (pending_.size() < concurrency_ && next_ < order_.size()) {
            session_.checkCancelled();
            const auto& expected = artifact_.manifest.chunks.at(order_[next_]);
            const auto bytes = static_cast<std::size_t>(expected.downloadSize) + expected.windowSize;
            if (inFlightBytes_ + bytes > prefetchBytes) break;
            std::string url;
            if (artifact_.signedChunks) {
                const auto key = expected.path(artifact_.manifest.feature);
                if (!signed_.contains(key)) {
                    std::vector<std::string> paths;
                    std::set<std::string> included;
                    for (auto i = next_; i < order_.size() && paths.size() < 50 && i < next_ + 100; ++i) {
                        const auto path = artifact_.manifest.chunks.at(order_[i]).path(artifact_.manifest.feature);
                        if (!signed_.contains(path) && included.insert(path).second) paths.push_back(path);
                    }
                    sign(paths);
                }
                url = takeSignature(key);
            }
            pending_.push_back({expected.guid, bytes, enqueue(expected, std::move(url))});
            inFlightBytes_ += bytes;
            ++next_;
        }
    }

    void sign(const std::vector<std::string>& paths) {
        const Headers jsonHeader{{"Content-Type", "application/json"}};
        if (ticket_.empty() || std::chrono::steady_clock::now() >= ticketExpiry_) {
            const auto& a = artifact_.selection;
            const JSON selection = {{"catalogItemId", a.item}, {"buildVersion", a.version}, {"appName", a.app},
                                    {"namespace", a.nameSpace}, {"label", "Live"}, {"platform", a.nativePlatform}};
            auto response = session_.authenticatedJSON("POST", std::string(assetTicket), jsonHeader, selection.dump());
            ticket_ = required(response, "signedTicket", 16000);
            ticketExpiry_ = std::chrono::steady_clock::now() + std::chrono::minutes(4);
            signed_.clear();
        }
        const JSON form = {{"signedTicket", ticket_}, {"chunkIds", paths}, {"deltaId", ""}, {"clientMetrics", JSON::object()}};
        const auto response = session_.authenticatedJSON("POST", std::string(delivery) + urlEncode(session_.accountID()) +
                                                         "/downloadurls", jsonHeader, form.dump());
        for (const auto& key : paths) {
            auto url = stringField(response, key);
            if (validCDN(url)) signed_.try_emplace(key, std::move(url));
        }
    }

    Session& session_;
    const Artifact& artifact_;
    const std::vector<Guid> order_;
    const std::size_t concurrency_;
    std::list<std::pair<Guid, std::string>> cache_;
    std::deque<Pending> pending_;
    std::size_t next_ = 0, size_ = 0, inFlightBytes_ = 0;
    std::uint64_t network_ = 0;
    std::string ticket_;
    std::chrono::steady_clock::time_point ticketExpiry_;
    std::map<std::string, std::string> signed_;
    ChunkWorkers pool_;
};

std::string architecture(const FD& file, std::string_view platform, bool requireProgram = false) {
    std::array<unsigned char, 64> header{};
    if (pread(file.get(), header.data(), header.size(), 0) != header.size()) return "unknown";
    if (platform == "windows") {
        if (header[0] != 'M' || header[1] != 'Z') return "unknown";
        std::uint32_t offset = 0;
        for (unsigned i = 0; i < 4; ++i) offset |= std::uint32_t(header[60 + i]) << (8 * i);
        std::array<unsigned char, 26> pe{};
        const auto size = requireProgram ? pe.size() : 6u;
        if (offset > smallMetadata || pread(file.get(), pe.data(), size, offset) != static_cast<ssize_t>(size) ||
            pe[0] != 'P' || pe[1] != 'E' || pe[2] || pe[3]) return "unknown";
        const unsigned machine = pe[4] | (unsigned(pe[5]) << 8);
        if (requireProgram) {
            const unsigned flags = pe[22] | (unsigned(pe[23]) << 8);
            const unsigned format = pe[24] | (unsigned(pe[25]) << 8);
            if (offset < sizeof(header) || (flags & 0x2002) != 0x0002 ||
                format != (machine == 0x8664 ? 0x20b : 0x10b)) return "unknown";
        }
        return machine == 0x8664 ? "x86_64" : machine == 0x14c ? "x86" : "unknown";
    }
    if (header[0] == 0xcf && header[1] == 0xfa && header[2] == 0xed && header[3] == 0xfe && header[7] == 1) {
        if (header[4] == 7) return "x86_64";
        if (header[4] == 12) return "arm64";
    }
    if (header[0] == 0xca && header[1] == 0xfe && header[2] == 0xba && (header[3] == 0xbe || header[3] == 0xbf))
        return "universal";
    return "unknown";
}

std::vector<std::string> arguments(std::string_view raw) {
    std::vector<std::string> result;
    std::string word;
    bool quoted = false;
    bool started = false;
    for (std::size_t i = 0; i < raw.size();) {
        auto ch = raw[i];
        if (!quoted && (ch == ' ' || ch == '\t')) {
            if (started) result.push_back(std::exchange(word, {}));
            started = false;
            ++i;
            continue;
        }
        started = true;
        std::size_t slashes = 0;
        while (i < raw.size() && raw[i] == '\\') { ++slashes; ++i; }
        if (i < raw.size() && raw[i] == '"') {
            word.append(slashes / 2, '\\');
            if (slashes % 2) word += '"';
            else quoted = !quoted;
            ++i;
        } else {
            word.append(slashes, '\\');
            if (i < raw.size() && (quoted || (raw[i] != ' ' && raw[i] != '\t'))) word += raw[i++];
        }
    }
    if (started) result.push_back(std::move(word));
    return result;
}

std::string manifestLauncher(const Manifest& manifest) {
    const auto exact = std::find_if(manifest.files.begin(), manifest.files.end(), [&](const auto& file) {
        return file.path == manifest.launchExecutable;
    });
    if (exact != manifest.files.end()) return exact->path;
    if (manifest.launchExecutable.ends_with(".app")) {
        const auto root = fs::path(manifest.launchExecutable);
        const auto executable = (root / "Contents" / "MacOS" / root.stem()).generic_string();
        const auto entry = std::find_if(manifest.files.begin(), manifest.files.end(), [&](const auto& file) {
            return file.path == executable && (file.flags & 4);
        });
        if (entry != manifest.files.end()) return executable;
    }
    reject("launch_metadata_unresolved", "The Epic manifest did not identify a launch executable");
}

JSON resolvedLaunch(Session& session, const Manifest& manifest, const Selection& selection,
                    const FD& verified, const fs::path& destination, std::string id) {
    const auto launcher = manifestLauncher(manifest);
    const auto file = regular(verified, launcher);
    if (!file) reject("launch_metadata_unresolved", "The Epic launch executable is missing");
    const auto arch = architecture(file, selection.platform);
    if (arch == "unknown") reject("launch_metadata_unresolved", "The Epic launcher architecture could not be verified");
    const auto executable = destination / launcher;
    const auto digests = fileDigests(session, file, fileStat(file).st_size);
    JSON report = {{"providers", JSON::array()}, {"scanComplete", true}, {"protectedBootstrap", false}};
    if (selection.platform == "windows") {
        const auto protectedName = [](std::string_view name) {
            return name == "start_protected_game.exe" || name.ends_with("_eac.exe") ||
                   name.ends_with("-eac.exe") || name.ends_with("_eac_eos.exe");
        };
        const std::set<std::string_view> eacInstallers = {"easyanticheat_eos_setup.exe", "easyanticheat_setup.exe",
                                                        "easyanticheat_eos.exe"};
        std::map<fs::path, int> protectedByFolder;
        std::set<fs::path> linuxLibraries, windowsLibraries;
        bool eac = false;
        bool battleye = false;
        for (const auto& entry : manifest.files) {
            const auto path = fs::path(lowerASCII(entry.path));
            const auto name = path.filename().generic_string();
            for (const auto& component : path.parent_path()) {
                if (component == "easyanticheat" || component == "easyanticheat_eos") eac = true;
                if (component == "battleye") battleye = true;
            }
            if (name.starts_with("easyanticheat") || (protectedName(name) && name != "start_protected_game.exe"))
                eac = true;
            if (name == "beservice.exe" || name == "beservice_x64.exe" || name == "belauncher.exe" ||
                name == "beclient_x64.dll") battleye = true;
            if (protectedName(name)) ++protectedByFolder[path.parent_path()];
            if (name == "easyanticheat_x64.so") linuxLibraries.insert(path.parent_path());
            if (name == "easyanticheat_x64.dll") windowsLibraries.insert(path.parent_path());
        }
        const bool linuxPair = std::any_of(linuxLibraries.begin(), linuxLibraries.end(),
            [&](const auto& path) { return windowsLibraries.contains(path); });
        if (eac) report["providers"].push_back("easyAntiCheat");
        if (battleye) report["providers"].push_back("battlEye");
        report["protectedBootstrap"] = !protectedByFolder.empty();
        const auto declared = fs::path(lowerASCII(launcher));
        const auto name = declared.filename().generic_string();
        const auto localBootstrap = protectedByFolder.find(declared.parent_path());
        const bool chooser = name == "launcher.exe" && localBootstrap != protectedByFolder.end() &&
                             localBootstrap->second == 1;
        const bool protectedLauncher = protectedName(name);
        if (arch == "x86_64" && eac && !eacInstallers.contains(name) &&
            (protectedLauncher || (!battleye && (chooser || (protectedByFolder.empty() && linuxPair))))) {
            report["linuxX64Launcher"] = launcher;
            report["linuxX64LauncherSHA256"] = hex(digests.sha256);
        }
    }
    const auto exePath = executable.generic_string();
    const auto cwd = selection.platform == "windows" ? executable.parent_path() : destination;
    JSON variant = {{"id", id.empty() ? selection.platform : std::move(id)}, {"platform", selection.platform},
                    {"architecture", arch}, {"executable", exePath}, {"workingDirectory", cwd.generic_string()},
                    {"installationRoot", destination.generic_string()}, {"arguments", arguments(manifest.launchCommand)},
                    {"installed", true}, {"verification", "Manifest Epic verificato"}, {"antiCheat", report}};
    return {{"installedVariant", variant}, {"launcherSHA256", hex(digests.sha256)}, {"launcher", launcher}};
}

std::string uuid(const JSON& value, std::string_view key) {
    auto id = lowerASCII(required(value, key, 36));
    if (id.size() != 36) reject("invalid_request", "Expected an Epic profile or job UUID");
    for (std::size_t i = 0; i < id.size(); ++i) {
        const auto expectedDash = i == 8 || i == 13 || i == 18 || i == 23;
        if (expectedDash ? id[i] != '-' : std::string_view("0123456789abcdef").find(id[i]) == id.npos)
            reject("invalid_request", "Expected an Epic profile or job UUID");
    }
    return id;
}

class InstallationLease {
public:
    InstallationLease(const fs::path& target, const fs::path& root, bool write) {
#ifdef __APPLE__
        const auto acquire = write ? ready_installation_write_lease : ready_installation_read_lease;
        const auto code = acquire(target.c_str(), (root / "InstallLocks").c_str(), &files_, &count_);
        if (code) reject(code == 73 ? "installation_busy" : "unsafe_installation",
                         "The Epic installation is busy or could not be leased");
#else
        (void)target;
        (void)root;
        (void)write;
        reject("unavailable_platform", "Native Epic installation leases require the Ready host");
#endif
    }
    ~InstallationLease() {
        for (std::size_t index = 0; index < count_; ++index) close(files_[index]);
        free(files_);
    }
    InstallationLease(const InstallationLease&) = delete;
    InstallationLease& operator=(const InstallationLease&) = delete;
private:
    int* files_ = nullptr;
    std::size_t count_ = 0;
};

fs::path gameCache(const fs::path& root, const JSON& options, const Selection& app, bool create = true) {
    const auto key = hex(sha256(app.app));
    auto base = root;
    for (const auto& step : {std::string("Profiles"), uuid(options, "profileID"), std::string("Stores"),
                             std::string("epic"), std::string("Games"), key, app.platform}) {
        base /= step;
        if (create && mkdir(base.c_str(), 0700) && errno != EEXIST)
            reject("local_io", "Could not create private Epic installation state");
        const auto fd = directory(base);
        const auto info = fileStat(fd);
        if (info.st_uid != geteuid() || (info.st_mode & 0077))
            reject("unsafe_state_path", "Epic installation metadata is not private");
    }
    return base;
}

JSON readJSON(const FD& root, std::string_view name) {
    const auto text = readSmall(root, name, smallMetadata);
    return text.empty() ? JSON{} : parseJSON(text);
}

void atomicFile(const FD& root, std::string_view name, std::string_view bytes) {
    static std::atomic_uint sequence{};
    const auto stage = ".ready-write-" + std::to_string(getpid()) + "-" + std::to_string(++sequence);
    const auto output = FD(openat(root.get(), stage.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
    if (!output) reject("local_io", "Could not stage private Epic metadata");
    try {
        writeAll(output, bytes);
        syncFile(output);
        if (renameat(root.get(), stage.c_str(), root.get(), std::string(name).c_str()))
            reject("local_io", "Could not publish private Epic metadata");
        syncFile(root);
    } catch (...) {
        unlinkat(root.get(), stage.c_str(), 0);
        throw;
    }
}

std::string manifestFile(std::string_view digest) {
    if (digest.size() != 64 || digest.find_first_not_of("0123456789abcdef") != digest.npos)
        reject("invalid_local_state", "The Epic installation manifest reference is invalid");
    return "ready-manifest-" + std::string(digest);
}

const File* prerequisiteFile(const Manifest& manifest) {
    auto path = manifest.prerequisite.path;
    std::replace(path.begin(), path.end(), '\\', '/');
    if (!relativePath(path)) return nullptr;
    const auto file = std::find_if(manifest.files.begin(), manifest.files.end(), [&](const File& entry) {
        return entry.path == path && entry.symlink.empty() && entry.size && entry.sha != SHA1{};
    });
    return file == manifest.files.end() ? nullptr : &*file;
}

JSON declaredPrerequisite(const Manifest& manifest) {
    const auto& prereq = manifest.prerequisite;
    if (prereq.path.empty() && prereq.ids.empty()) return nullptr;
    JSON result = {{"ids", prereq.ids}, {"name", prereq.name}, {"path", prereq.path},
                   {"arguments", prereq.arguments}};
    if (const auto* file = prerequisiteFile(manifest)) {
        result["file"] = {{"path", file->path}, {"size", file->size}, {"sha1", hex(file->sha)}};
        if (file->sha256 != SHA256{}) result["file"]["sha256"] = hex(file->sha256);
    }
    return result;
}

JSON installationRecord(Session& session, const Artifact& artifact, const fs::path& target,
                        const JSON& result) {
    return {{"schema", 1}, {"app_name", artifact.selection.app}, {"platform", artifact.selection.nativePlatform},
            {"namespace", artifact.selection.nameSpace}, {"catalogItemId", artifact.selection.item},
            {"install_path", target.generic_string()}, {"requires_ot", artifact.requiresOwnershipToken},
            {"buildVersion", artifact.selection.version}, {"manifestSHA256", artifact.digest},
            {"accountDigest", hex(sha256(session.accountID()))}, {"executable", result.at("launcher")},
            {"launch_parameters", artifact.manifest.launchCommand}, {"needs_verification", false},
            {"declaredPrerequisite", declaredPrerequisite(artifact.manifest)},
            {"launcherSHA256", result.at("launcherSHA256")}};
}

bool recordMatches(const JSON& receipt, const Selection& app, const fs::path& path) {
    return stringField(receipt, "app_name") == app.app && stringField(receipt, "platform") == app.nativePlatform &&
           stringField(receipt, "install_path") == path.generic_string() && field(receipt, "needs_verification") == false;
}

std::vector<std::string> legacyManifestNames(const Selection& app, std::string_view version) {
    std::vector<std::string> names{app.app + "_" + app.nativePlatform + "_" + std::string(version),
                                   app.app + "_" + std::string(version)};
    for (auto& name : names) {
        std::erase_if(name, [](char c) { return std::string_view("<>:\"/\\|?*").find(c) != std::string_view::npos; });
        name += ".manifest";
    }
    return names;
}

Manifest oldManifest(const FD& cache, const Selection& app, const fs::path& target, std::string_view oldVersion) {
    const auto record = readJSON(cache, installRecord);
    std::string bytes;
    if (recordMatches(record, app, target) && stringField(record, "buildVersion") == oldVersion &&
        stringField(record, "namespace") == app.nameSpace && stringField(record, "catalogItemId") == app.item) {
        const auto digest = stringField(record, "manifestSHA256");
        bytes = readSmall(cache, manifestFile(digest), manifestLimit);
        if (bytes.empty() || hex(sha256(bytes)) != digest)
            reject("epic_baseline_unavailable", "The previous Epic manifest failed integrity checks");
    } else if (record.is_null()) {
        const auto legendary = readJSON(cache, "installed.json");
        const auto& original = field(legendary, app.app);
        if (!recordMatches(original, app, target) || stringField(original, "version") != oldVersion ||
            truth(original, "is_dlc"))
            reject("epic_baseline_unavailable", "No confirmed Epic installation baseline exists for this profile");
        for (const auto& name : legacyManifestNames(app, oldVersion)) {
            bytes = readSmall(cache, "manifests/" + name, manifestLimit);
            if (!bytes.empty()) break;
        }
    }
    if (bytes.empty()) reject("epic_baseline_unavailable", "No verified manifest for this installed Epic build is available");
    auto previous = parseManifest(bytes, app.platform == "windows");
    if (app.platform == "windows")
        std::replace(previous.launchExecutable.begin(), previous.launchExecutable.end(), '\\', '/');
    if (previous.buildVersion != oldVersion || previous.files.empty())
        reject("epic_baseline_unavailable", "The cached manifest describes a different Epic build");
    manifestSize(previous);
    return previous;
}

using Tree = std::map<std::string, Stat>;

Tree inventory(const fs::path& root, const FD& fd) {
    Tree result;
    result.emplace(".", fileStat(fd));
    const auto& rootInfo = result.begin()->second;
    for (const auto& entry : fs::recursive_directory_iterator(root)) {
        const auto relative = entry.path().lexically_relative(root).generic_string();
        Stat info{};
        if (!relativePath(relative) || lstat(entry.path().c_str(), &info) || info.st_dev != rootInfo.st_dev ||
            info.st_uid != geteuid() || (!S_ISDIR(info.st_mode) && (!S_ISREG(info.st_mode) || info.st_nlink != 1)) ||
            result.size() >= 400000)
            reject("unsafe_installation", "Epic update cannot preserve this installation tree safely");
        result.emplace(relative, info);
    }
    return result;
}

bool sameTree(const Tree& left, const Tree& right) {
    if (left.size() != right.size()) return false;
    return std::equal(left.begin(), left.end(), right.begin(), [](const auto& a, const auto& b) {
        return a.first == b.first && sameFile(a.second, b.second);
    });
}

// Recovery is available only when known historical manifest paths are absent.
// An empty file, unreadable file or alias at either supported path counts as
// existing history and must never turn a failed verification into recovery.
bool hasEntry(const FD& parent, std::string_view name) {
    Stat info{};
    if (fstatat(parent.get(), std::string(name).c_str(), &info, AT_SYMLINK_NOFOLLOW) == 0) return true;
    if (errno == ENOENT) return false;
    reject("epic_recovery_history_present", "The historical Epic manifest state could not be established");
}

JSON classicPin(const fs::path& root, const fs::path& target, const Selection& app,
                std::string_view executable, std::string_view digest) {
    const auto storage = directory(root / "Storage");
    const auto data = readSmall(storage, "libraries.json", 16 * 1024 * 1024);
    if (data.empty()) reject("epic_recovery_unverified_launcher", "No Ready installation record exists for recovery");
    const auto registry = parseJSON(data);
    const auto& libraries = field(registry, "libraries");
    const auto& installs = field(registry, "installations");
    if (field(registry, "schema") != 1 || stringField(registry, "kind") != "ready-game-storage-v1" ||
        !libraries.is_array() || !installs.is_array())
        reject("epic_recovery_unverified_launcher", "The Ready installation registry is invalid");

    JSON result;
    for (const auto& installation : installs) {
        if (stringField(installation, "store") != "epic" || stringField(installation, "gameID") != app.app ||
            stringField(installation, "platform") != app.platform || stringField(installation, "state") != "installed")
            continue;
        const auto relative = stringField(installation, "relativePath");
        if (!relativePath(relative)) continue;
        const auto id = stringField(installation, "libraryID");
        for (const auto& library : libraries) {
            if (id.empty() || stringField(library, "id") != id || truth(library, "isRemoved")) continue;
            const auto libraryRoot = fs::path(stringField(library, "rootPath"));
            if (libraryRoot / relative != target) continue;
            const auto& variant = field(installation, "launchVariant");
            const auto& scan = field(variant, "antiCheat");
            const auto launcher = target / executable;
            const auto& libraryInode = field(library, "rootFileID");
            if (!result.is_null() || !libraryInode.is_number_unsigned() ||
                static_cast<std::uint64_t>(fileStat(directory(libraryRoot)).st_ino) !=
                    libraryInode.get<std::uint64_t>() ||
                !truth(variant, "installed") || stringField(variant, "platform") != app.platform ||
                stringField(variant, "installationRoot") != target.generic_string() ||
                stringField(variant, "executable") != launcher.generic_string() ||
                !truth(scan, "scanComplete") || stringField(scan, "linuxX64Launcher") != executable ||
                stringField(scan, "linuxX64LauncherSHA256") != digest)
                reject("epic_recovery_unverified_launcher", "The existing Ready launcher pin does not match recovery");
            result = {{"installationID", required(installation, "id")}, {"libraryID", id},
                      {"variantID", required(variant, "id")}, {"relativePath", relative}};
        }
    }
    if (result.is_null())
        reject("epic_recovery_unverified_launcher", "No verified Ready launcher pin exists for this Epic edition");
    return result;
}

JSON verifyClassicRecovery(Session& session, const JSON& options, const Artifact& build,
                           const fs::path& root, const fs::path& target, const FD& original,
                           const FD& cache, std::string_view previousVersion) {
    const auto& requested = field(options, "classicRecovery");
    const auto launcher = required(requested, "launcherRelativePath", 4096);
    const auto sha = required(requested, "launcherSHA256", 64);
    if (previousVersion.empty() || previousVersion == build.selection.version ||
        !relativePath(launcher) || sha.size() != 64 || sha.find_first_not_of("0123456789abcdef") != sha.npos)
        reject("invalid_classic_recovery", "Classic recovery requires an older build and its verified launcher pin");
    if (hasEntry(cache, installRecord))
        reject("epic_recovery_history_present", "This installation already has native Epic history");
    const auto legacy = readJSON(cache, "installed.json");
    const auto& record = field(legacy, build.selection.app);
    auto recordedLauncher = stringField(record, "executable");
    if (build.selection.platform == "windows") std::replace(recordedLauncher.begin(), recordedLauncher.end(), '\\', '/');
    if (!recordMatches(record, build.selection, target) || stringField(record, "version") != previousVersion ||
        truth(record, "is_dlc") || recordedLauncher != launcher)
        reject("epic_recovery_unverified_launcher", "The Classic Epic registration does not match the selected edition");
    if (!stringField(record, "manifest_path").empty())
        reject("epic_recovery_history_present", "The Classic Epic registration references a historical manifest");
    const FD manifests(openat(cache.get(), "manifests", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (!manifests && errno != ENOENT)
        reject("epic_recovery_history_present", "The historical Epic manifest directory is not safely readable");
    if (manifests) {
        for (const auto& name : legacyManifestNames(build.selection, previousVersion))
            if (hasEntry(manifests, name))
                reject("epic_recovery_history_present", "A historical Epic manifest already exists for this build");
    }

    auto proof = classicPin(root, target, build.selection, launcher, sha);
    const auto pinned = regular(original, launcher);
    if (!pinned || architecture(pinned, build.selection.platform) != "x86_64")
        reject("epic_recovery_unverified_launcher", "The pinned Windows x64 Epic launcher is unavailable");
    const auto info = fileStat(pinned);
    if (info.st_size <= 0 || info.st_size > 512 * 1024 * 1024 ||
        hex(fileDigests(session, pinned, static_cast<std::uint64_t>(info.st_size)).sha256) != sha)
        reject("epic_recovery_unverified_launcher", "The existing Epic launcher does not match its stored digest");
    proof.update({{"profileID", uuid(options, "profileID")}, {"gameID", build.selection.app},
                  {"platform", build.selection.platform}, {"target", target.generic_string()},
                  {"previousVersion", previousVersion}, {"accountDigest", hex(sha256(session.accountID()))},
                  {"buildManifest", build.digest}, {"launcherRelativePath", launcher}, {"launcherSHA256", sha}});
    return proof;
}

std::string recoveryFingerprint(const JSON& proof, const Tree& tree, bool movingRoot = false) {
    auto snapshot = proof.dump() + "\n";
    for (const auto& [path, info] : tree) {
#ifdef __APPLE__
        const auto modified = info.st_mtimespec;
        const auto changed = info.st_ctimespec;
#else
        const auto modified = info.st_mtim;
        const auto changed = info.st_ctim;
#endif
        const bool movedDirectory = movingRoot && path == ".";
        snapshot += JSON::array({path, info.st_dev, info.st_ino, info.st_mode, info.st_nlink, info.st_uid,
            movedDirectory ? 0 : info.st_size, movedDirectory ? 0 : modified.tv_sec,
            movedDirectory ? 0 : modified.tv_nsec, movedDirectory ? 0 : changed.tv_sec,
            movedDirectory ? 0 : changed.tv_nsec}).dump();
        snapshot += '\n';
    }
    return hex(sha256(snapshot));
}

struct ClassicRecovery {
    JSON proof;
    std::string fingerprint;
    std::set<std::string_view> reusable;
    JSON differences = JSON::array();
    std::uint64_t different{}, missing{}, requiredChunks{}, requiredChunkBytes{}, estimatedDownload{};
    std::uint64_t reusedInstalled{}, reusedAllocated{}, reusedStaging{};
    std::uint64_t backupOnlyFiles{}, backupOnlyBytes{};

    JSON plan() const {
        return {{"launcherRelativePath", proof.at("launcherRelativePath")}, {"launcherSHA256", proof.at("launcherSHA256")},
                {"installationFingerprint", fingerprint}, {"matchedFiles", reusable.size()}, {"differentFiles", different},
                {"missingFiles", missing}, {"requiredChunks", requiredChunks}, {"requiredChunkBytes", requiredChunkBytes},
                {"reusedInstalledBytes", reusedInstalled}, {"reusedSourceAllocatedBytes", reusedAllocated},
                {"reusedStagingBytes", reusedStaging}, {"backupOnlyFiles", backupOnlyFiles},
                {"backupOnlyBytes", backupOnlyBytes}, {"differences", differences},
                {"differencesTruncated", different + missing > differences.size()}};
    }
};

ClassicRecovery assessClassicRecovery(Session& session, const Artifact& build, const FD& original,
                                       const Tree& tree, JSON proof, bool includeDifferences) {
    ClassicRecovery result;
    result.proof = std::move(proof);
    result.fingerprint = recoveryFingerprint(result.proof, tree);
    std::set<Guid> chunks;
    ChunkOrder forecast;
    std::set<std::string_view> currentFiles;
    for (const auto& file : build.manifest.files) {
        currentFiles.insert(file.path);
        session.checkCancelled();
        const auto observed = tree.find(file.path);
        if (observed != tree.end() && fileMatches(session, original, file)) {
            result.reusable.insert(file.path);
            result.reusedInstalled = addBytes(result.reusedInstalled, file.size);
            result.reusedAllocated = addBytes(result.reusedAllocated, static_cast<std::uint64_t>(observed->second.st_blocks) * 512);
            result.reusedStaging = addBytes(result.reusedStaging, ((file.size + 65535) / 65536 + 2) * 65536);
            continue;
        }
        const bool present = observed != tree.end();
        if (present) ++result.different;
        else ++result.missing;
        if (includeDifferences && result.differences.size() < 32)
            result.differences.push_back({{"path", file.path}, {"state", present ? "different" : "missing"}, {"bytes", file.size}});
        for (const auto& part : file.parts) {
            const auto& chunk = build.manifest.chunks.at(part.guid);
            if (chunks.insert(part.guid).second) result.requiredChunkBytes = addBytes(result.requiredChunkBytes, chunk.downloadSize);
            if (forecast.miss(chunk)) result.estimatedDownload = addBytes(result.estimatedDownload, chunk.downloadSize);
        }
    }
    result.requiredChunks = chunks.size();
    for (const auto& [path, info] : tree) {
        if (S_ISREG(info.st_mode) && !currentFiles.contains(path)) {
            ++result.backupOnlyFiles;
            result.backupOnlyBytes = addBytes(result.backupOnlyBytes, static_cast<std::uint64_t>(info.st_size));
        }
    }
    return result;
}

void copyFile(const FD& input, const FD& output) {
#ifdef __APPLE__
    if (fcopyfile(input.get(), output.get(), nullptr, COPYFILE_ALL))
        reject("local_io", "Could not preserve an existing Epic file");
#else
    std::array<char, 128 * 1024> buffer{};
    for (;;) {
        const auto count = read(input.get(), buffer.data(), buffer.size());
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) reject("local_io", "Could not preserve an existing Epic file");
        if (!count) break;
        writeAll(output, std::string_view(buffer.data(), static_cast<std::size_t>(count)));
    }
#endif
}

void copyVerified(const FD& src, const FD& destination, std::string_view path, const Stat* expected = nullptr) {
    auto [parent, name] = parentFile(destination, path, true);
    if (!parent || !src || (expected && !sameFile(*expected, fileStat(src))))
        reject("epic_local_changes", "The original Epic file changed during staging");
    FD output(openat(parent.get(), name.c_str(), O_WRONLY | O_NOFOLLOW | O_CREAT | O_EXCL | O_CLOEXEC, 0600));
    if (!output) reject(errno == EEXIST ? "epic_local_conflict" : "local_io",
                        "The Epic build conflicts with an existing local file");
    copyFile(src, output);
    syncFile(output);
    syncFile(parent);
    if (expected && !sameFile(*expected, fileStat(src)))
        reject("epic_local_changes", "The original Epic file changed during staging");
}

void copyExtras(Session& session, const FD& old, const FD& stage, const Tree& tree,
                const Manifest& previous, const Manifest& next) {
    std::set<std::string> prior, incoming;
    for (const auto& file : previous.files) prior.insert(lowerASCII(file.path));
    for (const auto& file : next.files) incoming.insert(lowerASCII(file.path));
    for (const auto& [name, info] : tree) {
        if (name == "." || prior.contains(lowerASCII(name))) continue;
        const auto path = fs::path(name);
        if (incoming.contains(lowerASCII(name))) reject("epic_local_conflict", "The new Epic build would overwrite local data");
        for (auto parent = path.parent_path(); !parent.empty(); parent = parent.parent_path())
            if (incoming.contains(lowerASCII(parent.generic_string())))
                reject("epic_local_conflict", "The new Epic build would overwrite a local folder");
        if (S_ISDIR(info.st_mode)) {
            auto [parent, leaf] = parentFile(stage, name, true);
            if (!parent || (mkdirat(parent.get(), leaf.c_str(), info.st_mode & 0777) && errno != EEXIST))
                reject("local_io", "Could not preserve an Epic local folder");
            FD existing(openat(parent.get(), leaf.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
            if (!existing) reject("epic_local_conflict", "The new Epic build would replace a local folder");
            syncFile(parent);
        } else {
            const auto source = regular(old, name);
            const auto staged = regular(stage, name);
            if (staged) {
                if (!source || !sameFile(info, fileStat(source)) || fileStat(staged).st_size != info.st_size ||
                    fileDigests(session, staged, info.st_size).sha256 != fileDigests(session, source, info.st_size).sha256)
                    reject("epic_local_conflict", "A preserved Epic file changed during an earlier update attempt");
            } else {
                copyVerified(source, stage, name, &info);
            }
        }
    }
}

struct LocalChunkRange {
    std::string_view path;
    std::uint64_t fileOffset;
    std::uint32_t chunkOffset, size;
};

using LocalChunks = std::map<Guid, std::vector<LocalChunkRange>>;

LocalChunks reusableChunks(const Manifest& previous, const Manifest& next) {
    LocalChunks ranges;
    for (const auto& file : previous.files) {
        std::uint64_t fileOffset = 0;
        for (const auto& part : file.parts) {
            const auto chunk = next.chunks.find(part.guid);
            if (chunk != next.chunks.end() && chunk->second.sha == previous.chunks.at(part.guid).sha)
                ranges[part.guid].push_back({file.path, fileOffset, part.offset, part.size});
            fileOffset += part.size;
        }
    }
    return ranges;
}

const LocalChunkRange* localRange(const LocalChunks& reuse, const Part& part) {
    const auto ranges = reuse.find(part.guid);
    if (ranges == reuse.end()) return nullptr;
    for (const auto& range : ranges->second) {
        if (range.chunkOffset <= part.offset && range.chunkOffset + range.size >= part.offset + part.size)
            return &range;
    }
    return nullptr;
}

void reusePart(const FD& original, const LocalChunkRange& range, const Part& part, const FD& output) {
    const auto source = regular(original, range.path);
    if (!source) reject("epic_local_changes", "A verified Epic source file became unavailable");
    auto offset = static_cast<off_t>(range.fileOffset + part.offset - range.chunkOffset);
    auto remaining = part.size;
    std::array<char, 128 * 1024> buffer{};
    while (remaining) {
        const auto count = pread(source.get(), buffer.data(),
                                 std::min<std::size_t>(remaining, buffer.size()), offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) reject("epic_local_changes", "A verified Epic source chunk changed");
        writeAll(output, std::string_view(buffer.data(), static_cast<std::size_t>(count)));
        offset += count;
        remaining -= static_cast<std::uint32_t>(count);
    }
}

void copyRecoveryFile(const FD& original, const FD& stage, const File& expected, const Stat& proof) {
    const auto input = regular(original, expected.path);
    auto [parent, name] = parentFile(stage, expected.path, true);
    if (!input || !parent || !sameFile(proof, fileStat(input)))
        reject("epic_local_changes", "A verified Epic recovery file changed before copying");
    const auto mode = expected.flags & 4 ? 0755 : 0644;
    const FD output(openat(parent.get(), name.c_str(), O_WRONLY | O_NOFOLLOW | O_CREAT | O_EXCL | O_CLOEXEC, mode));
    if (!output) reject("local_io", "Could not stage an Epic recovery file");
#ifdef __APPLE__
    if (fcopyfile(input.get(), output.get(), nullptr, COPYFILE_DATA))
        reject(errno == ENOSPC ? "disk_full" : "local_io", "Could not copy verified Epic recovery bytes");
#else
    copyFile(input, output);
#endif
    if (!sameFile(proof, fileStat(input)))
        reject("epic_local_changes", "A verified Epic recovery file changed during copying");
    syncFile(output);
    syncFile(parent);
}

// Wine grants the owner execute access for Windows programs it creates.
// Windows manifests can omit the Unix executable flag for secondary images.
// Only touch a verified, single-link file in private staging. Import, the
// original tree, local extras and the published installation stay read-only.
bool checkStagedFile(Session& session, const FD& stage, const File& expected, bool windows) {
    const auto file = verifiedFile(session, stage, expected);
    if (!file) return false;
    if (!windows || expected.path.size() < 4) return true;
    const auto suffix = lowerASCII(expected.path.substr(expected.path.size() - 4));
    if (suffix != ".exe" && suffix != ".com") return true;
    const auto info = fileStat(file);
    if ((info.st_mode & S_IXUSR) || !(info.st_mode & S_IRUSR) ||
        architecture(file, "windows", true) == "unknown") return true;
    if (info.st_mode & (S_ISUID | S_ISGID | S_ISVTX) || !sameFile(info, fileStat(file)) ||
        fchmod(file.get(), (info.st_mode & 0777) | S_IXUSR))
        reject("local_io", "Could not set owner execution permission on a verified Windows application");
    syncFile(file);
    return true;
}

void writeContent(Session& session, const Artifact& artifact, const FD& stage, const FD& original,
                  const Manifest* previous, const ClassicRecovery* recovery, const Tree& originalTree,
                  std::uint64_t total, std::size_t workers) {
    const auto reuse = previous ? reusableChunks(*previous, artifact.manifest) : LocalChunks{};
    std::map<std::string_view, const File*> oldFiles;
    if (previous) for (const auto& file : previous->files) oldFiles.emplace(file.path, &file);
    const auto unchanged = [&](const File& file) {
        const auto prior = oldFiles.find(file.path);
        return prior != oldFiles.end() && prior->second->size == file.size && prior->second->sha == file.sha;
    };

    // Skip verified files from previous attempts before scheduling any GETs.
    // Scan future reads in file/part order using the same decoded-cache budget
    // as the writer. Each miss is placed in the queue once, in demand order.
    std::set<std::string_view> staged;
    std::vector<Guid> requested;
    ChunkOrder demand;
    for (const auto& file : artifact.manifest.files) {
        session.checkCancelled();
        if (checkStagedFile(session, stage, file, artifact.selection.platform == "windows")) {
            staged.insert(file.path);
            continue;
        }
        if ((recovery && recovery->reusable.contains(file.path)) || unchanged(file)) continue;
        for (const auto& part : file.parts) {
            if (!localRange(reuse, part) && demand.miss(artifact.manifest.chunks.at(part.guid)))
                requested.push_back(part.guid);
        }
    }
    std::uint64_t plannedTransfer = 0;
    for (const auto& guid : requested) plannedTransfer = addBytes(plannedTransfer, artifact.manifest.chunks.at(guid).downloadSize);
    session.reportProgress(0, plannedTransfer, plannedTransferProgress);
    Transfers transfers(session, artifact, std::move(requested), workers);
    std::uint64_t completed = 0;
    for (const auto& file : artifact.manifest.files) {
        session.checkCancelled();
        if (!staged.contains(file.path)) {
            auto [parent, name] = parentFile(stage, file.path, true);
            if (!parent) reject("unsafe_installation", "Epic staging contains a filesystem alias");
            if (unlinkat(parent.get(), name.c_str(), 0) && errno != ENOENT)
                reject("epic_local_conflict", "The Epic staging file conflicts with another entry");
            if (recovery && recovery->reusable.contains(file.path)) {
                copyRecoveryFile(original, stage, file, originalTree.at(file.path));
            } else if (unchanged(file)) {
                copyVerified(regular(original, file.path), stage, file.path);
            } else {
                const auto mode = (file.flags & 4) ? 0755 : 0644;
                FD output(openat(parent.get(), name.c_str(), O_WRONLY | O_NOFOLLOW | O_CREAT | O_EXCL | O_CLOEXEC, mode));
                if (!output) reject("local_io", "Could not prepare an Epic staging file");
                auto current = completed;
                for (const auto& part : file.parts) {
                    if (const auto* local = localRange(reuse, part)) {
                        reusePart(original, *local, part, output);
                    } else {
                        const auto& data = transfers.chunk(part.guid);
                        writeAll(output, std::string_view(data).substr(part.offset, part.size));
                    }
                    current += part.size;
                    session.reportProgress(current, total, transfers.network());
                }
                syncFile(output);
                syncFile(parent);
            }
            if (!checkStagedFile(session, stage, file, artifact.selection.platform == "windows"))
                reject("integrity_error", "An installed Epic file failed its authorized digest");
        }
        completed += file.size;
        session.reportProgress(completed, total, transfers.network());
    }
}

enum class RenameMethod { swap, exclusive };

bool swapUnavailable(int error) {
    return error == ENOTSUP || error == EOPNOTSUPP || error == ENOSYS;
}

int renameIn(const FD& parent, const std::string& from, const std::string& to, bool swap) {
#ifdef __APPLE__
    if (!renameatx_np(parent.get(), from.c_str(), parent.get(), to.c_str(), swap ? RENAME_SWAP : RENAME_EXCL))
        return 0;
    return errno;
#else
    (void)parent;
    (void)from;
    (void)to;
    (void)swap;
    return ENOTSUP;
#endif
}

JSON directoryIdentity(const Stat& info) {
    return JSON::array({static_cast<std::uint64_t>(static_cast<unsigned int>(info.st_dev)),
                        static_cast<std::uint64_t>(info.st_ino)});
}

JSON directoryIdentity(const FD& file) { return directoryIdentity(fileStat(file)); }

JSON slotIdentity(const FD& parent, const std::string& name) {
    Stat info{};
    if (fstatat(parent.get(), name.c_str(), &info, AT_SYMLINK_NOFOLLOW)) {
        if (errno == ENOENT) return nullptr;
        reject("epic_update_conflict", "Could not verify an Epic publication directory");
    }
    if (!S_ISDIR(info.st_mode) || fileStat(parent).st_dev != info.st_dev)
        reject("epic_update_conflict", "An Epic publication name is occupied by a different entry");
    return directoryIdentity(info);
}

RenameMethod requireExchange(const fs::path& parent) {
    auto name = (parent / ".ready-epic-probe-XXXXXX").generic_string();
    if (!mkdtemp(name.data())) reject("local_io", "Could not verify publication on this storage volume");
    const auto root = fs::path(name);
    const auto left = root / "left";
    const auto right = root / "right";
    const auto temporary = root / "temporary";
    const auto removeProbe = [&] {
        rmdir(left.c_str());
        rmdir(right.c_str());
        rmdir(temporary.c_str());
        rmdir(root.c_str());
    };
    try {
        if (mkdir(left.c_str(), 0700) || mkdir(right.c_str(), 0700))
            reject("local_io", "Could not test Epic publication on this storage volume");
        const auto fd = directory(root);
        const auto original = slotIdentity(fd, "left");
        const auto replacement = slotIdentity(fd, "right");
        const auto swapError = renameIn(fd, "left", "right", true);
        if (!swapError) {
            if (slotIdentity(fd, "left") != replacement || slotIdentity(fd, "right") != original)
                reject("epic_update_conflict", "The storage swap did not preserve both directory identities");
            removeProbe();
            return RenameMethod::swap;
        }
        if (!swapUnavailable(swapError) || renameIn(fd, "left", "right", false) != EEXIST ||
            slotIdentity(fd, "left") != original || slotIdentity(fd, "right") != replacement ||
            renameIn(fd, "left", "temporary", false) || slotIdentity(fd, "temporary") != original ||
            !slotIdentity(fd, "left").is_null())
            reject("epic_atomic_swap_unavailable", "The storage volume does not support safe Epic publication");
        syncFile(fd);
        removeProbe();
        return RenameMethod::exclusive;
    } catch (...) {
        removeProbe();
        throw;
    }
}

enum class PublicationState { initial, displaced, promoted, complete };

struct Publication {
    const fs::path& parent;
    const FD& fd;
    const std::string target, stage, transit;
    const JSON original, replacement, parentID;

    void verifyParent() const {
        if (directoryIdentity(fd) != parentID || directoryIdentity(directory(parent)) != parentID)
            reject("epic_update_conflict", "The Epic publication parent directory changed");
    }

    PublicationState state() const {
        verifyParent();
        const auto targetID = slotIdentity(fd, target);
        const auto stageID = slotIdentity(fd, stage);
        const auto transitID = slotIdentity(fd, transit);
        if (targetID == original && stageID == replacement && transitID.is_null()) return PublicationState::initial;
        if (targetID.is_null() && stageID == replacement && transitID == original) return PublicationState::displaced;
        if (targetID == replacement && stageID.is_null() && transitID == original) return PublicationState::promoted;
        if (targetID == replacement && stageID == original && transitID.is_null()) return PublicationState::complete;
        reject("epic_update_conflict", "Epic publication directory identities changed");
    }

    void move(PublicationState from, PublicationState to, const std::string& source, const std::string& destination) const {
        if (state() != from || renameIn(fd, source, destination, false))
            reject("epic_update_conflict", "Could not rename Epic content without replacing another entry");
        syncFile(fd);
        if (state() != to) reject("epic_update_conflict", "Epic publication changed after a rename");
    }

    void rollback() const {
        if (state() == PublicationState::complete) move(PublicationState::complete, PublicationState::promoted, stage, transit);
        if (state() == PublicationState::promoted) move(PublicationState::promoted, PublicationState::displaced, target, stage);
        if (state() == PublicationState::displaced) move(PublicationState::displaced, PublicationState::initial, transit, target);
    }

    void advance() const {
        try {
            if (state() == PublicationState::initial) move(PublicationState::initial, PublicationState::displaced, target, transit);
            if (state() == PublicationState::displaced) move(PublicationState::displaced, PublicationState::promoted, stage, target);
            if (state() == PublicationState::promoted) move(PublicationState::promoted, PublicationState::complete, transit, stage);
        } catch (...) {
            // If another process occupies a name, leave both trees and the
            // durable journal intact. Rollback uses the same no-clobber moves.
            rollback();
            throw;
        }
    }
};

Publication publication(const fs::path& parent, const FD& fd, const fs::path& target,
                        const std::string& job, const JSON& pending) {
    const auto& original = field(pending, "original");
    const auto& replacement = field(pending, "replacement");
    const auto& parentID = field(pending, "parentIdentity");
    if (!original.is_array() || original.size() != 2 || !replacement.is_array() || replacement.size() != 2 ||
        original == replacement || (!parentID.is_null() && parentID != directoryIdentity(fd)))
        reject("epic_update_conflict", "The Epic publication journal contains invalid directory identities");
    return {parent, fd, target.filename().generic_string(), ".ready-epic-update-" + job,
            ".ready-epic-displaced-" + job, original, replacement, directoryIdentity(fd)};
}

void clearPublication(const FD& cache) {
    if (unlinkat(cache.get(), pendingRecord.data(), 0))
        reject("local_io", "Could not clear the Epic publication journal");
    syncFile(cache);
}

JSON finishPublication(const FD& cache, const std::string& job, const JSON& pending) {
    atomicFile(cache, installRecord, field(pending, "record").dump());
    unlinkat(cache.get(), (".ready-stage-" + job).c_str(), 0);
    clearPublication(cache);
    return field(pending, "result");
}

std::optional<JSON> recoverPublication(Session& session, const FD& cache, const fs::path& target,
                                       const FD& parentFD, const JSON& options, std::string_view digest,
                                       const JSON& pending) {
    const auto job = uuid(options, "jobID");
    const auto& record = field(pending, "record");
    const auto& result = field(pending, "result");
    const auto platform = required(options, "platform", 7);
    const auto app = required(options, "gameID", 200);
    const auto expectedManifest = stringField(options, "manifestSHA256");
    const auto expectedVersion = stringField(options, "buildVersion");
    const auto manifestDigest = required(record, "manifestSHA256", 64);
    if (stringField(pending, "jobID") != job || stringField(pending, "accountDigest") != digest)
        reject("installation_busy", "An Epic update awaits recovery for this installation");
    if (stringField(record, "app_name") != app || stringField(record, "install_path") != target.generic_string() ||
        stringField(record, "platform") != (platform == "windows" ? "Windows" : "Mac") ||
        stringField(record, "accountDigest") != digest || field(record, "needs_verification") != false ||
        (!expectedManifest.empty() && manifestDigest != expectedManifest) ||
        (!expectedVersion.empty() && stringField(record, "buildVersion") != expectedVersion) ||
        stringField(field(result, "installedVariant"), "installationRoot") != target.generic_string())
        reject("epic_update_conflict", "The Epic publication journal does not match the authorized installation");
    const auto bytes = readSmall(cache, manifestFile(manifestDigest), manifestLimit);
    if (bytes.empty() || hex(sha256(bytes)) != manifestDigest)
        reject("epic_update_conflict", "The verified Epic publication manifest is unavailable");

    const auto parent = target.parent_path();
    const auto files = publication(parent, parentFD, target, job, pending);
    const auto state = files.state();
    const auto method = stringField(pending, "method");
    if (method == "exclusive") {
        const auto oldName = state == PublicationState::initial ? files.target :
                             state == PublicationState::complete ? files.stage : files.transit;
        const auto newName = state == PublicationState::initial || state == PublicationState::displaced ?
                             files.stage : files.target;
        const auto oldPath = parent / oldName;
        const auto newPath = parent / newName;
        try {
            const auto originalTree = stringField(pending, "originalTree");
            const auto replacementTree = stringField(pending, "replacementTree");
            const auto verified = directory(newPath);
            const auto newTree = inventory(newPath, verified);
            if (!originalTree.empty() || !replacementTree.empty()) {
                const auto oldTree = inventory(oldPath, directory(oldPath));
                if (originalTree != recoveryFingerprint(JSON::object(), oldTree, true) ||
                    replacementTree != recoveryFingerprint(JSON::object(), newTree, true))
                    reject("epic_local_changes", "The Epic publication trees changed while the update was interrupted");
            } else {
                // Initial HFS+ journals did not record the tree timestamps.
                // Recheck the authorized payload without contacting Epic.
                const auto manifest = parseManifest(bytes, platform == "windows");
                manifestSize(manifest);
                for (const auto& file : manifest.files) {
                    if (!newTree.contains(file.path) || !fileMatches(session, verified, file))
                        reject("integrity_error", "Interrupted Epic publication no longer matches the verified manifest");
                }
                const auto count = std::count_if(newTree.begin(), newTree.end(),
                    [](const auto& entry) { return S_ISREG(entry.second.st_mode); });
                if (options.contains("classicRecovery") && static_cast<std::size_t>(count) != manifest.files.size())
                    reject("integrity_error", "Interrupted Classic recovery contains unrelated files");
                const auto launcher = required(record, "executable", 4096);
                if (!relativePath(launcher)) reject("epic_update_conflict", "The saved Epic launch path is invalid");
                const auto executable = regular(verified, launcher);
                if (!executable || hex(fileDigests(session, executable, fileStat(executable).st_size).sha256) !=
                    stringField(record, "launcherSHA256"))
                    reject("integrity_error", "The saved Epic launcher changed during interrupted publication");
            }
            if (files.state() != state) reject("epic_update_conflict", "The Epic publication state changed during recovery");
        } catch (const Error& error) {
            if (error.code != "cancelled" && readJSON(cache, installRecord) != record) {
                files.rollback();
                clearPublication(cache);
            }
            throw;
        }
        files.advance();
        return finishPublication(cache, job, pending);
    }
    if (!method.empty() && method != "swap")
        reject("epic_update_conflict", "The Epic publication journal uses an unknown method");
    if (state == PublicationState::complete) return finishPublication(cache, job, pending);
    if (state != PublicationState::initial)
        reject("epic_update_conflict", "The Epic publication cannot safely recover this directory state");
    clearPublication(cache);
    return std::nullopt;
}

std::optional<JSON> recoverBeforeFetch(Session& session, const JSON& options) {
    const auto app = required(options, "gameID", 200);
    const auto platform = required(options, "platform", 7);
    if (!relativePath(app) || app.find('/') != app.npos || (platform != "windows" && platform != "macOS")) return {};
    const auto root = fs::path(required(options, "dataRoot", 4096));
    const auto target = fs::path(required(options, "installDir", 4096));
    const auto cachePath = root / "Profiles" / uuid(options, "profileID") / "Stores" / "epic" / "Games" /
                           hex(sha256(app)) / platform;
    const auto marker = cachePath / pendingRecord;
    Stat info{};
    if (lstat(marker.c_str(), &info)) {
        if (errno == ENOENT) return {};
        reject("epic_update_conflict", "Could not inspect the Epic publication journal");
    }
    if (!S_ISREG(info.st_mode) || info.st_uid != geteuid())
        reject("epic_update_conflict", "The Epic publication journal is unsafe");
    const auto digest = hex(sha256(session.accountID()));
    if (required(options, "accountDigest", 64) != digest)
        reject("authentication_required", "Sign in to the Epic account selected for this download");
    (void)directory(root);
    const auto cache = directory(cachePath);
    const FD lock(openat(cache.get(), "operation.lock", O_RDWR | O_CLOEXEC | O_NOFOLLOW));
    if (!lock || !S_ISREG(fileStat(lock).st_mode) || fileStat(lock).st_uid != geteuid() ||
        flock(lock.get(), LOCK_EX | LOCK_NB)) reject("installation_busy", "This Epic edition is already being updated");
    const auto pending = readJSON(cache, pendingRecord);
    if (pending.is_null())
        reject("epic_update_conflict", "The Epic publication journal is empty");
    const auto parent = target.parent_path();
    if (!relativePath(target.filename().generic_string()))
        reject("unsafe_installation", "The Epic publication target is invalid");
    // A write lease on the parent excludes readers and writers of every
    // descendant, also when the target's name is absent between renames.
    const auto lease = InstallationLease(parent, root, true);
    return recoverPublication(session, cache, target, directory(parent), options, digest, pending);
}

std::uint64_t footprintWithLocalFiles(std::uint64_t required, const Tree& tree, const Manifest& previous) {
    std::set<std::string_view> old;
    for (const auto& file : previous.files) old.insert(file.path);
    for (const auto& [name, info] : tree) {
        if (S_ISREG(info.st_mode) && !old.contains(name))
            required = addBytes(required, (static_cast<std::uint64_t>(info.st_size) + 65535) / 65536 * 65536);
    }
    return required;
}

JSON nativeInstall(Session& session, const JSON& options, const Artifact& build) {
    const auto target = fs::path(required(options, "installDir", 4096));
    const auto root = fs::path(required(options, "dataRoot", 4096));
    (void)directory(root);
    auto original = directory(target);
    const auto parent = target.parent_path();
    if (parent == "/" || target == root || root.generic_string().starts_with(target.generic_string() + "/"))
        reject("unsafe_installation", "The Epic installation overlaps private Ready data");
    for (std::string_view folder : {"Profiles", "InstallLocks", "Migration", "Runtimes", "Tools", "Storage"}) {
        const auto reserved = (root / folder).generic_string();
        const auto path = target.generic_string();
        if (path == reserved || path.starts_with(reserved + "/") || reserved.starts_with(path + "/"))
            reject("unsafe_installation", "The Epic installation overlaps private Ready data");
    }
    const auto lease = InstallationLease(target, root, true);
    const bool classicRecovery = options.contains("classicRecovery");
    const auto appCache = gameCache(root, options, build.selection, !classicRecovery);
    const auto cache = directory(appCache);
    const FD lock(openat(cache.get(), "operation.lock", O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600));
    if (!lock || !S_ISREG(fileStat(lock).st_mode) || fileStat(lock).st_uid != geteuid() ||
        flock(lock.get(), LOCK_EX | LOCK_NB)) reject("installation_busy", "This Epic edition is already being updated");
    const auto job = uuid(options, "jobID");
    const auto stage = parent / (".ready-epic-update-" + job);
    const auto stageRecord = ".ready-stage-" + job;
    const auto digest = hex(sha256(session.accountID()));
    if (required(options, "accountDigest", 64) != digest)
        reject("authentication_required", "Sign in to the Epic account selected for this download");
    const auto id = stringField(options, "variantID");
    const auto previousVersion = stringField(options, "previousVersion");
    const auto targetIdentity = directoryIdentity(original);
    const auto parentFD = directory(parent);

    if (hasEntry(cache, pendingRecord))
        reject("installation_busy", "An Epic update is awaiting publication recovery");

    const auto receipt = readJSON(cache, installRecord);
    if (recordMatches(receipt, build.selection, target) && stringField(receipt, "manifestSHA256") == build.digest &&
        stringField(receipt, "accountDigest") == digest) {
        for (const auto& file : build.manifest.files)
            if (!fileMatches(session, original, file)) reject("epic_local_changes", "Previously verified Epic content has changed");
        return resolvedLaunch(session, build.manifest, build.selection, original, target, id);
    }
    const auto& expectedIdentity = field(options, "targetIdentity");
    if (!expectedIdentity.is_null() && expectedIdentity != targetIdentity)
        reject("installation_changed", "The Epic installation has moved since its download was queued");
    const auto tree = inventory(target, original);
    std::optional<Manifest> previous;
    std::optional<ClassicRecovery> recovery;
    if (classicRecovery) {
        const auto proof = verifyClassicRecovery(session, options, build, root, target, original, cache, previousVersion);
        const auto approved = required(field(options, "classicRecovery"), "installationFingerprint", 64);
        if (recoveryFingerprint(proof, tree) != approved)
            reject("epic_local_changes", "The Epic installation has changed since recovery was reviewed");
        recovery = assessClassicRecovery(session, build, original, tree, proof, false);
        if (!sameTree(tree, inventory(target, directory(target))))
            reject("epic_local_changes", "The Epic installation changed during recovery verification");
    } else if (!previousVersion.empty()) {
        if (previousVersion == build.selection.version)
            reject("epic_build_changed", "The Epic installation already uses the selected build");
        previous = oldManifest(cache, build.selection, target, previousVersion);
        // Reading every installed file takes minutes: report it as verification
        // (network = verifyingProgress) so the queue shows a percentage, not 0 %.
        std::uint64_t verifyTotal = 0, verified = 0;
        for (const auto& file : previous->files) verifyTotal = addBytes(verifyTotal, file.size);
        session.reportProgress(0, verifyTotal, verifyingProgress);
        for (const auto& file : previous->files) {
            if (!fileMatches(session, original, file)) reject("epic_local_changes", "Original Epic files differ from their verified manifest");
            verified = addBytes(verified, file.size);
            session.reportProgress(verified, verifyTotal, verifyingProgress);
        }
    } else if (tree.size() != 1) {
        reject("epic_update_conflict", "A fresh download cannot replace an existing Epic directory");
    }

    const auto size = manifestSize(build.manifest);
    const auto footprint = previous ? footprintWithLocalFiles(size.required, tree, *previous) : size.required;
    const auto& reserved = field(options, "reservedBytes");
    if ((classicRecovery || !reserved.is_null()) &&
        (!reserved.is_number_unsigned() || reserved.get<std::uint64_t>() < footprint))
        reject("disk_full", "The Epic update needs more staging space than was reserved");

    const auto fingerprint = recovery ? recovery->fingerprint : std::string{};
    const auto method = requireExchange(parent);
    const auto stageProof = readJSON(cache, stageRecord);
    if (stageProof.is_null()) {
        diskSpace(original, footprint);
        if (mkdir(stage.c_str(), 0700)) reject("epic_update_conflict", "The Epic staging directory already exists");
        const auto opened = directory(stage);
        atomicFile(cache, stageRecord, JSON{{"identity", directoryIdentity(opened)}, {"accountDigest", digest},
                                           {"manifestSHA256", build.digest}, {"classicRecoveryFingerprint", fingerprint}}.dump());
        syncFile(parentFD);
    }
    auto stageFD = directory(stage);
    const auto stageLease = InstallationLease(stage, root, true);
    const auto stageIdentity = directoryIdentity(stageFD);
    const auto proof = readJSON(cache, stageRecord);
    if (field(proof, "identity") != stageIdentity || stringField(proof, "accountDigest") != digest ||
        stringField(proof, "manifestSHA256") != build.digest || stringField(proof, "classicRecoveryFingerprint") != fingerprint)
        reject("epic_update_conflict", "The Epic staging directory does not belong to this verified download");
    const auto& workers = field(options, "chunkWorkers");
    if (!workers.is_null() && (!workers.is_number_integer() || workers < 1 || workers > 8))
        reject("invalid_request", "Epic chunk workers must be between one and eight");
    writeContent(session, build, stageFD, original, previous ? &*previous : nullptr,
                 recovery ? &*recovery : nullptr, tree, size.installed,
                 workers.is_null() ? 8 : workers.get<std::size_t>());
    if (previous) copyExtras(session, original, stageFD, tree, *previous, build.manifest);
    const auto stagedTree = inventory(stage, stageFD);
    if (recovery) {
        const auto fileCount = std::count_if(stagedTree.begin(), stagedTree.end(),
            [](const auto& entry) { return S_ISREG(entry.second.st_mode); });
        if (static_cast<std::size_t>(fileCount) != build.manifest.files.size())
            reject("integrity_error", "Epic recovery staging contains unintended content");
    }
    for (const auto& file : build.manifest.files) {
        if (!stagedTree.contains(file.path) || !fileMatches(session, stageFD, file))
            reject("integrity_error", "The completed Epic staging directory differs from its manifest");
    }
    const auto result = resolvedLaunch(session, build.manifest, build.selection, stageFD, target, id);
    const auto manifestName = manifestFile(build.digest);
    const auto record = installationRecord(session, build, target, result);
    atomicFile(cache, manifestName, build.bytes);
    syncFile(stageFD);
    syncFile(parentFD);
    session.checkCancelled();
    if (recovery && verifyClassicRecovery(session, options, build, root, target, original, cache,
                                          previousVersion) != recovery->proof)
        reject("epic_local_changes", "The Classic Epic registration changed before publication");
    const auto snapshot = directory(target);
    if (!sameIdentity(fileStat(snapshot), fileStat(original)) ||
        !sameTree(tree, inventory(target, snapshot)) ||
        directoryIdentity(directory(stage)) != stageIdentity ||
        !sameTree(stagedTree, inventory(stage, stageFD)))
        reject("epic_local_changes", "The Epic installation changed before publication");
    session.checkCancelled();
    JSON pending = {{"jobID", job}, {"accountDigest", digest}, {"original", targetIdentity},
        {"replacement", stageIdentity}, {"record", record}, {"result", result},
        {"method", method == RenameMethod::swap ? "swap" : "exclusive"}, {"parentIdentity", directoryIdentity(parentFD)}};
    if (method == RenameMethod::exclusive) {
        pending["originalTree"] = recoveryFingerprint(JSON::object(), tree, true);
        pending["replacementTree"] = recoveryFingerprint(JSON::object(), stagedTree, true);
    }
    const auto files = publication(parent, parentFD, target, job, pending);
    if (files.state() != PublicationState::initial)
        reject("epic_update_conflict", "An Epic publication name is occupied");
    atomicFile(cache, pendingRecord, pending.dump());
    if (recovery && !sameTree(tree, inventory(target, directory(target)))) {
        clearPublication(cache);
        reject("epic_local_changes", "The Classic Epic installation changed immediately before publication");
    }
    if (method == RenameMethod::swap) {
        if (files.state() != PublicationState::initial || renameIn(parentFD, files.target, files.stage, true))
            reject("epic_atomic_swap_unavailable", "Could not swap the verified Epic directories");
        syncFile(parentFD);
        if (files.state() != PublicationState::complete)
            reject("epic_update_conflict", "Epic publication moved unexpected directories");
    } else {
        files.advance();
    }
    finishPublication(cache, job, pending);
    // Keep the displaced directory under its job-specific sibling name. It
    // remains intact so that the original content and local files survive.
    return result;
}

JSON cacheLegacyBaseline(Session& session, const JSON& options, const Artifact& build) {
    const auto target = fs::path(required(options, "installDir", 4096));
    const auto root = fs::path(required(options, "dataRoot", 4096));
    (void)directory(root);
    const auto original = directory(target);
    const auto lease = InstallationLease(target, root, false);
    const auto cache = directory(gameCache(root, options, build.selection));
    const FD lock(openat(cache.get(), "operation.lock", O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600));
    if (!lock || !S_ISREG(fileStat(lock).st_mode) || fileStat(lock).st_uid != geteuid() ||
        flock(lock.get(), LOCK_EX | LOCK_NB) || !readJSON(cache, pendingRecord).is_null())
        reject("installation_busy", "This Epic edition is already being updated");
    const auto existing = readJSON(cache, installRecord);
    if (!existing.is_null()) {
        if (!recordMatches(existing, build.selection, target))
            reject("epic_update_conflict", "Another directory is registered for this Epic edition");
        return {{"baselineCached", false}};
    }
    const auto legacy = readJSON(cache, "installed.json");
    const auto& record = field(legacy, build.selection.app);
    if (!recordMatches(record, build.selection, target) || truth(record, "is_dlc") ||
        stringField(record, "version") != build.selection.version)
        reject("epic_baseline_unavailable", "No authenticated manifest matches the existing Epic registration");
    manifestSize(build.manifest);
    const auto tree = inventory(target, original);
    for (const auto& file : build.manifest.files)
        if (!fileMatches(session, original, file))
            reject("epic_local_changes", "Original Epic files differ from their verified manifest");
    const auto resolved = resolvedLaunch(session, build.manifest, build.selection, original, target, "");
    if (!sameTree(tree, inventory(target, directory(target))))
        reject("epic_local_changes", "The Epic installation changed during baseline verification");
    session.checkCancelled();
    atomicFile(cache, manifestFile(build.digest), build.bytes);
    atomicFile(cache, installRecord, installationRecord(session, build, target, resolved).dump());
    return {{"baselineCached", true}};
}

JSON importWindows(Session& session, const JSON& options, const Artifact& build) {
    if (build.selection.platform != "windows") reject("invalid_platform", "Epic import requires a Windows installation");
    const auto path = fs::path(required(options, "installDir", 4096));
    const auto root = fs::path(required(options, "dataRoot", 4096));
    (void)directory(root);
    const auto installation = directory(path);
    const auto verifyOnly = field(options, "verifyOnly") == true;
    const auto lease = InstallationLease(path, root, !verifyOnly);
    const auto initial = inventory(path, installation);
    manifestSize(build.manifest);
    const auto* prerequisite = prerequisiteFile(build.manifest);
    FileDigests prerequisiteDigests;
    std::uint64_t missingBytes = 0, missingFiles = 0, verifiedBytes = 0, verifiedFiles = 0;
    auto missing = JSON::array();
    for (const auto& file : build.manifest.files) {
        if (verifiedFile(session, installation, file, &file == prerequisite ? &prerequisiteDigests : nullptr)) {
            ++verifiedFiles;
            verifiedBytes = addBytes(verifiedBytes, file.size);
        } else {
            ++missingFiles;
            missingBytes = addBytes(missingBytes, file.size);
            if (missing.size() < 32) missing.push_back(file.path);
        }
    }
    JSON result = {{"complete", missingFiles == 0}, {"missingFiles", missingFiles}, {"missingBytes", missingBytes},
                   {"verifiedFiles", verifiedFiles}, {"verifiedBytes", verifiedBytes}, {"missingPaths", std::move(missing)},
                   {"version", build.selection.version}, {"verifiedOnly", verifyOnly}};
    if (!missingFiles) {
        const auto launch = resolvedLaunch(session, build.manifest, build.selection, installation, path, "windows");
        if (stringField(launch["installedVariant"], "architecture") != "x86_64" ||
            !sameTree(initial, inventory(path, directory(path))))
            reject("unsafe_installation", "The Epic Windows import requires verified x64 content that stays unchanged");
        result.update(launch);
        if (prerequisite) {
            result["verifiedPrerequisite"] = {{"path", prerequisite->path}, {"size", prerequisite->size},
                                               {"sha256", hex(prerequisiteDigests.sha256)}};
        }
        if (!verifyOnly) {
            const auto cache = directory(gameCache(root, options, build.selection));
            if (!readJSON(cache, pendingRecord).is_null())
                reject("installation_busy", "An Epic update is awaiting publication");
            const auto previous = readJSON(cache, installRecord);
            if (!previous.is_null() && !recordMatches(previous, build.selection, path))
                reject("epic_update_conflict", "The profile already has an Epic installation at another location");
            atomicFile(cache, manifestFile(build.digest), build.bytes);
            atomicFile(cache, installRecord, installationRecord(session, build, path, result).dump());
        }
    }
    return result;
}

} // namespace

bool isPayloadOperation(std::string_view operation) noexcept {
    return operation == "install_size_plan" || operation == "epic_payload_install" ||
           operation == "epic_import_windows" || operation == "epic_cache_baseline";
}

JSON runPayload(Session& session, std::string_view operation, const JSON& options) {
    if (!isPayloadOperation(operation)) reject("unsupported_operation", "Unknown Epic payload operation");
    const bool classicRecovery = options.contains("classicRecovery");
    if (classicRecovery && (operation != "install_size_plan" && operation != "epic_payload_install"))
        reject("invalid_classic_recovery", "Classic recovery is only supported for planning and installing an update");
    if (classicRecovery) {
        required(options, "previousVersion");
        required(field(options, "classicRecovery"), "launcherRelativePath", 4096);
        required(field(options, "classicRecovery"), "launcherSHA256", 64);
        if (operation == "epic_payload_install") {
            required(options, "buildVersion");
            required(options, "manifestSHA256", 64);
            required(field(options, "classicRecovery"), "installationFingerprint", 64);
        }
    }
    if (operation == "epic_payload_install") {
        if (auto recovered = recoverBeforeFetch(session, options)) return *recovered;
    }
    auto artifact = artifactFor(session, options);
    if (operation == "epic_payload_install") return nativeInstall(session, options, artifact);
    if (operation == "epic_import_windows") return importWindows(session, options, artifact);
    if (operation == "epic_cache_baseline") return cacheLegacyBaseline(session, options, artifact);
    const auto& selection = artifact.selection;
    auto capacity = manifestSize(artifact.manifest);
    const auto oldVersion = stringField(options, "previousVersion");
    JSON recoveryPlan;
    if (classicRecovery) {
        const auto target = fs::path(required(options, "installDir", 4096));
        const auto root = fs::path(required(options, "dataRoot", 4096));
        (void)directory(root);
        const auto installed = directory(target);
        const auto lease = InstallationLease(target, root, false);
        const auto cache = directory(gameCache(root, options, selection, false));
        if (hasEntry(cache, pendingRecord))
            reject("installation_busy", "An Epic update is awaiting publication");
        const auto tree = inventory(target, installed);
        const auto proof = verifyClassicRecovery(session, options, artifact, root, target, installed, cache, oldVersion);
        const auto verified = assessClassicRecovery(session, artifact, installed, tree, proof, true);
        if (!sameTree(tree, inventory(target, directory(target))) ||
            proof != verifyClassicRecovery(session, options, artifact, root, target, installed, cache, oldVersion))
            reject("epic_local_changes", "The Classic Epic installation changed during recovery analysis");
        capacity.download = verified.estimatedDownload;
        recoveryPlan = verified.plan();
    } else if (!oldVersion.empty()) {
        const auto target = fs::path(required(options, "installDir", 4096));
        const auto root = fs::path(required(options, "dataRoot", 4096));
        (void)directory(root);
        const auto installed = directory(target);
        const auto lease = InstallationLease(target, root, false);
        const auto cache = directory(gameCache(root, options, selection));
        if (!readJSON(cache, pendingRecord).is_null())
            reject("installation_busy", "An Epic update is awaiting publication");
        const auto previous = oldManifest(cache, selection, target, oldVersion);
        const auto snapshot = inventory(target, installed);
        const auto launcher = manifestLauncher(previous);
        const auto official = std::find_if(previous.files.begin(), previous.files.end(),
            [&](const auto& entry) { return entry.path == launcher; });
        if (official == previous.files.end() || !fileMatches(session, installed, *official))
            reject("epic_local_changes", "The original Epic launcher differs from its verified manifest");
        if (!sameTree(snapshot, inventory(target, directory(target))))
            reject("epic_local_changes", "The Epic installation changed during verification");
        capacity.required = footprintWithLocalFiles(capacity.required, snapshot, previous);
        // An update transfers only the chunks the installed build does not have.
        const auto reuse = reusableChunks(previous, artifact.manifest);
        std::set<Guid> missing;
        for (const auto& file : artifact.manifest.files)
            for (const auto& part : file.parts)
                if (!reuse.contains(part.guid)) missing.insert(part.guid);
        capacity.download = 0;
        for (const auto& guid : missing) capacity.download = addBytes(capacity.download, artifact.manifest.chunks.at(guid).downloadSize);
    }
    JSON plan = {{"store", "epic"}, {"gameID", selection.app}, {"platform", selection.platform},
                 {"variantKey", selection.platform}, {"source", "legendary_manifest"},
                 {"status", "available"}, {"reason", "manifest_sizes"}, {"verified", true},
                 {"installedBytes", capacity.installed}, {"downloadBytes", capacity.download},
                 {"requiredBytes", capacity.required}, {"buildVersion", selection.version},
                 {"manifestSHA256", artifact.digest}, {"accountDigest", hex(sha256(session.accountID()))},
                 {"declaredPrerequisite", declaredPrerequisite(artifact.manifest)},
                 {"basis", {{"selection", "fresh_full_install"}, {"dependenciesIncluded", false},
                            {"temporarySpaceIncluded", true}}}};
    if (classicRecovery) {
        plan["classicRecovery"] = std::move(recoveryPlan);
        plan["basis"]["selection"] = "classic_recovery";
    }
    return {{"plan", std::move(plan)}};
}

} // namespace ready::epic
