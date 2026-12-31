// SPDX-License-Identifier: GPL-3.0-only
#include "GameIntegration/HostCoordinator.hpp"

#include "Core/Crypto.hpp"
#include "Core/StringUtils.hpp"
#include "GameIntegration/ResidentControl.hpp"

#include <openssl/crypto.h>

#include <array>
#include <cctype>
#include <charconv>
#include <filesystem>
#include <limits>
#include <sstream>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#  include <userenv.h>
#endif

namespace readysteam::game_integration {

namespace {

class CredentialCleanseGuard final {
public:
    explicit CredentialCleanseGuard(RdyAuth1Credential* cred) noexcept : cred_(cred) {}
    ~CredentialCleanseGuard() {
        cleanse_now();
    }
    void cleanse_now() noexcept {
        if (cred_ != nullptr) {
            cred_->clear_secrets();
        }
    }

private:
    RdyAuth1Credential* cred_{nullptr};
};

bool declared_arch_matches(std::string_view declared_raw, content_provider::LaunchArchitecture arch) {
    const std::string s = core::ascii_tolower(core::trim(declared_raw));
    if (s.empty()) {
        return true;
    }
    using LA = content_provider::LaunchArchitecture;
    if (s == "32" || s == "x86") {
        return arch == LA::X86;
    }
    if (s == "64") {
        return arch == LA::X86_64 || arch == LA::Arm64 || arch == LA::Arm64EC || arch == LA::Universal;
    }
    if (s == "x86_64" || s == "x64") {
        return arch == LA::X86_64 || arch == LA::Universal;
    }
    if (s == "arm64") {
        return arch == LA::Arm64 || arch == LA::Universal;
    }
    if (s == "arm64ec") {
        return arch == LA::Arm64EC;
    }
    return false;
}

bool parse_u8_strict(std::string_view s, uint8_t& out) noexcept {
    if (s.empty() || s.size() > 3) {
        return false;
    }
    for (char c : s) {
        if (c < '0' || c > '9') {
            return false;
        }
    }
    uint32_t v = 0;
    const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (ec != std::errc{} || ptr != s.data() + s.size() || v > 255u) {
        return false;
    }
    out = static_cast<uint8_t>(v);
    return true;
}

bool hex_byte(char hi, char lo, uint8_t& out) noexcept {
    auto nib = [](char c, uint8_t& v) noexcept -> bool {
        if (c >= '0' && c <= '9') { v = static_cast<uint8_t>(c - '0'); return true; }
        if (c >= 'a' && c <= 'f') { v = static_cast<uint8_t>(10 + (c - 'a')); return true; }
        if (c >= 'A' && c <= 'F') { v = static_cast<uint8_t>(10 + (c - 'A')); return true; }
        return false;
    };
    uint8_t a = 0, b = 0;
    if (!nib(hi, a) || !nib(lo, b)) {
        return false;
    }
    out = static_cast<uint8_t>((a << 4) | b);
    return true;
}

bool is_valid_research_registry_selector(std::string_view selector) noexcept {
    constexpr std::string_view kPrefix = R"(Software\Ready\NativeHostResearch\)";
    if (selector.size() != kPrefix.size() + 32) {
        return false;
    }
    if (selector.substr(0, kPrefix.size()) != kPrefix) {
        return false;
    }
    return ResidentControlCodec::is_valid_hex_uuid32(selector.substr(kPrefix.size()));
}

#if defined(_WIN32)
std::wstring utf8_to_wide(std::string_view s) {
    if (s.empty()) return {};
    const int needed = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring w(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), needed);
    return w;
}

bool is_running_under_wine() noexcept {
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    return ntdll != nullptr && GetProcAddress(ntdll, "wine_get_version") != nullptr;
}

bool is_appcontainer_token() noexcept {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        return false;
    }
    DWORD is_ac = 0;
    DWORD needed = 0;
    const BOOL ok = GetTokenInformation(token, TokenIsAppContainer, &is_ac, sizeof(is_ac), &needed);
    CloseHandle(token);
    return ok && is_ac != 0;
}

