// SPDX-License-Identifier: GPL-3.0-only
#include <doctest/doctest.h>

#include "ContentProvider/AntiCheatScanner.hpp"
#include "ContentProvider/LaunchResolver.hpp"
#include "Core/Crypto.hpp"
#include "Core/StringUtils.hpp"

#include <array>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#if !defined(_WIN32)
#  include <sys/stat.h>
#endif

namespace {

using namespace readysteam;
using namespace readysteam::content_provider;

std::filesystem::path fixtures_dir() {
    return std::filesystem::path(__FILE__).parent_path().parent_path() / "Fixtures" / "manifests";
}

std::vector<uint8_t> read_bytes(const std::filesystem::path& path) {
    std::ifstream ifs(path, std::ios::binary);
    REQUIRE(ifs.good());
    return std::vector<uint8_t>(
        std::istreambuf_iterator<char>(ifs),
        std::istreambuf_iterator<char>());
}

void write_bytes(const std::filesystem::path& path, const std::vector<uint8_t>& bytes, bool executable = false) {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream ofs(path, std::ios::binary);
    REQUIRE(ofs.good());
    if (!bytes.empty()) {
        ofs.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    }
    ofs.close();
#if !defined(_WIN32)
    if (executable) {
        REQUIRE(::chmod(path.c_str(), 0755) == 0);
    }
#else
    (void)executable;
#endif
}

std::string sha256_hex(const std::vector<uint8_t>& bytes) {
    std::array<uint8_t, 32> digest{};
    REQUIRE(core::sha256(bytes, digest));
    return core::hex_encode(digest, false);
}

class TempDirGuard final {
public:
    explicit TempDirGuard(std::string_view prefix) {
        std::array<uint8_t, 8> rnd{};
        REQUIRE(core::random_bytes(rnd));
        path_ = std::filesystem::temp_directory_path() /
                (std::string(prefix) + "-" + core::hex_encode(rnd));
        std::filesystem::create_directories(path_);
        path_ = std::filesystem::canonical(path_);
    }
    ~TempDirGuard() {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }
    const std::filesystem::path& path() const noexcept { return path_; }

private:
    std::filesystem::path path_;
};

} // namespace

