// SPDX-License-Identifier: GPL-3.0-only
#include "ContentProvider/AntiCheatScanner.hpp"
#include "ContentProvider/LaunchResolver.hpp"
#include "Core/StringUtils.hpp"

#include <openssl/evp.h>

#if !defined(_WIN32)
#  include <dirent.h>
#  include <fcntl.h>
#  include <sys/stat.h>
#  include <unistd.h>
#endif

#if defined(__APPLE__)
#  include <sys/syslimits.h>
#endif

#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
#include <set>
#include <unordered_map>
#include <unordered_set>

namespace readysteam::content_provider {

namespace {

bool ends_with(std::string_view s, std::string_view suffix) noexcept {
    return s.size() >= suffix.size() &&
           s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool starts_with(std::string_view s, std::string_view prefix) noexcept {
    return s.size() >= prefix.size() &&
           s.compare(0, prefix.size(), prefix) == 0;
}

bool is_skip_directory(std::string_view lower_name) noexcept {
    return lower_name == ".depotdownloader" ||
           lower_name == ".egstore" ||
           lower_name == ".readysteamstaging";
}

bool is_eac_directory(std::string_view lower_name) noexcept {
    return lower_name == "easyanticheat" || lower_name == "easyanticheat_eos";
}

bool is_eac_file(std::string_view lower_name) noexcept {
    return lower_name == "easyanticheat_eos_setup.exe" ||
           lower_name == "easyanticheat_setup.exe" ||
           lower_name == "easyanticheat_eos.exe" ||
           lower_name == "easyanticheat_x64.dll" ||
           lower_name == "easyanticheat_x64.so" ||
           lower_name == "easyanticheat_eos_x64.dll" ||
           lower_name == "easyanticheat_x86.dll";
}

bool is_battleye_file(std::string_view lower_name) noexcept {
    return lower_name == "beservice.exe" ||
           lower_name == "beservice_x64.exe" ||
           lower_name == "belauncher.exe";
}

bool is_vanguard_directory(std::string_view lower_name) noexcept {
    return lower_name == "vanguard" || lower_name == "riot vanguard";
}

bool is_vanguard_file(std::string_view lower_name) noexcept {
    return lower_name == "vgk.sys" ||
           lower_name == "vgc.exe" ||
           lower_name == "vtray.exe";
}

bool is_ricochet_directory(std::string_view lower_name) noexcept {
    return lower_name == "ricochet";
}

bool is_ricochet_file(std::string_view lower_name) noexcept {
    return lower_name == "atvi-randgrid.sys" ||
           lower_name == "randgrid.sys" ||
           starts_with(lower_name, "cod_anticheat");
}

bool is_fairfight_directory(std::string_view lower_name) noexcept {
    return lower_name == "fairfight";
}

bool is_fairfight_file(std::string_view lower_name) noexcept {
    return (starts_with(lower_name, "fairfight") &&
            (ends_with(lower_name, ".dll") || ends_with(lower_name, ".exe"))) ||
           (starts_with(lower_name, "ff_") && ends_with(lower_name, ".dll"));
}

bool is_nprotect_directory(std::string_view lower_name) noexcept {
    return lower_name == "gameguard";
}

bool is_nprotect_file(std::string_view lower_name) noexcept {
    return lower_name == "gameguard.des" ||
           lower_name == "gamemon.des" ||
           lower_name == "gamemon64.des" ||
           lower_name == "npggnt.des" ||
           lower_name == "npsc.des";
}

bool is_xigncode_directory(std::string_view lower_name) noexcept {
    return lower_name == "xigncode" || lower_name == "xigncode3";
}

bool is_xigncode_file(std::string_view lower_name) noexcept {
    return lower_name == "x3.xem" ||
           (starts_with(lower_name, "xigncode") &&
            (ends_with(lower_name, ".xem") || ends_with(lower_name, ".dll"))) ||
           (starts_with(lower_name, "xxd") && ends_with(lower_name, ".xem"));
}

bool is_known_marker_file(std::string_view lower_name) noexcept {
    return is_eac_file(lower_name) ||
           is_battleye_file(lower_name) ||
           AntiCheatScanner::is_protected_name(lower_name) ||
           is_vanguard_file(lower_name) ||
           is_ricochet_file(lower_name) ||
           is_fairfight_file(lower_name) ||
           is_nprotect_file(lower_name) ||
           is_xigncode_file(lower_name);
}

bool is_path_within_root(
    const std::filesystem::path& candidate,
    const std::filesystem::path& canonical_root) {
    auto root_it = canonical_root.begin();
    auto cand_it = candidate.begin();
    for (; root_it != canonical_root.end(); ++root_it, ++cand_it) {
        if (cand_it == candidate.end() || *root_it != *cand_it) {
            return false;
        }
    }
    return true;
}

#if !defined(_WIN32)
bool stream_sha256_fd(int fd, std::string& out_hex) {
    struct MdDeleter {
        void operator()(EVP_MD_CTX* ctx) const noexcept { EVP_MD_CTX_free(ctx); }
    };
    std::unique_ptr<EVP_MD_CTX, MdDeleter> ctx(EVP_MD_CTX_new());
    if (!ctx || EVP_DigestInit_ex(ctx.get(), EVP_sha256(), nullptr) != 1) {
        return false;
    }

    std::vector<uint8_t> buf(1024u * 1024u);
    while (true) {
        const ssize_t n = ::read(fd, buf.data(), buf.size());
        if (n < 0) {
            return false;
        }
        if (n == 0) {
            break;
        }
        if (EVP_DigestUpdate(ctx.get(), buf.data(), static_cast<size_t>(n)) != 1) {
            return false;
        }
    }

    std::array<uint8_t, 32> digest{};
    unsigned int out_len = 0;
    if (EVP_DigestFinal_ex(ctx.get(), digest.data(), &out_len) != 1 || out_len != 32u) {
        return false;
    }
    out_hex = core::hex_encode(digest, false);
    return true;
}

bool same_mtime(const struct stat& a, const struct stat& b) noexcept {
#  if defined(__APPLE__)
    return a.st_mtimespec.tv_sec == b.st_mtimespec.tv_sec &&
           a.st_mtimespec.tv_nsec == b.st_mtimespec.tv_nsec;
#  else
    return a.st_mtim.tv_sec == b.st_mtim.tv_sec &&
           a.st_mtim.tv_nsec == b.st_mtim.tv_nsec;
#  endif
}
#endif

} // namespace

bool AntiCheatScanner::is_protected_name(std::string_view lower_filename) noexcept {
    return lower_filename == "start_protected_game.exe" ||
           ends_with(lower_filename, "_eac.exe") ||
           ends_with(lower_filename, "-eac.exe") ||
           ends_with(lower_filename, "_eac_eos.exe");
}

std::optional<std::pair<std::string, std::string>> AntiCheatScanner::pinned_launcher(
    const std::filesystem::path& canonical_root,
    std::string_view relative_posix) {
#if defined(_WIN32)
    (void)canonical_root;
    (void)relative_posix;
    return std::nullopt;
#else
    std::filesystem::path resolved;
    if (!LaunchResolver::resolve_confined_path(canonical_root, relative_posix, nullptr, resolved)) {
        return std::nullopt;
    }

    const std::filesystem::path declared = canonical_root / std::filesystem::path(relative_posix);
    struct stat info{};
    if (::lstat(declared.c_str(), &info) != 0 || !S_ISREG(info.st_mode)) {
        return std::nullopt;
    }
    if (resolved != declared) {
        return std::nullopt;
    }

    LaunchArchitecture arch = LaunchArchitecture::Unknown;
    if (!LaunchResolver::inspect_pe_architecture(resolved, arch) ||
        arch != LaunchArchitecture::X86_64) {
        return std::nullopt;
    }

    const int fd = ::open(resolved.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        return std::nullopt;
    }
    struct FdGuard {
        int fd;
        ~FdGuard() { ::close(fd); }
    } guard{fd};

    struct stat observed{};
    if (::fstat(fd, &observed) != 0 ||
        !S_ISREG(observed.st_mode) ||
        observed.st_size < 1 ||
        static_cast<uint64_t>(observed.st_size) > kMaxPinnedLauncherBytes ||
        observed.st_dev != info.st_dev ||
        observed.st_ino != info.st_ino) {
        return std::nullopt;
    }

    std::string final_relative(relative_posix);
#  if defined(__APPLE__) && defined(F_GETPATH)
    char path_buf[PATH_MAX + 1]{};
    if (::fcntl(fd, F_GETPATH, path_buf) == 0) {
        std::filesystem::path actual_path(path_buf);
        if (!is_path_within_root(actual_path, canonical_root)) {
            return std::nullopt;
        }
        final_relative = actual_path.lexically_relative(canonical_root).generic_string();
    }
#  endif

    std::string sha256_hex;
    if (!stream_sha256_fd(fd, sha256_hex)) {
        return std::nullopt;
    }

    struct stat final_st{};
    if (::fstat(fd, &final_st) != 0 ||
        final_st.st_size != observed.st_size ||
        !same_mtime(final_st, observed)) {
        return std::nullopt;
    }

    return std::make_pair(std::move(final_relative), std::move(sha256_hex));
#endif
}

std::vector<AntiCheatReport> AntiCheatScanner::scan_launches(
    const std::filesystem::path& install_dir,
    std::string_view store,
    const std::vector<std::optional<AntiCheatLaunchEntry>>& entries) {
    std::set<std::string> providers;
    size_t count = 0;
    bool complete = true;
    bool protected_bootstrap = false;
    bool linux_pair = false;
    std::unordered_set<std::string> chooser_folders;

    std::error_code ec;
    const std::filesystem::path canonical_root = std::filesystem::canonical(install_dir, ec);

#if !defined(_WIN32)
    if (!ec && std::filesystem::is_directory(canonical_root, ec)) {
        struct PendingDir {
            int fd{-1};
            std::string rel;
            size_t depth{0};
        };

        const int root_fd = ::open(canonical_root.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (root_fd < 0) {
            complete = false;
        } else {
            std::vector<PendingDir> stack;
            stack.push_back({root_fd, "", 0});

            while (!stack.empty()) {
                PendingDir current = stack.back();
                stack.pop_back();

                DIR* dir = ::fdopendir(current.fd);
                if (!dir) {
                    ::close(current.fd);
                    complete = false;
                    continue;
                }

                std::vector<std::string> subdirs;
                std::vector<std::string> files;
                struct dirent* ent = nullptr;
                while ((ent = ::readdir(dir)) != nullptr) {
                    const char* name = ent->d_name;
                    if (std::strcmp(name, ".") == 0 || std::strcmp(name, "..") == 0) {
                        continue;
                    }
                    struct stat st{};
                    if (::fstatat(dirfd(dir), name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
                        complete = false;
                        continue;
                    }
                    if (S_ISDIR(st.st_mode)) {
                        subdirs.emplace_back(name);
                    } else {
                        files.emplace_back(name);
                    }
                }

                const size_t counted = subdirs.size() + files.size();
                if (count + counted > kEntryLimit) {
                    complete = false;
                    ::closedir(dir);
                    break;
                }
                count += counted;

                std::vector<PendingDir> kept_children;
                for (const std::string& dname : subdirs) {
                    const std::string key = core::ascii_tolower(dname);
                    if (is_skip_directory(key)) {
                        continue;
                    }
                    if (is_eac_directory(key)) {
                        providers.insert("easyAntiCheat");
                    }
                    if (key == "battleye") {
                        providers.insert("battlEye");
                    }
                    if (is_vanguard_directory(key)) {
                        providers.insert("vanguard");
                    }
                    if (is_ricochet_directory(key)) {
                        providers.insert("ricochet");
                    }
                    if (is_fairfight_directory(key)) {
                        providers.insert("fairFight");
                    }
                    if (is_nprotect_directory(key)) {
                        providers.insert("nProtect");
                    }
                    if (is_xigncode_directory(key)) {
                        providers.insert("xigncode");
                    }

                    if (current.depth < kDepthLimit) {
                        const int child_fd = ::openat(
                            dirfd(dir),
                            dname.c_str(),
                            O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
                        if (child_fd < 0) {
                            complete = false;
                            continue;
                        }
                        std::string child_rel = current.rel.empty()
                            ? dname
                            : (current.rel + "/" + dname);
                        kept_children.push_back({child_fd, std::move(child_rel), current.depth + 1u});
                    } else {
                        complete = false;
                    }
                }

                std::unordered_set<std::string> eac_libraries;
                size_t protected_count = 0;

                for (const std::string& fname : files) {
                    const std::string key = core::ascii_tolower(fname);
                    if (!is_known_marker_file(key)) {
                        continue;
                    }
                    struct stat fst{};
                    if (::fstatat(dirfd(dir), fname.c_str(), &fst, AT_SYMLINK_NOFOLLOW) != 0) {
                        complete = false;
                        continue;
                    }
                    if (!S_ISREG(fst.st_mode)) {
                        continue;
                    }
                    if (is_eac_file(key)) {
                        providers.insert("easyAntiCheat");
                        eac_libraries.insert(key);
                    }
                    if (is_battleye_file(key)) {
                        providers.insert("battlEye");
                    }
                    if (is_vanguard_file(key)) {
                        providers.insert("vanguard");
                    }
                    if (is_ricochet_file(key)) {
                        providers.insert("ricochet");
                    }
                    if (is_fairfight_file(key)) {
                        providers.insert("fairFight");
                    }
                    if (is_nprotect_file(key)) {
                        providers.insert("nProtect");
                    }
                    if (is_xigncode_file(key)) {
                        providers.insert("xigncode");
                    }
                    if (is_protected_name(key)) {
                        protected_bootstrap = true;
                        ++protected_count;
                        if (key != "start_protected_game.exe") {
                            providers.insert("easyAntiCheat");
                        }
                    }
                }

                if (eac_libraries.count("easyanticheat_x64.dll") > 0 &&
                    eac_libraries.count("easyanticheat_x64.so") > 0) {
                    linux_pair = true;
                }
                if (protected_count == 1u) {
                    chooser_folders.insert(current.rel.empty() ? "." : current.rel);
                }

                ::closedir(dir);
                for (auto it = kept_children.rbegin(); it != kept_children.rend(); ++it) {
                    stack.push_back(std::move(*it));
                }
            }

            for (auto& leftover : stack) {
                if (leftover.fd >= 0) {
                    ::close(leftover.fd);
                }
            }
        }
    } else {
        complete = false;
    }
#else
    (void)ec;
    complete = false;
#endif

    AntiCheatReport base_report;
    base_report.providers.assign(providers.begin(), providers.end());
    base_report.scan_complete = complete;
    base_report.protected_bootstrap = protected_bootstrap;
    base_report.linux_module_pair = linux_pair;

    const bool has_eac = providers.count("easyAntiCheat") > 0;
    const bool has_battleye = providers.count("battlEye") > 0;
    const bool eligible_store = (store == "steam" || store == "epic");

    std::unordered_map<std::string, std::optional<std::pair<std::string, std::string>>> pins;
    std::vector<AntiCheatReport> results;
    results.reserve(entries.size());

    for (const auto& opt_entry : entries) {
        AntiCheatReport r = base_report;
        if (!eligible_store || !has_eac || !opt_entry.has_value() || canonical_root.empty()) {
            results.push_back(std::move(r));
            continue;
        }

        const AntiCheatLaunchEntry& entry = *opt_entry;
        if (entry.platform != "windows" || entry.executable.empty() || entry.executable.front() != '/') {
            results.push_back(std::move(r));
            continue;
        }

        const std::filesystem::path exe_path(entry.executable);
        if (!is_path_within_root(exe_path, canonical_root)) {
            results.push_back(std::move(r));
            continue;
        }

        const std::filesystem::path rel_path = exe_path.lexically_relative(canonical_root);
        const std::string rel_posix = rel_path.generic_string();
        if (rel_posix.empty() || rel_posix == "." ||
            !core::ascii_iequals(exe_path.extension().string(), ".exe")) {
            results.push_back(std::move(r));
            continue;
        }

        bool has_parent_escape = false;
        for (const auto& part : rel_path) {
            if (part == "..") {
                has_parent_escape = true;
                break;
            }
        }
        if (has_parent_escape) {
            results.push_back(std::move(r));
            continue;
        }

        const std::string lower_name = core::ascii_tolower(exe_path.filename().string());
        if (is_eac_file(lower_name) || is_battleye_file(lower_name)) {
            results.push_back(std::move(r));
            continue;
        }

        const bool chooser = (lower_name == "launcher.exe") &&
                             base_report.protected_bootstrap &&
                             !chooser_folders.empty();

        if (!is_protected_name(lower_name)) {
            if (!base_report.scan_complete || has_battleye) {
                results.push_back(std::move(r));
                continue;
            }
            if (!chooser && (base_report.protected_bootstrap || !base_report.linux_module_pair)) {
                results.push_back(std::move(r));
                continue;
            }
        }

        auto pin_it = pins.find(rel_posix);
        if (pin_it == pins.end()) {
            pin_it = pins.emplace(rel_posix, pinned_launcher(canonical_root, rel_posix)).first;
        }

        if (pin_it->second.has_value()) {
            const auto& [pinned_rel, pinned_sha] = *pin_it->second;
            if (chooser) {
                std::string parent_folder = std::filesystem::path(pinned_rel).parent_path().generic_string();
                if (parent_folder.empty()) {
                    parent_folder = ".";
                }
                if (chooser_folders.count(parent_folder) == 0) {
                    results.push_back(std::move(r));
                    continue;
                }
            }
            r.linux_x64_launcher = pinned_rel;
            r.linux_x64_launcher_sha256 = pinned_sha;
        }

        results.push_back(std::move(r));
    }

    return results;
}

AntiCheatReport AntiCheatScanner::scan_installation(
    const std::filesystem::path& install_dir,
    std::string_view store,
    const std::optional<AntiCheatLaunchEntry>& entry) {
    return scan_launches(install_dir, store, {entry}).front();
}

} // namespace readysteam::content_provider