bool open_isolated_registry_root(
    const PrivateBoundaryConfig& config,
    REGSAM access,
    HKEY& out_root,
    bool& out_should_close,
    std::string& out_error_code) noexcept {
    out_root = nullptr;
    out_should_close = false;
    if (config.wine_boundary_selected) {
        if (!is_running_under_wine()) {
            out_error_code = "wine_runtime_required";
            return false;
        }
        // Under Wine's isolated prefix HKCU, open a fresh HKCU handle (never RegOverridePredefKey).
        if (RegOpenKeyExW(HKEY_CURRENT_USER, nullptr, 0, access, &out_root) != ERROR_SUCCESS) {
            out_error_code = "wine_registry_open_failed";
            return false;
        }
        out_should_close = true;
        return true;
    }

    if (!config.private_registry_selector.empty()) {
        if (!is_valid_research_registry_selector(config.private_registry_selector)) {
            out_error_code = "private_registry_selector_invalid";
            return false;
        }
        const std::wstring wsub = utf8_to_wide(config.private_registry_selector);
        if (RegOpenKeyExW(HKEY_CURRENT_USER, wsub.c_str(), 0, access, &out_root) != ERROR_SUCCESS) {
            out_error_code = "private_registry_missing";
            return false;
        }
        out_should_close = true;
        return true;
    }

    if (!is_appcontainer_token()) {
        out_error_code = "appcontainer_required";
        return false;
    }

    // Dynamically resolve GetAppContainerRegistryLocation from userenv.dll to keep link clean.
    using GetAcRegFn = HRESULT(WINAPI*)(REGSAM, PHKEY);
    HMODULE userenv = LoadLibraryW(L"userenv.dll");
    if (userenv == nullptr) {
        out_error_code = "private_registry_unavailable";
        return false;
    }
    auto fn = reinterpret_cast<GetAcRegFn>(GetProcAddress(userenv, "GetAppContainerRegistryLocation"));
    if (fn == nullptr || FAILED(fn(access, &out_root)) || out_root == nullptr) {
        FreeLibrary(userenv);
        out_error_code = "private_registry_unavailable";
        return false;
    }
    FreeLibrary(userenv);
    out_should_close = true;
    return true;
}
#endif

} // namespace

