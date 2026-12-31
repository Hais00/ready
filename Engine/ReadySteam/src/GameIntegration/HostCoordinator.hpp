// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "ContentProvider/AntiCheatScanner.hpp"
#include "ContentProvider/LaunchResolver.hpp"
#include "GameIntegration/AbiAdmission.hpp"
#include "GameIntegration/RdyAuth1.hpp"

#include <ReadySteam/ReadySteamVersion.h>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace readysteam::game_integration {

enum class HostRuntimeArch : int32_t {
    Unknown = 0,
    X86 = 1,
    X86_64 = 2,
    Arm64 = 3,
    Arm64EC = 4,
};

enum class OfficialClientRequirement : int32_t {
    None = 0,
    ProtectedAntiCheat = 1,
    AntiCheatScanIncomplete = 2,
    PublisherRequiresOfficialClient = 3,
    CegOrSteamStubDrm = 4,
    UnsupportedNativeAbi = 5,
};

enum class HostLaunchDecision : int32_t {
    AuthorizedIsolatedHost = 0,
    FallbackOfficialSteamClient = 1,
    Rejected = 2,
};

struct RS_API ArchitectureCompatibilityResult {
    bool compatible{false};
    int32_t required_provider_bits{0};
    content_provider::LaunchArchitecture binary_arch{content_provider::LaunchArchitecture::Unknown};
    std::string reason_code;
};

struct RS_API OfficialClientFallbackRequest {
    content_provider::AntiCheatReport anti_cheat_report{};
    bool publisher_requires_official_client{false};
    bool ceg_or_steamstub_detected{false};
    bool unsupported_native_abi{false};
};

struct RS_API OfficialClientFallbackResult {
    bool fallback_required{false};
    OfficialClientRequirement requirement{OfficialClientRequirement::None};
    std::string reason_code{"none"};
};

struct RS_API PrivateBoundaryConfig {
    bool wine_boundary_selected{false};
    std::string ipc_namespace;           // ReadyNative-<32hex> (Wine/Windows) or 32-hex (POSIX)
    std::string wine_prefix_nonce;       // 32-hex nonce
    std::string private_registry_selector; // Research-only HKCU subkey; forbidden in Wine boundary
    std::string wine_state_root{R"(C:\ReadySteam)"};
    std::string private_ip_override;     // Optional 10.253.a.b or 10.254.a.b
    uint32_t host_login_id{0};
    uint32_t desktop_login_id{0};
};

struct RS_API PreLaunchRequest {
    uint32_t app_id{0};
    uint64_t expected_steam_id{0};
    content_provider::LaunchPlatform platform{content_provider::LaunchPlatform::Windows};
    HostRuntimeArch host_arch{HostRuntimeArch::X86_64};
    content_provider::LaunchArchitecture target_arch{content_provider::LaunchArchitecture::X86_64};
    std::string declared_os_arch;
    bool allow_rosetta_x64{true};
    bool allow_fex_translation{true};

    OfficialClientFallbackRequest official_client_check{};
    PrivateBoundaryConfig boundary{};

    std::string provider_root_dir;
    std::vector<AbiMap> abi_maps; // Empty => AbiMap::built_in_maps()
    bool verify_provider_abi{true};
    bool require_credential{true};
};

struct RS_API PreLaunchReport {
    HostLaunchDecision decision{HostLaunchDecision::Rejected};
    std::string reason_code;
    AbiAdmissionError abi_error{AbiAdmissionError::Ok};
    int32_t admitted_provider_bits{0};
    std::string admitted_client_path;
    bool secrets_zeroized_before_load{false};
};

// Coordinates pre-launch verification, architecture matching, official-client
// fallback decisions, private Wine/IPC isolation, ABI admission, and mandatory
// OPENSSL_cleanse zeroization of RDYAUTH1 secrets prior to DLL/game loading.
// Strictly non-emulating: never fabricates ownership or bypasses DRM/anti-cheat.
class RS_API HostCoordinator final {
public:
    static ArchitectureCompatibilityResult check_architecture_compatibility(
        content_provider::LaunchPlatform platform,
        HostRuntimeArch host_arch,
        content_provider::LaunchArchitecture game_arch,
        bool allow_rosetta_x64 = true,
        bool allow_fex_translation = true,
        std::string_view declared_os_arch = {});

    static ArchitectureCompatibilityResult inspect_and_check_executable(
        const std::filesystem::path& install_dir,
        const std::filesystem::path& exe_path,
        content_provider::LaunchPlatform platform,
        HostRuntimeArch host_arch,
        bool allow_rosetta_x64 = true,
        bool allow_fex_translation = true,
        std::string_view declared_os_arch = {});

    static OfficialClientFallbackResult evaluate_official_client_fallback(
        const OfficialClientFallbackRequest& request);

    static bool is_valid_private_ip_override(std::string_view ip, bool wine_mode) noexcept;
    static std::string derive_private_ip_override(std::string_view hex_seed_32, bool wine_mode);

    static bool is_disjoint_login_id(uint32_t desktop_login_id, uint32_t host_login_id) noexcept;
    static uint32_t derive_disjoint_login_id(uint32_t desktop_login_id, std::string_view hex_seed) noexcept;

    static bool validate_private_boundary(
        const PrivateBoundaryConfig& config,
        std::string& out_error_code);

    // Configures only the isolated Wine prefix / AppContainer / research HKCU hive.
    // Never opens or modifies the user's desktop Steam registry.
    static bool configure_isolated_registry(
        const PrivateBoundaryConfig& config,
        std::string_view client_dll_path,
        uint32_t host_pid,
        std::string& out_error_code);

    static bool verify_isolated_active_user(
        const PrivateBoundaryConfig& config,
        uint64_t expected_steam_id) noexcept;

    // Runs full fail-closed pre-launch gating. Always cleanses credential secrets
    // via OPENSSL_cleanse (both on success after optional handoff and on any failure).
    static PreLaunchReport prepare_launch(
        const PreLaunchRequest& request,
        RdyAuth1Credential* credential,
        AbiProviderAdmission& out_admission,
        const std::function<bool(const RdyAuth1Credential&)>& on_seed_credentials = {});
};

} // namespace readysteam::game_integration