TEST_CASE("LaunchResolver parses Windows CRT and POSIX arguments safely") {
    std::vector<std::string> args;
    LaunchIssue issue;

    REQUIRE(LaunchResolver::parse_windows_arguments(
        R"(-windowed -name="Player \"One\"" -path=C:\Games\)", args, &issue));
    REQUIRE(args.size() == 3u);
    CHECK(args[0] == "-windowed");
    CHECK(args[1] == R"(-name=Player "One")");
    CHECK(args[2] == R"(-path=C:\Games\)");

    REQUIRE(LaunchResolver::parse_posix_arguments(
        R"(-fullscreen --title 'Ready Game' --flag="a\"b")", args, &issue));
    REQUIRE(args.size() == 4u);
    CHECK(args[0] == "-fullscreen");
    CHECK(args[1] == "--title");
    CHECK(args[2] == "Ready Game");
    CHECK(args[3] == R"(--flag=a"b)");

    CHECK_FALSE(LaunchResolver::parse_posix_arguments("--unclosed 'quote", args, &issue));
    CHECK(issue.code == "invalid_launch_metadata");
}

TEST_CASE("LaunchResolver inspects PE and Mach-O headers and rejects iOS or malformed binaries") {
    LaunchArchitecture arch = LaunchArchitecture::Unknown;
    LaunchIssue issue;

    REQUIRE(LaunchResolver::inspect_pe_architecture(fixtures_dir() / "mock_pe_x86.exe", arch, &issue));
    CHECK(arch == LaunchArchitecture::X86);

    REQUIRE(LaunchResolver::inspect_pe_architecture(fixtures_dir() / "mock_pe_x64.exe", arch, &issue));
    CHECK(arch == LaunchArchitecture::X86_64);

    REQUIRE(LaunchResolver::inspect_pe_architecture(fixtures_dir() / "mock_pe_arm64.exe", arch, &issue));
    CHECK(arch == LaunchArchitecture::Arm64);

    REQUIRE(LaunchResolver::inspect_pe_architecture(fixtures_dir() / "mock_pe_arm64ec.exe", arch, &issue));
    CHECK(arch == LaunchArchitecture::Arm64EC);

    REQUIRE(LaunchResolver::inspect_macho(fixtures_dir() / "mock_macho_arm64", arch, &issue));
    CHECK(arch == LaunchArchitecture::Arm64);

    REQUIRE(LaunchResolver::inspect_macho(fixtures_dir() / "mock_macho_x86_64", arch, &issue));
    CHECK(arch == LaunchArchitecture::X86_64);

    REQUIRE(LaunchResolver::inspect_macho(fixtures_dir() / "mock_macho_universal", arch, &issue));
    CHECK(arch == LaunchArchitecture::Universal);

    CHECK_FALSE(LaunchResolver::inspect_macho(fixtures_dir() / "mock_macho_ios", arch, &issue));
    CHECK(issue.code == "unsupported_platform");

    // Truncated PE / non-binary rejected
    TempDirGuard tmp("readysteam-bad-bin");
    const auto bad_file = tmp.path() / "not_exe.exe";
    write_bytes(bad_file, {'N', 'O', 'P', 'E'});
    CHECK_FALSE(LaunchResolver::inspect_pe_architecture(bad_file, arch, &issue));
    CHECK(issue.code == "invalid_launch_binary");
    CHECK_FALSE(LaunchResolver::inspect_macho(bad_file, arch, &issue));
    CHECK(issue.code == "invalid_launch_binary");
}

TEST_CASE("LaunchResolver enforces strict path confinement and rejects symlink escapes") {
    TempDirGuard tmp("readysteam-launch-confine");
    TempDirGuard outside("readysteam-launch-outside");

    const auto x64_pe = read_bytes(fixtures_dir() / "mock_pe_x64.exe");
    write_bytes(tmp.path() / "Win64/Game.exe", x64_pe);
    write_bytes(outside.path() / "Evil.exe", x64_pe);

    std::filesystem::path resolved;
    LaunchIssue issue;

    // Case-insensitive match inside root
    REQUIRE(LaunchResolver::resolve_confined_path(
        tmp.path(), "win64\\game.exe", nullptr, resolved, &issue));
    CHECK(resolved == (tmp.path() / "Win64/Game.exe"));

    // Reject absolute, drive, URL, and .. traversal
    for (std::string_view bad : {"/bin/sh", "C:\\Game.exe", "https://example.com/a", "../outside/Evil.exe"}) {
        CHECK_FALSE(LaunchResolver::resolve_confined_path(tmp.path(), bad, nullptr, resolved, &issue));
        CHECK(issue.code == "unsafe_launch_path");
    }

#if !defined(_WIN32)
    // Reject symlink escaping outside install_dir
    std::filesystem::create_symlink(outside.path() / "Evil.exe", tmp.path() / "Escape.exe");
    CHECK_FALSE(LaunchResolver::resolve_confined_path(tmp.path(), "Escape.exe", nullptr, resolved, &issue));
    CHECK(issue.code == "unsafe_launch_path");

    // Reject symlinked binary in PICS launch resolution
    const auto res = LaunchResolver::resolve_steam_launches(
        tmp.path(),
        LaunchPlatform::Windows,
        {SteamLaunchEntry{"Escape.exe", "", "", "default", "Evil", "windows", "64"}});
    CHECK_FALSE(res.installed_variant.has_value());
    CHECK(res.launch_selection_required);
    REQUIRE(res.launch_issues.size() == 1u);
    CHECK(res.launch_issues[0].code == "unsafe_launch_path");
#endif
}

TEST_CASE("LaunchResolver resolves PICS Steam entries without guessing arbitrary executables") {
    TempDirGuard tmp("readysteam-launch-pics");
    const auto pe64 = read_bytes(fixtures_dir() / "mock_pe_x64.exe");
    write_bytes(tmp.path() / "Win64/Game.exe", pe64);
    write_bytes(tmp.path() / "Win64/Option.exe", pe64);
    write_bytes(tmp.path() / "Unreferenced.exe", pe64);

    // No PICS launch entries -> never infer Unreferenced.exe!
    {
        const auto empty_res = LaunchResolver::resolve_steam_launches(
            tmp.path(), LaunchPlatform::Windows, {});
        CHECK_FALSE(empty_res.installed_variant.has_value());
        CHECK(empty_res.launch_candidates.empty());
        CHECK(empty_res.launch_selection_required);
    }

    // Tool entries ignored; "none" & "default" & "option" resolved; %command% rejected
    std::vector<SteamLaunchEntry> entries = {
        {"OnlyMac.app", "", "", "default", "Mac", "macos", ""},
        {"Win64/Game.exe", "%command% --bad", "", "default", "Template", "windows", "64"},
        {"Win64/Option.exe", "", "", "tool", "Tool", "windows", ""},
        {"Win64/Option.exe", "", "", "option", "Option", "windows", "64"},
        {"Win64/game.exe", "-windowed", "Win64", "none", "Play", "windows", "64"},
        {"Win64/Game.exe", "-windowed", "Win64", "default", "Play", "windows", "64"},
    };

    const auto res = LaunchResolver::resolve_steam_launches(
        tmp.path(), LaunchPlatform::Windows, entries);
    REQUIRE(res.installed_variant.has_value());
    CHECK_FALSE(res.launch_selection_required);
    CHECK(res.installed_variant->executable == (tmp.path() / "Win64/Game.exe").string());
    CHECK(res.installed_variant->architecture == "x86_64");
    CHECK(res.installed_variant->arguments == std::vector<std::string>{"-windowed"});
    CHECK(res.installed_variant->primary);
    // "none" and "default" with identical exe+args+cwd deduplicate into 1 candidate + Option.exe = 2
    CHECK(res.launch_candidates.size() == 2u);
}

TEST_CASE("LaunchResolver resolves macOS .app bundles and rejects iOS bundles") {
    TempDirGuard tmp("readysteam-launch-macos");
    const auto arm64_bin = read_bytes(fixtures_dir() / "mock_macho_arm64");
    const auto ios_bin = read_bytes(fixtures_dir() / "mock_macho_ios");

    const std::string mac_plist =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<plist version=\"1.0\"><dict>\n"
        "<key>CFBundlePackageType</key><string>APPL</string>\n"
        "<key>CFBundleExecutable</key><string>ReadyGame</string>\n"
        "</dict></plist>\n";
    write_bytes(
        tmp.path() / "ReadyGame.app/Contents/Info.plist",
        std::vector<uint8_t>(mac_plist.begin(), mac_plist.end()));
    write_bytes(tmp.path() / "ReadyGame.app/Contents/MacOS/ReadyGame", arm64_bin, true);

    const std::string ios_plist =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<plist version=\"1.0\"><dict>\n"
        "<key>LSRequiresIPhoneOS</key><true/>\n"
        "<key>CFBundleExecutable</key><string>iOSGame</string>\n"
        "</dict></plist>\n";
    write_bytes(
        tmp.path() / "iOSGame.app/Contents/Info.plist",
        std::vector<uint8_t>(ios_plist.begin(), ios_plist.end()));
    write_bytes(tmp.path() / "iOSGame.app/Contents/MacOS/iOSGame", ios_bin, true);

    // Verified bundle fallback with no PICS launch entries
    const auto mac_res = LaunchResolver::resolve_steam_launches(
        tmp.path(), LaunchPlatform::MacOS, {}, {"ReadyGame.app"});
    REQUIRE(mac_res.installed_variant.has_value());
    CHECK(mac_res.installed_variant->architecture == "arm64");
    CHECK(mac_res.installed_variant->source == "steam:verified-depot-bundle");

    // iOS bundle must be rejected
    const auto ios_res = LaunchResolver::resolve_steam_launches(
        tmp.path(),
        LaunchPlatform::MacOS,
        {SteamLaunchEntry{"iOSGame.app", "", "", "default", "iOS", "macos", ""}});
    CHECK_FALSE(ios_res.installed_variant.has_value());
    REQUIRE(ios_res.launch_issues.size() == 1u);
    CHECK(ios_res.launch_issues[0].code == "unsupported_platform");
}

TEST_CASE("AntiCheatScanner matches test_installation_anticheat expectations and detects all providers") {
    TempDirGuard root("readysteam-anticheat");
    const auto pe64 = read_bytes(fixtures_dir() / "mock_pe_x64.exe");

    const std::string launcher_rel = "Binaries/Win64/Example_EAC.exe";
    const auto launcher = root.path() / launcher_rel;
    write_bytes(launcher, pe64);

    const auto chooser = launcher.parent_path() / "Launcher.exe";
    AntiCheatLaunchEntry chooser_entry{chooser.string(), "windows"};

    // Missing chooser executable is not pinned
    CHECK_FALSE(AntiCheatScanner::scan_installation(root.path(), "epic", chooser_entry)
                    .linux_x64_launcher.has_value());

    std::vector<uint8_t> chooser_bytes = pe64;
    const std::string suffix = "store chooser";
    chooser_bytes.insert(chooser_bytes.end(), suffix.begin(), suffix.end());
    write_bytes(chooser, chooser_bytes);

    const auto unrelated = root.path() / "Launcher.exe";
    write_bytes(unrelated, pe64);

    for (std::string_view store : {"steam", "epic"}) {
        const auto reports = AntiCheatScanner::scan_launches(
            root.path(),
            store,
            {
                chooser_entry,
                AntiCheatLaunchEntry{launcher.string(), "windows"},
                AntiCheatLaunchEntry{unrelated.string(), "windows"},
                std::nullopt,
            });
        REQUIRE(reports.size() == 4u);
        CHECK(reports[0].providers == std::vector<std::string>{"easyAntiCheat"});
        CHECK(reports[0].scan_complete);
        CHECK(reports[0].linux_x64_launcher == std::optional<std::string>("Binaries/Win64/Launcher.exe"));
        CHECK(reports[0].linux_x64_launcher_sha256 == std::optional<std::string>(sha256_hex(chooser_bytes)));

        CHECK(reports[1].linux_x64_launcher == std::optional<std::string>(launcher_rel));
        CHECK(reports[1].linux_x64_launcher_sha256 == std::optional<std::string>(sha256_hex(pe64)));

        CHECK_FALSE(reports[2].linux_x64_launcher.has_value());
        CHECK_FALSE(reports[3].linux_x64_launcher.has_value());
    }

    // Store "gog" does not pin linux_x64_launcher
    CHECK_FALSE(AntiCheatScanner::scan_installation(root.path(), "gog", chooser_entry)
                    .linux_x64_launcher.has_value());

    // Multiple protected launchers in same folder disable Launcher.exe chooser pinning
    const auto other_eac = launcher.parent_path() / "Other_EAC.exe";
    write_bytes(other_eac, pe64);
    CHECK_FALSE(AntiCheatScanner::scan_installation(root.path(), "epic", chooser_entry)
                    .linux_x64_launcher.has_value());
    std::filesystem::remove(other_eac);

    // Non-PE chooser rejected
    write_bytes(chooser, {'b', 'a', 'd'});
    CHECK_FALSE(AntiCheatScanner::scan_installation(root.path(), "epic", chooser_entry)
                    .linux_x64_launcher.has_value());
    write_bytes(chooser, chooser_bytes);

#if !defined(_WIN32)
    // Symlinked launcher rejected
    const auto outside_exe = launcher.parent_path() / "outside.exe";
    std::filesystem::rename(launcher, outside_exe);
    std::filesystem::create_symlink(outside_exe, launcher);
    CHECK_FALSE(AntiCheatScanner::scan_installation(root.path(), "epic", chooser_entry)
                    .linux_x64_launcher.has_value());
    std::filesystem::remove(launcher);
    std::filesystem::rename(outside_exe, launcher);
#endif

    // Separate installation: start_protected_game, linuxModulePair, and BattlEye suppression
    TempDirGuard title("readysteam-anticheat-title");
    const auto ordinary = title.path() / "Game.exe";
    write_bytes(ordinary, pe64);
    write_bytes(title.path() / "EasyAntiCheat_EOS_Setup.exe", pe64);
    AntiCheatLaunchEntry ordinary_entry{ordinary.string(), "windows"};

    CHECK_FALSE(AntiCheatScanner::scan_installation(title.path(), "epic", ordinary_entry)
                    .linux_x64_launcher.has_value());

    const auto protected_exe = title.path() / "start_protected_game.exe";
    write_bytes(protected_exe, pe64);
    const auto protected_report = AntiCheatScanner::scan_installation(
        title.path(), "steam", AntiCheatLaunchEntry{protected_exe.string(), "windows"});
    CHECK(protected_report.protected_bootstrap);
    CHECK(protected_report.linux_x64_launcher == std::optional<std::string>("start_protected_game.exe"));

    std::filesystem::remove(protected_exe);
    write_bytes(title.path() / "easyanticheat_x64.dll", {});
    write_bytes(title.path() / "easyanticheat_x64.so", {});
    const auto pair_report = AntiCheatScanner::scan_installation(title.path(), "steam", ordinary_entry);
    CHECK(pair_report.linux_module_pair);
    CHECK(pair_report.linux_x64_launcher == std::optional<std::string>("Game.exe"));

    std::filesystem::create_directories(title.path() / "BattlEye");
    const auto be_report = AntiCheatScanner::scan_installation(title.path(), "epic", ordinary_entry);
    CHECK_FALSE(be_report.linux_x64_launcher.has_value());
    CHECK(std::find(be_report.providers.begin(), be_report.providers.end(), "battlEye") !=
          be_report.providers.end());

    // Additional providers: Vanguard, Ricochet, FairFight, nProtect, XIGNCODE
    TempDirGuard multi("readysteam-anticheat-multi");
    write_bytes(multi.path() / "vgk.sys", {1});
    write_bytes(multi.path() / "atvi-randgrid.sys", {1});
    std::filesystem::create_directories(multi.path() / "FairFight");
    write_bytes(multi.path() / "GameGuard.des", {1});
    write_bytes(multi.path() / "x3.xem", {1});

    const auto multi_report = AntiCheatScanner::scan_installation(multi.path(), "steam");
    CHECK(multi_report.scan_complete);
    CHECK(multi_report.providers == std::vector<std::string>{
        "fairFight", "nProtect", "ricochet", "vanguard", "xigncode"});
}