ArchitectureCompatibilityResult HostCoordinator::check_architecture_compatibility(
    content_provider::LaunchPlatform platform,
    HostRuntimeArch host_arch,
    content_provider::LaunchArchitecture game_arch,
    bool allow_rosetta_x64,
    bool allow_fex_translation,
    std::string_view declared_os_arch) {
    using LA = content_provider::LaunchArchitecture;
    using LP = content_provider::LaunchPlatform;

    ArchitectureCompatibilityResult res;
    res.binary_arch = game_arch;

    if (game_arch == LA::Unknown || host_arch == HostRuntimeArch::Unknown) {
        res.reason_code = "unknown_architecture";
        return res;
    }
    if (!declared_arch_matches(declared_os_arch, game_arch)) {
        res.reason_code = "declared_os_arch_mismatch";
        return res;
    }

    if (platform == LP::MacOS) {
        if (game_arch == LA::X86 || game_arch == LA::Arm64EC) {
            res.reason_code = "unsupported_macos_architecture";
            return res;
        }
        if (host_arch == HostRuntimeArch::Arm64) {
            if (game_arch == LA::Arm64 || game_arch == LA::Universal) {
                res.compatible = true;
                res.required_provider_bits = 64;
                res.reason_code = "ok";
                return res;
            }
            if (game_arch == LA::X86_64) {
                if (allow_rosetta_x64) {
                    res.compatible = true;
                    res.required_provider_bits = 64;
                    res.reason_code = "ok_rosetta";
                } else {
                    res.reason_code = "rosetta_disabled";
                }
                return res;
            }
        } else if (host_arch == HostRuntimeArch::X86_64) {
            if (game_arch == LA::X86_64 || game_arch == LA::Universal) {
                res.compatible = true;
                res.required_provider_bits = 64;
                res.reason_code = "ok";
                return res;
            }
            res.reason_code = "arm64_binary_on_x86_64_host";
            return res;
        }
        res.reason_code = "incompatible_host_architecture";
        return res;
    }

    // LaunchPlatform::Windows (native Windows or Wine + FEX / WoW64)
    if (game_arch == LA::Universal) {
        res.reason_code = "invalid_pe_architecture";
        return res;
    }

    switch (host_arch) {
        case HostRuntimeArch::X86:
            if (game_arch == LA::X86) {
                res.compatible = true;
                res.required_provider_bits = 32;
                res.reason_code = "ok";
            } else {
                res.reason_code = "64bit_game_on_32bit_host";
            }
            return res;

        case HostRuntimeArch::X86_64:
            if (game_arch == LA::X86_64) {
                res.compatible = true;
                res.required_provider_bits = 64;
                res.reason_code = "ok";
            } else if (game_arch == LA::X86) {
                res.compatible = true;
                res.required_provider_bits = 32;
                res.reason_code = "ok_wow64";
            } else {
                res.reason_code = "arm_pe_on_x86_64_host";
            }
            return res;

        case HostRuntimeArch::Arm64EC:
            if (game_arch == LA::Arm64EC || game_arch == LA::X86_64) {
                res.compatible = true;
                res.required_provider_bits = 64;
                res.reason_code = "ok";
            } else if (game_arch == LA::X86) {
                res.compatible = true;
                res.required_provider_bits = 32;
                res.reason_code = "ok_wow64";
            } else {
                res.reason_code = "arm64_pe_on_arm64ec_host";
            }
            return res;

        case HostRuntimeArch::Arm64:
            if (game_arch == LA::Arm64 || game_arch == LA::Arm64EC) {
                res.compatible = true;
                res.required_provider_bits = 64;
                res.reason_code = "ok";
            } else if (game_arch == LA::X86_64) {
                if (allow_fex_translation) {
                    res.compatible = true;
                    res.required_provider_bits = 64;
                    res.reason_code = "ok_fex";
                } else {
                    res.reason_code = "fex_translation_disabled";
                }
            } else if (game_arch == LA::X86) {
                if (allow_fex_translation) {
                    res.compatible = true;
                    res.required_provider_bits = 32;
                    res.reason_code = "ok_fex_wow64";
                } else {
                    res.reason_code = "fex_translation_disabled";
                }
            }
            return res;

        case HostRuntimeArch::Unknown:
        default:
            res.reason_code = "unknown_host_architecture";
            return res;
    }
}

ArchitectureCompatibilityResult HostCoordinator::inspect_and_check_executable(
    const std::filesystem::path& install_dir,
    const std::filesystem::path& exe_path,
    content_provider::LaunchPlatform platform,
    HostRuntimeArch host_arch,
    bool allow_rosetta_x64,
    bool allow_fex_translation,
    std::string_view declared_os_arch) {
    ArchitectureCompatibilityResult res;

    std::error_code ec;
    const auto canonical_root = std::filesystem::canonical(install_dir, ec);
    if (ec || !std::filesystem::is_directory(canonical_root, ec)) {
        res.reason_code = "invalid_install_directory";
        return res;
    }

    std::filesystem::path confined_exe;
    if (exe_path.is_absolute()) {
        const auto canon_exe = std::filesystem::canonical(exe_path, ec);
        if (ec) {
            res.reason_code = "missing_launch_binary";
            return res;
        }
        auto root_it = canonical_root.begin();
        auto exe_it = canon_exe.begin();
        for (; root_it != canonical_root.end(); ++root_it, ++exe_it) {
            if (exe_it == canon_exe.end() || *root_it != *exe_it) {
                res.reason_code = "unsafe_launch_path";
                return res;
            }
        }
        confined_exe = canon_exe;
    } else {
        content_provider::LaunchIssue issue;
        if (!content_provider::LaunchResolver::resolve_confined_path(
                canonical_root, exe_path.generic_string(), nullptr, confined_exe, &issue)) {
            res.reason_code = issue.code.empty() ? "unsafe_launch_path" : issue.code;
            return res;
        }
    }

    content_provider::LaunchArchitecture binary_arch = content_provider::LaunchArchitecture::Unknown;
    content_provider::LaunchIssue issue;
    const bool ok = (platform == content_provider::LaunchPlatform::Windows)
        ? content_provider::LaunchResolver::inspect_pe_architecture(confined_exe, binary_arch, &issue)
        : content_provider::LaunchResolver::inspect_macho(confined_exe, binary_arch, &issue);
    if (!ok) {
        res.reason_code = issue.code.empty() ? "invalid_launch_binary" : issue.code;
        return res;
    }

    return check_architecture_compatibility(
        platform,
        host_arch,
        binary_arch,
        allow_rosetta_x64,
        allow_fex_translation,
        declared_os_arch);
}

