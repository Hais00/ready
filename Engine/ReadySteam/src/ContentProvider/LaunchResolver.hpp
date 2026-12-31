// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace readysteam::content_provider {

enum class LaunchPlatform {
    Windows,
    MacOS,
};

enum class LaunchArchitecture {
    Unknown,
    X86,
    X86_64,
    Arm64,
    Arm64EC,
    Universal,
};

std::string_view to_string(LaunchPlatform platform) noexcept;
std::string_view to_string(LaunchArchitecture arch) noexcept;

struct SteamLaunchEntry {
    std::string executable;
    std::string arguments;
    std::string working_dir;
    std::string launch_type;
    std::string description;
    std::string os_list;
    std::string os_arch;
};

struct LaunchIssue {
    std::string source;
    std::string code;
    std::string message;
};

struct LaunchCandidate {
    std::string id;
    std::string platform;
    std::string architecture;
    std::string executable;
    std::vector<std::string> arguments;
    std::string working_directory;
    std::string source;
    bool primary{false};
    std::string label;
    bool installed{true};
    std::string verification;
};

struct LaunchResolutionResult {
    std::optional<LaunchCandidate> installed_variant;
    std::string working_directory;
    std::vector<LaunchCandidate> launch_candidates;
    std::vector<LaunchIssue> launch_issues;
    bool launch_selection_required{true};
};

class LaunchResolver final {
public:
    static bool parse_windows_arguments(
        std::string_view command,
        std::vector<std::string>& out_args,
        LaunchIssue* out_issue = nullptr);

    static bool parse_posix_arguments(
        std::string_view command,
        std::vector<std::string>& out_args,
        LaunchIssue* out_issue = nullptr);

    static bool resolve_confined_path(
        const std::filesystem::path& canonical_root,
        std::string_view raw_value,
        const std::filesystem::path* default_path,
        std::filesystem::path& out_path,
        LaunchIssue* out_issue = nullptr);

    static bool inspect_pe_architecture(
        const std::filesystem::path& exe_path,
        LaunchArchitecture& out_arch,
        LaunchIssue* out_issue = nullptr);

    static bool inspect_macho(
        const std::filesystem::path& exe_path,
        LaunchArchitecture& out_arch,
        LaunchIssue* out_issue = nullptr);

    static LaunchResolutionResult resolve_steam_launches(
        const std::filesystem::path& install_dir,
        LaunchPlatform platform,
        const std::vector<SteamLaunchEntry>& pics_launches,
        const std::vector<std::string>& verified_bundles = {},
        bool require_executable_permission = true);
};

} // namespace readysteam::content_provider
