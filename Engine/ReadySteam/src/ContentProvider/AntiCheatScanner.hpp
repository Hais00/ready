// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace readysteam::content_provider {

struct AntiCheatLaunchEntry {
    std::string executable;
    std::string platform;
};

struct AntiCheatReport {
    std::vector<std::string> providers;
    bool scan_complete{true};
    bool protected_bootstrap{false};
    bool linux_module_pair{false};
    std::optional<std::string> linux_x64_launcher;
    std::optional<std::string> linux_x64_launcher_sha256;
};

class AntiCheatScanner final {
public:
    static constexpr int kVersion = 4;
    static constexpr size_t kEntryLimit = 50000u;
    static constexpr size_t kDepthLimit = 12u;
    static constexpr uint64_t kMaxPinnedLauncherBytes = 512ull * 1024ull * 1024ull;

    static bool is_protected_name(std::string_view lower_filename) noexcept;

    static std::optional<std::pair<std::string, std::string>> pinned_launcher(
        const std::filesystem::path& canonical_root,
        std::string_view relative_posix);

    static std::vector<AntiCheatReport> scan_launches(
        const std::filesystem::path& install_dir,
        std::string_view store,
        const std::vector<std::optional<AntiCheatLaunchEntry>>& entries);

    static AntiCheatReport scan_installation(
        const std::filesystem::path& install_dir,
        std::string_view store,
        const std::optional<AntiCheatLaunchEntry>& entry = std::nullopt);
};

} // namespace readysteam::content_provider