OfficialClientFallbackResult HostCoordinator::evaluate_official_client_fallback(
    const OfficialClientFallbackRequest& request) {
    OfficialClientFallbackResult res;
    if (request.publisher_requires_official_client) {
        res.fallback_required = true;
        res.requirement = OfficialClientRequirement::PublisherRequiresOfficialClient;
        res.reason_code = "publisher_requires_official_client";
        return res;
    }
    if (request.ceg_or_steamstub_detected) {
        res.fallback_required = true;
        res.requirement = OfficialClientRequirement::CegOrSteamStubDrm;
        res.reason_code = "drm_requires_official_client";
        return res;
    }
    if (!request.anti_cheat_report.providers.empty() ||
        request.anti_cheat_report.protected_bootstrap) {
        res.fallback_required = true;
        res.requirement = OfficialClientRequirement::ProtectedAntiCheat;
        res.reason_code = "protected_anti_cheat";
        return res;
    }
    if (!request.anti_cheat_report.scan_complete) {
        res.fallback_required = true;
        res.requirement = OfficialClientRequirement::AntiCheatScanIncomplete;
        res.reason_code = "anti_cheat_scan_incomplete";
        return res;
    }
    if (request.unsupported_native_abi) {
        res.fallback_required = true;
        res.requirement = OfficialClientRequirement::UnsupportedNativeAbi;
        res.reason_code = "unsupported_native_abi";
        return res;
    }
    return res;
}

bool HostCoordinator::is_valid_private_ip_override(std::string_view ip, bool wine_mode) noexcept {
    // Expect "10.253.a.b" (Wine) or "10.254.a.b" (POSIX), 1 <= a,b <= 254.
    const std::string_view expected_prefix = wine_mode ? "10.253." : "10.254.";
    if (ip.size() <= expected_prefix.size() ||
        ip.substr(0, expected_prefix.size()) != expected_prefix) {
        return false;
    }
    const std::string_view tail = ip.substr(expected_prefix.size());
    const size_t dot = tail.find('.');
    if (dot == std::string_view::npos || tail.find('.', dot + 1) != std::string_view::npos) {
        return false;
    }
    uint8_t a = 0, b = 0;
    if (!parse_u8_strict(tail.substr(0, dot), a) ||
        !parse_u8_strict(tail.substr(dot + 1), b)) {
        return false;
    }
    return a >= 1 && a <= 254 && b >= 1 && b <= 254;
}

std::string HostCoordinator::derive_private_ip_override(std::string_view hex_seed_32, bool wine_mode) {
    uint8_t a_raw = 0;
    uint8_t b_raw = 0;
    if (hex_seed_32.size() < 4 ||
        !hex_byte(hex_seed_32[0], hex_seed_32[1], a_raw) ||
        !hex_byte(hex_seed_32[2], hex_seed_32[3], b_raw)) {
        return {};
    }
    const unsigned a = 1u + (static_cast<unsigned>(a_raw) % 254u);
    const unsigned b = 1u + (static_cast<unsigned>(b_raw) % 254u);
    std::ostringstream oss;
    oss << (wine_mode ? "10.253." : "10.254.") << a << '.' << b;
    return oss.str();
}

bool HostCoordinator::is_disjoint_login_id(uint32_t desktop_login_id, uint32_t host_login_id) noexcept {
    if (host_login_id == 0) {
        return false;
    }
    if (desktop_login_id != 0 && host_login_id == desktop_login_id) {
        return false;
    }
    return true;
}

uint32_t HostCoordinator::derive_disjoint_login_id(
    uint32_t desktop_login_id,
    std::string_view hex_seed) noexcept {
    std::array<uint8_t, 32> digest{};
    core::sha256(
        std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(hex_seed.data()), hex_seed.size()),
        digest);
    uint32_t candidate =
        (static_cast<uint32_t>(digest[0]) << 24) |
        (static_cast<uint32_t>(digest[1]) << 16) |
        (static_cast<uint32_t>(digest[2]) << 8) |
        static_cast<uint32_t>(digest[3]);
    candidate &= 0x7FFFFFFFu;
    if (candidate == 0) {
        candidate = 1;
    }
    if (candidate == desktop_login_id) {
        candidate = (candidate ^ 0x01010101u) & 0x7FFFFFFFu;
        if (candidate == 0) {
            candidate = 2;
        }
    }
    return candidate;
}

bool HostCoordinator::validate_private_boundary(
    const PrivateBoundaryConfig& config,
    std::string& out_error_code) {
    out_error_code.clear();

    if (config.wine_boundary_selected) {
        if (!config.private_registry_selector.empty()) {
            out_error_code = "private_registry_forbidden_in_wine_boundary";
            return false;
        }
        if (!ResidentControlCodec::is_valid_ipc_namespace(config.ipc_namespace)) {
            out_error_code = "invalid_ipc_namespace";
            return false;
        }
        if (!ResidentControlCodec::is_valid_hex_uuid32(config.wine_prefix_nonce)) {
            out_error_code = "invalid_wine_prefix_nonce";
            return false;
        }
        if (config.wine_state_root.empty()) {
            out_error_code = "invalid_wine_state_root";
            return false;
        }
    } else {
        if (!config.ipc_namespace.empty() &&
            !ResidentControlCodec::is_valid_ipc_namespace(config.ipc_namespace) &&
            !ResidentControlCodec::is_valid_hex_uuid32(config.ipc_namespace)) {
            out_error_code = "invalid_ipc_namespace";
            return false;
        }
        if (!config.private_registry_selector.empty() &&
            !is_valid_research_registry_selector(config.private_registry_selector)) {
            out_error_code = "private_registry_selector_invalid";
            return false;
        }
    }

    if (!config.private_ip_override.empty() &&
        !is_valid_private_ip_override(config.private_ip_override, config.wine_boundary_selected)) {
        out_error_code = "invalid_private_ip_override";
        return false;
    }

    if (config.host_login_id != 0 &&
        !is_disjoint_login_id(config.desktop_login_id, config.host_login_id)) {
        out_error_code = "colliding_login_id";
        return false;
    }

    return true;
}

bool HostCoordinator::configure_isolated_registry(
    const PrivateBoundaryConfig& config,
    std::string_view client_dll_path,
    uint32_t host_pid,
    std::string& out_error_code) {
    out_error_code.clear();
    if (!validate_private_boundary(config, out_error_code)) {
        return false;
    }
    if (client_dll_path.empty() || host_pid == 0) {
        out_error_code = "invalid_registry_arguments";
        return false;
    }

#if defined(_WIN32)
    HKEY root = nullptr;
    bool close_root = false;
    if (!open_isolated_registry_root(config, KEY_ALL_ACCESS, root, close_root, out_error_code)) {
        return false;
    }

    struct KeyGuard {
        HKEY key{nullptr};
        bool close{false};
        ~KeyGuard() {
            if (close && key != nullptr) RegCloseKey(key);
        }
    } root_guard{root, close_root};

    std::string state_root = config.wine_boundary_selected
        ? config.wine_state_root
        : std::filesystem::path(client_dll_path).parent_path().string();
    if (config.wine_boundary_selected) {
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::path(state_root), ec);
    }
    std::string steam_path = state_root;
    std::replace(steam_path.begin(), steam_path.end(), '\\', '/');
    const std::wstring wsteam_path = utf8_to_wide(steam_path);
    const std::wstring wclient = utf8_to_wide(client_dll_path);

    HKEY steam_key = nullptr;
    if (RegCreateKeyExW(
            root, L"Software\\Valve\\Steam", 0, nullptr, REG_OPTION_NON_VOLATILE,
            KEY_WRITE, nullptr, &steam_key, nullptr) != ERROR_SUCCESS) {
        out_error_code = "private_registry_write_failed";
        return false;
    }
    const LSTATUS set_path_st = RegSetValueExW(
        steam_key, L"SteamPath", 0, REG_SZ,
        reinterpret_cast<const BYTE*>(wsteam_path.c_str()),
        static_cast<DWORD>((wsteam_path.size() + 1) * sizeof(wchar_t)));
    RegCloseKey(steam_key);
    if (set_path_st != ERROR_SUCCESS) {
        out_error_code = "private_registry_write_failed";
        return false;
    }

    HKEY active_key = nullptr;
    if (RegCreateKeyExW(
            root, L"Software\\Valve\\Steam\\ActiveProcess", 0, nullptr, REG_OPTION_NON_VOLATILE,
            KEY_WRITE, nullptr, &active_key, nullptr) != ERROR_SUCCESS) {
        out_error_code = "private_registry_write_failed";
        return false;
    }
    const wchar_t* dll_value_name = (sizeof(void*) == 8) ? L"SteamClientDll64" : L"SteamClientDll";
    const LSTATUS set_dll_st = RegSetValueExW(
        active_key, dll_value_name, 0, REG_SZ,
        reinterpret_cast<const BYTE*>(wclient.c_str()),
        static_cast<DWORD>((wclient.size() + 1) * sizeof(wchar_t)));
    const DWORD pid_dword = static_cast<DWORD>(host_pid);
    const LSTATUS set_pid_st = RegSetValueExW(
        active_key, L"pid", 0, REG_DWORD,
        reinterpret_cast<const BYTE*>(&pid_dword),
        sizeof(pid_dword));
    RegCloseKey(active_key);
    if (set_dll_st != ERROR_SUCCESS || set_pid_st != ERROR_SUCCESS) {
        out_error_code = "private_registry_write_failed";
        return false;
    }

    if (!config.wine_boundary_selected) {
        if (RegOverridePredefKey(HKEY_CURRENT_USER, root) != ERROR_SUCCESS) {
            out_error_code = "private_registry_override_failed";
            return false;
        }
    }
    return true;
#else
    (void)client_dll_path;
    (void)host_pid;
    return true;
#endif
}

bool HostCoordinator::verify_isolated_active_user(
    const PrivateBoundaryConfig& config,
    uint64_t expected_steam_id) noexcept {
#if defined(_WIN32)
    HKEY root = nullptr;
    bool close_root = false;
    std::string err;
    if (!open_isolated_registry_root(config, KEY_READ, root, close_root, err)) {
        return false;
    }
    HKEY active = nullptr;
    const LSTATUS st = RegOpenKeyExW(root, L"Software\\Valve\\Steam\\ActiveProcess", 0, KEY_READ, &active);
    if (close_root && root != nullptr) {
        RegCloseKey(root);
    }
    if (st != ERROR_SUCCESS) {
        return false;
    }
    DWORD val = 0;
    DWORD type = 0;
    DWORD size = sizeof(val);
    const LSTATUS qst = RegQueryValueExW(
        active, L"ActiveUser", nullptr, &type, reinterpret_cast<LPBYTE>(&val), &size);
    RegCloseKey(active);
    if (qst != ERROR_SUCCESS || type != REG_DWORD || size != sizeof(val)) {
        return false;
    }
    return val == static_cast<uint32_t>(expected_steam_id & 0xFFFFFFFFu);
#else
    (void)config;
    (void)expected_steam_id;
    return true;
#endif
}

PreLaunchReport HostCoordinator::prepare_launch(
    const PreLaunchRequest& request,
    RdyAuth1Credential* credential,
    AbiProviderAdmission& out_admission,
    const std::function<bool(const RdyAuth1Credential&)>& on_seed_credentials) {
    PreLaunchReport report;
    out_admission.close();
    CredentialCleanseGuard cleanse_guard(credential);

    if (request.app_id == 0 ||
        request.app_id == std::numeric_limits<uint32_t>::max() ||
        !RdyAuth1Frame::is_valid_steam_id(request.expected_steam_id)) {
        report.decision = HostLaunchDecision::Rejected;
        report.reason_code = "invalid_launch_identity";
        return report;
    }

    const OfficialClientFallbackResult fallback =
        evaluate_official_client_fallback(request.official_client_check);
    if (fallback.fallback_required) {
        cleanse_guard.cleanse_now();
        report.decision = HostLaunchDecision::FallbackOfficialSteamClient;
        report.reason_code = fallback.reason_code;
        report.secrets_zeroized_before_load = (credential == nullptr) || credential->owned_buffers_cleared();
        return report;
    }

    const ArchitectureCompatibilityResult arch_res = check_architecture_compatibility(
        request.platform,
        request.host_arch,
        request.target_arch,
        request.allow_rosetta_x64,
        request.allow_fex_translation,
        request.declared_os_arch);
    if (!arch_res.compatible) {
        cleanse_guard.cleanse_now();
        report.decision = HostLaunchDecision::Rejected;
        report.reason_code = arch_res.reason_code;
        report.secrets_zeroized_before_load = (credential == nullptr) || credential->owned_buffers_cleared();
        return report;
    }

    std::string boundary_err;
    if (!validate_private_boundary(request.boundary, boundary_err)) {
        cleanse_guard.cleanse_now();
        report.decision = HostLaunchDecision::Rejected;
        report.reason_code = boundary_err;
        report.secrets_zeroized_before_load = (credential == nullptr) || credential->owned_buffers_cleared();
        return report;
    }

    if (request.verify_provider_abi) {
        const std::vector<AbiMap>& maps =
            request.abi_maps.empty() ? AbiMap::built_in_maps() : request.abi_maps;
        const AbiAdmissionError abi_err = AbiProviderAdmission::open(
            request.provider_root_dir,
            arch_res.required_provider_bits,
            maps,
            out_admission);
        if (abi_err != AbiAdmissionError::Ok) {
            cleanse_guard.cleanse_now();
            out_admission.close();
            report.decision = HostLaunchDecision::Rejected;
            report.reason_code = "abi_admission_failed";
            report.abi_error = abi_err;
            report.secrets_zeroized_before_load = (credential == nullptr) || credential->owned_buffers_cleared();
            return report;
        }
        report.admitted_provider_bits = arch_res.required_provider_bits;
        report.admitted_client_path = out_admission.client_path();
    }

    if (request.require_credential) {
        if (credential == nullptr ||
            !credential->has_secrets() ||
            credential->steam_id() != request.expected_steam_id ||
            credential->app_id() != request.app_id) {
            cleanse_guard.cleanse_now();
            out_admission.close();
            report.decision = HostLaunchDecision::Rejected;
            report.reason_code = "credential_mismatch_or_missing";
            report.secrets_zeroized_before_load = (credential == nullptr) || credential->owned_buffers_cleared();
            return report;
        }

        if (on_seed_credentials && !on_seed_credentials(*credential)) {
            cleanse_guard.cleanse_now();
            out_admission.close();
            report.decision = HostLaunchDecision::Rejected;
            report.reason_code = "credential_handoff_failed";
            report.secrets_zeroized_before_load = credential->owned_buffers_cleared();
            return report;
        }

        // Mandatory OPENSSL_cleanse before any DLL/game load proceeds.
        cleanse_guard.cleanse_now();
        if (!credential->owned_buffers_cleared()) {
            out_admission.close();
            report.decision = HostLaunchDecision::Rejected;
            report.reason_code = "credential_zeroization_failed";
            return report;
        }
        report.secrets_zeroized_before_load = true;
    } else {
        cleanse_guard.cleanse_now();
        report.secrets_zeroized_before_load = true;
    }

    if (request.verify_provider_abi) {
        const AbiAdmissionError stab = out_admission.validate_stable_files();
        if (stab != AbiAdmissionError::Ok) {
            out_admission.close();
            report.decision = HostLaunchDecision::Rejected;
            report.reason_code = "abi_files_changed_pre_load";
            report.abi_error = stab;
            return report;
        }
    }

    report.decision = HostLaunchDecision::AuthorizedIsolatedHost;
    report.reason_code = "ok";
    return report;
}

} // namespace readysteam::game_integration
