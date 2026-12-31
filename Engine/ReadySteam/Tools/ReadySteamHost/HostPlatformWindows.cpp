// SPDX-License-Identifier: GPL-3.0-only
#if defined(_WIN32)

#ifndef WIN32_LEAN_AND_MEAN
#  define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#  define NOMINMAX
#endif
#include <windows.h>
#include <objbase.h>

#include "HostPlatform.hpp"

#include "Core/StringUtils.hpp"
#include "GameIntegration/AbiAdmission.hpp"
#include "GameIntegration/GameSessionLease.hpp"
#include "GameIntegration/HostCoordinator.hpp"
#include "GameIntegration/LifelineMonitor.hpp"
#include "GameIntegration/ResidentControl.hpp"
#include "GameIntegration/SteamWorkerContract.hpp"
#include "Windows/WindowsProcess.hpp"

#include <openssl/crypto.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#if defined(_M_IX86) || defined(__i386__)
#  define RS_THISCALL __thiscall
#else
#  define RS_THISCALL
#endif

namespace readysteam::host {

namespace {

#ifndef LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR
#  define LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR 0x00000100
#endif
#ifndef LOAD_LIBRARY_SEARCH_SYSTEM32
#  define LOAD_LIBRARY_SEARCH_SYSTEM32 0x00000800
#endif

struct CallbackMessage {
    int32_t user{0};
    int32_t id{0};
    void* payload{nullptr};
    int32_t bytes{0};
};

struct GuardedCallback {
    uint64_t before{0x1248124812481248ULL};
    CallbackMessage value{};
    uint64_t after{0x8765876587658765ULL};
};

struct GuardedIdentity {
    uint64_t before{0x1248124812481248ULL};
    uint64_t value{0};
    uint64_t after{0x8765876587658765ULL};
};

static_assert(
    sizeof(void*) == 8 ? (sizeof(CallbackMessage) == 24 && offsetof(CallbackMessage, payload) == 8 && offsetof(CallbackMessage, bytes) == 16)
                       : (sizeof(CallbackMessage) == 16 && offsetof(CallbackMessage, payload) == 8 && offsetof(CallbackMessage, bytes) == 12),
    "CallbackMessage layout must match native Steam client ABI");

std::wstring utf8_to_wide(std::string_view s) {
    if (s.empty()) return {};
    const int needed = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring w(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), needed);
    return w;
}

bool pump_win32_messages() noexcept {
    MSG msg{};
    for (int i = 0; i < 64 && PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE); ++i) {
        if (msg.message == WM_QUIT) {
            return false;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return true;
}

struct StaApartment {
    bool initialized{false};
    ~StaApartment() { if (initialized) CoUninitialize(); }
};

struct LoginObservation {
    bool logged{false};
    bool identity_matches{false};
    bool identity_guards{true};
    bool subscribed{false};
};

template <typename FnPtr>
bool bind_abi(
    const game_integration::AbiProviderAdmission& admission,
    uintptr_t module_base,
    void* instance,
    std::string_view class_name,
    int32_t slot,
    StatusWriter& status,
    FnPtr& out_fn) {
    out_fn = nullptr;
    const auto res = admission.verify_vtable_method(module_base, instance, class_name, slot);
    status.emit({
        {"stage", "abi_binding"},
        {"type", std::string(class_name)},
        {"slot", slot},
        {"tableMatches", res.table_matches},
        {"methodMatches", res.method_matches},
    });
    if (res.error != game_integration::AbiAdmissionError::Ok || res.target_address == 0) {
        return false;
    }
    out_fn = reinterpret_cast<FnPtr>(res.target_address);
    return true;
}

bool verify_logon_instance_override(std::string_view expected_ip, StatusWriter& status) {
    if (expected_ip.empty()) {
        return true;
    }
    if (sizeof(void*) != 8) {
        return false;
    }
    HMODULE vstdlib = GetModuleHandleW(L"vstdlib_s64.dll");
    if (vstdlib == nullptr) {
        return false;
    }
    using ConstructFn = void*(RS_THISCALL*)(void*, const char*, const char*);
    using GetValueFn = const char*(RS_THISCALL*)(void*, const char*);
    auto construct = reinterpret_cast<ConstructFn>(
        GetProcAddress(vstdlib, "??0CCommandLineParam@@QEAA@PEBD0@Z"));
    auto get_value = reinterpret_cast<GetValueFn>(
        GetProcAddress(vstdlib, "?GetValue@CCommandLineParam@@QEBAPEBDPEBD@Z"));
    if (construct == nullptr || get_value == nullptr) {
        return false;
    }
    // Intentionally retained for the host process lifetime matching NativeLogonInstance.cs.
    auto* descriptor = new uint64_t(static_cast<uint64_t>(-1));
    construct(descriptor, "-private_ip_override", "");
    const char* actual = get_value(descriptor, nullptr);
    const bool matched = (actual != nullptr && expected_ip == actual);
    status.emit({
        {"stage", "logon_instance_policy"},
        {"distinctLogonInstance", matched},
        {"authenticationAttempted", false},
    });
    return matched;
}

} // namespace

bool HostPlatform::is_wine_runtime() noexcept {
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    return ntdll != nullptr && GetProcAddress(ntdll, "wine_get_version") != nullptr;
}

bool HostPlatform::is_appcontainer_process() noexcept {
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

bool HostPlatform::prepare_worker_process() noexcept {
    static platform::windows::WindowsJobObject g_job;
    (void)g_job.create_kill_on_close();
    return true;
}

int HostPlatform::run_wine_lifeline_check(StatusWriter& status, void* preopened) {
    void* handle = preopened;
    bool adopted = preopened != nullptr;
    if (!handle && !game_integration::LifelineMonitor::resolve_env_handle(handle)) {
        if (!game_integration::LifelineMonitor::capture_wine_stderr_handle(handle)) {
            status.emit({
                {"stage", "wine_lifeline_observing"},
                {"readableAndInitiallyAlive", false},
                {"credentialsRead", false},
                {"valveLoaded", false},
            });
            return 4;
        }
        adopted = true;
    }

    game_integration::LifelineMonitor monitor;
    game_integration::LifelineConfig cfg;
    cfg.require_pipe = true;
    cfg.take_ownership = adopted;
    cfg.allow_resident_commands = false;

    if (!monitor.start_from_native_handle(handle, cfg)) {
        if (adopted) {
            CloseHandle(static_cast<HANDLE>(handle));
        }
        status.emit({
            {"stage", "wine_lifeline_observing"},
            {"readableAndInitiallyAlive", false},
            {"credentialsRead", false},
            {"valveLoaded", false},
        });
        return 4;
    }

    const bool early_eof = monitor.wait_for_eof(200);
    status.emit({
        {"stage", "wine_lifeline_observing"},
        {"readableAndInitiallyAlive", !early_eof},
        {"credentialsRead", false},
        {"valveLoaded", false},
    });
    if (early_eof) {
        monitor.stop();
        return 4;
    }

    const bool eof = monitor.wait_for_eof(8000);
    monitor.stop();
    status.emit({
        {"stage", "wine_lifeline_end"},
        {"parentEOFObserved", eof},
        {"credentialsRead", false},
        {"valveLoaded", false},
    });
    return eof ? 0 : 4;
}

int HostPlatform::run_native_provider_mode(
    std::string_view mode,
    std::string_view provider_root,
    const HostEnvironment& env,
    StatusWriter& status,
    game_integration::RdyAuth1Credential* credential) {
    status.emit({
        {"stage", "native_factory_entered"},
        {"candidate", env.cached_first_candidate},
        {"credentialsRead", credential != nullptr},
    });

    const auto arch = current_runtime_arch();
    const int32_t bits = (arch == game_integration::HostRuntimeArch::X86) ? 32 : 64;
    if (arch != game_integration::HostRuntimeArch::X86 &&
        arch != game_integration::HostRuntimeArch::X86_64 &&
        arch != game_integration::HostRuntimeArch::Arm64EC &&
        arch != game_integration::HostRuntimeArch::Arm64) {
        if (credential != nullptr) credential->clear_secrets();
        return 2;
    }

    game_integration::PreLaunchRequest req;
    req.app_id = credential != nullptr ? credential->app_id() : 480u;
    req.expected_steam_id = credential != nullptr ? credential->steam_id() : 76561197960265729ULL;
    req.platform = content_provider::LaunchPlatform::Windows;
    req.host_arch = arch;
    req.target_arch = (bits == 32)
        ? content_provider::LaunchArchitecture::X86
        : content_provider::LaunchArchitecture::X86_64;
    req.boundary.wine_boundary_selected = env.wine_selected;
    req.boundary.ipc_namespace = env.ipc_namespace;
    req.boundary.wine_prefix_nonce = env.wine_prefix_nonce;
    req.boundary.private_registry_selector = env.private_registry_selector;
    req.boundary.private_ip_override = env.private_ip_override;
    // The launcher gives this Wine process its private prefix and lease.
    // Keep the provider directory read-only and use the same prefix-local
    // writable state as Ready's already active C# Wine worker.
    if (env.wine_selected) req.boundary.wine_state_root = R"(C:\ReadySteam)";
    req.provider_root_dir = std::string(provider_root);
    req.verify_provider_abi = true;
    req.require_credential = false; // Validated explicitly below before DLL load / seeding.

    game_integration::AbiProviderAdmission admission;
    const auto pre_report = game_integration::HostCoordinator::prepare_launch(req, nullptr, admission);
    if (pre_report.decision != game_integration::HostLaunchDecision::AuthorizedIsolatedHost) {
        if (credential != nullptr) credential->clear_secrets();
        status.emit({
            {"stage", "worker_setup_failure"},
            {"phase", "coordinator"},
            {"errorKind", "abi"},
            {"reason", pre_report.reason_code},
        });
        return 2;
    }

    const bool persistent = mode == "--native-online-host" || mode == "--native-user-diagnostic";
    const bool online = persistent || mode == "--authenticate-online-bounded";
    game_integration::LifelineMonitor lifeline;
    if (persistent) {
        game_integration::LifelineConfig config;
        config.require_pipe = true;
        config.allow_resident_commands = false;
        config.take_ownership = env.wine_selected;
        const bool watching = env.wine_selected
            ? lifeline.start_from_native_handle(env.wine_lifeline, config)
            : lifeline.start_from_env(config);
        if (!watching || !lifeline.is_running() || lifeline.stop_reason() != 0) {
            if (credential) credential->clear_secrets();
            status.emit({{"stage", "worker_setup_failure"}, {"phase", "lifeline"}, {"errorKind", "io"}});
            return 2;
        }
    }

    StaApartment apartment;
    if (online || mode == "--wine-empty-cache-probe" || mode == "--wine-instance-policy-probe") {
        const auto result = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        if (FAILED(result)) {
            if (credential) credential->clear_secrets();
            status.emit({{"stage", "worker_setup_failure"}, {"phase", "apartment"},
                         {"errorKind", "com"}, {"nativeCode", static_cast<int32_t>(result)}});
            return 3;
        }
        apartment.initialized = true;
        status.emit({{"stage", "message_loop_initialized"}, {"entered", true},
                     {"nativeCode", static_cast<int32_t>(result)}});
    }
    status.emit({
        {"stage", "preload"},
        {"callbackBytes", static_cast<int>(sizeof(CallbackMessage))},
        {"credentialsRead", credential != nullptr},
        {"authenticationAttempted", false},
    });

    if ((env.wine_selected && mode != "--ipc-consumer") ||
        mode == "--native-online-host" ||
        mode == "--authenticate-online-bounded" ||
        mode == "--native-user-diagnostic") {
        SetEnvironmentVariableW(L"SteamGameId", nullptr);
        SetEnvironmentVariableW(L"SteamAppId", nullptr);
        std::string reg_err;
        if (!game_integration::HostCoordinator::configure_isolated_registry(
                req.boundary, admission.client_path(), current_pid(), reg_err)) {
            if (credential != nullptr) credential->clear_secrets();
            status.emit({
                {"stage", "worker_setup_failure"},
                {"phase", "registry"},
                {"errorKind", "io"},
                {"reason", reg_err},
            });
            return 3;
        }
        if (env.wine_selected && !req.boundary.wine_state_root.empty()) {
            std::error_code ec;
            std::filesystem::current_path(std::filesystem::path(req.boundary.wine_state_root), ec);
            if (ec) {
                if (credential) credential->clear_secrets();
                status.emit({{"stage", "worker_setup_failure"}, {"phase", "state_directory"}, {"errorKind", "io"}});
                return 3;
            }
        }
    }

    const std::wstring wclient = utf8_to_wide(admission.client_path());
    HMODULE mod = LoadLibraryExW(
        wclient.c_str(),
        nullptr,
        LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (mod == nullptr) {
        if (credential != nullptr) credential->clear_secrets();
        status.emit({
            {"stage", "load_failed"},
            {"code", static_cast<uint32_t>(GetLastError())},
        });
        return 4;
    }

    const uintptr_t module_base = reinterpret_cast<uintptr_t>(mod);
    const bool matched = admission.matches_loaded_modules(module_base);
    status.emit({{"stage", "loaded"}, {"matchedModules", matched}});
    if (!matched) {
        if (credential != nullptr) credential->clear_secrets();
        return 4;
    }

    if (!verify_logon_instance_override(env.private_ip_override, status)) {
        if (credential != nullptr) credential->clear_secrets();
        return 2;
    }
    if (mode == "--wine-instance-policy-probe") {
        if (credential != nullptr) credential->clear_secrets();
        return 0;
    }

    using FactoryFn = void*(CDECL*)(const char*, int*);
    using CreateUserFn = int(CDECL*)(int*);
    using CreatePipeFn = int(CDECL*)();
    using ConnectUserFn = int(CDECL*)(int);
    using ReleaseUserFn = void(CDECL*)(int, int);
    using ReleasePipeFn = uint8_t(CDECL*)(int);
    using GetCallbackFn = uint8_t(CDECL*)(int, CallbackMessage*);
    using FreeCallbackFn = void(CDECL*)(int);

    auto factory = reinterpret_cast<FactoryFn>(GetProcAddress(mod, "CreateInterface"));
    auto create_user = reinterpret_cast<CreateUserFn>(GetProcAddress(mod, "Steam_CreateGlobalUser"));
    auto create_pipe = reinterpret_cast<CreatePipeFn>(GetProcAddress(mod, "Steam_CreateSteamPipe"));
    auto connect_user = reinterpret_cast<ConnectUserFn>(GetProcAddress(mod, "Steam_ConnectToGlobalUser"));
    auto release_user = reinterpret_cast<ReleaseUserFn>(GetProcAddress(mod, "Steam_ReleaseUser"));
    auto release_pipe = reinterpret_cast<ReleasePipeFn>(GetProcAddress(mod, "Steam_BReleaseSteamPipe"));
    auto get_cb = reinterpret_cast<GetCallbackFn>(GetProcAddress(mod, "Steam_BGetCallback"));
    auto free_cb = reinterpret_cast<FreeCallbackFn>(GetProcAddress(mod, "Steam_FreeLastCallback"));

    if (!factory || !create_user || !release_user || !release_pipe || !get_cb || !free_cb) {
        if (credential != nullptr) credential->clear_secrets();
        return 4;
    }

    nlohmann::json found = nlohmann::json::object();
    void* engine = nullptr;
    void* client = nullptr;
    for (const char* iface : {"CLIENTENGINE_INTERFACE_VERSION005", "SteamClient023", "SteamClient022", "SteamClient021", "SteamClient020"}) {
        void* val = factory(iface, nullptr);
        found[iface] = (val != nullptr);
        if (std::strcmp(iface, "CLIENTENGINE_INTERFACE_VERSION005") == 0) engine = val;
        if (std::strcmp(iface, "SteamClient023") == 0) client = val;
    }
    status.emit({{"stage", "factory"}, {"interfaces", found}});

    if (mode == "--ipc-consumer") {
        if (credential != nullptr) credential->clear_secrets();
        const int conn = create_pipe ? create_pipe() : 0;
        const int connected = (conn > 0 && connect_user) ? connect_user(conn) : 0;
        if (connected > 0) release_user(conn, connected);
        const bool closed = (conn <= 0) || (release_pipe(conn) != 0);
        status.emit({
            {"stage", "consumer"},
            {"connected", connected > 0},
            {"pipeCreated", conn > 0},
            {"pipeClosed", closed},
            {"globalUserCreated", false},
            {"authenticationAttempted", false},
        });
        status.emit({{"stage", "module_retained_until_process_exit"}});
        return closed ? 0 : 4;
    }

    int pipe = 0;
    status.emit({{"stage", "create_user_entered"}});
    int user = create_user(&pipe);
    status.emit({{"stage", "disconnected_user"}, {"userCreated", user > 0}, {"pipeCreated", pipe > 0}});
    if (user <= 0 || pipe <= 0 || engine == nullptr || client == nullptr) {
        if (credential != nullptr) credential->clear_secrets();
        if (user > 0) release_user(pipe, user);
        if (pipe > 0) (void)release_pipe(pipe);
        return 4;
    }

    bool ok = true;
    int callbacks = 0;
    int frees = 0;
    bool guards = true;

    using GetUserFn = void*(RS_THISCALL*)(void*, int, int);
    using SetInfoFn = void(RS_THISCALL*)(void*, const char*, const char*, uint8_t);
    using SetTokenFn = void(RS_THISCALL*)(void*, const char*, const char*);
    using HasCachedFn = uint8_t(RS_THISCALL*)(void*, const char*);
    using SelectCachedFn = uint8_t(RS_THISCALL*)(void*, const char*, uint8_t);
    using GetIdentityFn = void*(RS_THISCALL*)(void*, uint64_t*);
    using GetAppsFn = void*(RS_THISCALL*)(void*, int, int, const char*);
    using IsSubscribedFn = uint8_t(RS_THISCALL*)(void*, uint32_t);
    using UpdateOwnershipFn = uint8_t(RS_THISCALL*)(void*, uint32_t, uint8_t);
    using RunFrameFn = void(RS_THISCALL*)(void*);
    using ShutdownClientFn = uint8_t(RS_THISCALL*)(void*);
    using LogOnFn = int(CDECL*)(int, int, uint64_t);
    using LogOffFn = void(CDECL*)(int, int);
    using LoggedOnFn = uint8_t(CDECL*)(int, int);

    if (credential != nullptr) {
        GetUserFn get_user = nullptr;
        SetInfoFn set_info = nullptr;
        SetTokenFn set_token = nullptr;
        GetIdentityFn get_identity = nullptr;
        GetAppsFn get_apps = nullptr;
        IsSubscribedFn is_subscribed = nullptr;
        UpdateOwnershipFn update_ownership = nullptr;
        RunFrameFn run_frame = nullptr;

        void* mapped = nullptr;
        void* app_iface = nullptr;
        bool bound =
            bind_abi(admission, module_base, engine, "CSteamClient", 8, status, get_user) &&
            ((mapped = get_user(engine, user, pipe)) != nullptr) &&
            bind_abi(admission, module_base, mapped, "IClientUserMap", 54, status, set_info) &&
            bind_abi(admission, module_base, mapped, "IClientUserMap", 56, status, set_token) &&
            bind_abi(admission, module_base, mapped, "IClientUserMap", 10, status, get_identity) &&
            bind_abi(admission, module_base, client, "CAdapterSteamClient023", 15, status, get_apps) &&
            ((app_iface = get_apps(client, user, pipe, "STEAMAPPS_INTERFACE_VERSION009")) != nullptr) &&
            bind_abi(admission, module_base, app_iface, "CAdapterSteamApps009", 6, status, is_subscribed) &&
            bind_abi(admission, module_base, mapped, "IClientUserMap", 69, status, update_ownership) &&
            bind_abi(admission, module_base, engine, "CSteamClient", 19, status, run_frame);

        auto log_on = reinterpret_cast<LogOnFn>(GetProcAddress(mod, "Steam_LogOn"));
        auto log_off = reinterpret_cast<LogOffFn>(GetProcAddress(mod, "Steam_LogOff"));
        auto logged_on = reinterpret_cast<LoggedOnFn>(GetProcAddress(mod, "Steam_BLoggedOn"));

        const uint64_t expected_id = credential->steam_id();
        const uint32_t app_id = credential->app_id();

        using game_integration::CachedCredentialPath;
        using game_integration::WorkerAdmission;
        const DWORD native_thread = GetCurrentThreadId();
        auto credential_path = CachedCredentialPath::Fresh;
        ok = bound && log_on && log_off && logged_on && (!persistent || lifeline.is_running());
        if (ok && env.cached_first_candidate && !env.cached_fresh_credential) {
            HasCachedFn has_cached = nullptr;
            SelectCachedFn select_cached = nullptr;
            if (env.cached_explicit_reuse &&
                bind_abi(admission, module_base, mapped, "IClientUserMap", 49, status, has_cached) &&
                bind_abi(admission, module_base, mapped, "IClientUserMap", 50, status, select_cached)) {
                const auto available = has_cached(mapped, credential->account_c_str());
                const uint8_t selected = available == 1
                    ? select_cached(mapped, credential->account_c_str(), 1) : 0;
                credential_path = game_integration::choose_cached_credential_path(false, true, available, selected);
            } else {
                credential_path = CachedCredentialPath::Invalid;
            }
            ok = credential_path == CachedCredentialPath::SelectedCache ||
                 credential_path == CachedCredentialPath::PreviouslyAdmittedCache;
        }
        const bool seeded = ok && credential_path == CachedCredentialPath::Fresh;
        if (seeded) {
            status.emit({{"stage", "token_dispatch_entered"}, {"inputSource", "private_pipe"},
                         {"authenticationAttempted", true}});
            const char empty = '\0';
            set_info(mapped, credential->account_c_str(), &empty, 1);
            set_token(mapped, credential->token_c_str(), credential->account_c_str());
        }
        credential->clear_secrets();
        status.emit({
            {"stage", "owned_credential_buffers_released"},
            {"cleared", credential->owned_buffers_cleared()},
            {"credentialSettersCalled", seeded},
            {"useCached", ok && !seeded},
            {"cachedSelected", credential_path == CachedCredentialPath::SelectedCache},
            {"previouslyAdmittedCacheAttempt", credential_path == CachedCredentialPath::PreviouslyAdmittedCache},
            {"valveCopiesNotCovered", true},
            {"forensicZeroizationClaim", false},
        });
        if (!ok) {
            status.emit({{"stage", "worker_setup_failure"}, {"phase", "native_authentication"},
                         {"errorKind", "abi"}, {"cachedCredentialAvailable",
                             credential_path != CachedCredentialPath::Unavailable}});
        }

        game_integration::WorkerLicenseAdmission license(app_id);
        auto observe = [&]() {
            LoginObservation result;
            result.logged = logged_on(user, pipe) != 0;
            if (result.logged) {
                GuardedIdentity gid;
                void* ret = get_identity(mapped, &gid.value);
                result.identity_guards = ret == &gid.value && gid.before == 0x1248124812481248ULL &&
                    gid.after == 0x8765876587658765ULL;
                result.identity_matches = result.identity_guards && gid.value == expected_id;
                if (result.identity_matches) {
                    const auto subscribed = is_subscribed(app_iface, app_id);
                    result.identity_guards &= subscribed <= 1;
                    result.subscribed = subscribed == 1;
                }
            }
            return result;
        };

        std::optional<uint32_t> connection_result;
        std::optional<uint32_t> disconnect_result;
        auto consume_callbacks = [&](int limit, game_integration::ConnectionLifetimeStateMachine* state) {
            for (int batch = 0; batch < limit; ++batch) {
                GuardedCallback item;
                if (!get_cb(pipe, &item.value)) break;
                ++callbacks;
                guards &= item.before == 0x1248124812481248ULL &&
                    item.after == 0x8765876587658765ULL && item.value.bytes >= 0 &&
                    item.value.bytes <= 4 * 1024 * 1024 &&
                    (item.value.bytes == 0 || item.value.payload != nullptr) &&
                    GetCurrentThreadId() == native_thread;
                if (guards && (item.value.id == 102 || item.value.id == 103) && item.value.bytes >= 4) {
                    int32_t result = 0;
                    std::memcpy(&result, item.value.payload, sizeof(result));
                    if (result >= 0) connection_result = static_cast<uint32_t>(result);
                }
                if (guards && state && item.value.id == 103) {
                    disconnect_result.reset();
                    if (item.value.bytes >= 4) {
                        int32_t result = 0;
                        std::memcpy(&result, item.value.payload, sizeof(result));
                        if (result >= 0) disconnect_result = static_cast<uint32_t>(result);
                    }
                    state->on_disconnected(disconnect_result);
                }
                if (guards && item.value.id == 1020028 && item.value.bytes == 8) {
                    int32_t values[2]{};
                    std::memcpy(values, item.value.payload, sizeof(values));
                    license.ownership_result(static_cast<uint32_t>(values[1]), values[0]);
                }
                free_cb(pipe);
                ++frees;
                if (!guards) break;
            }
        };
        auto request_ownership = [&](const LoginObservation& observation) {
            if (online && observation.logged && observation.identity_matches && license.awaiting_ownership()) {
                license.ownership_requested();
                (void)update_ownership(mapped, app_id, 0);
            }
        };

        if (ok) {
            const int dispatch = log_on(user, pipe, expected_id);
            const auto deadline = std::chrono::steady_clock::now() +
                (online ? std::chrono::seconds(60) : std::chrono::seconds(25));
            LoginObservation observation;
            auto verdict = WorkerAdmission::Waiting;
            while (guards && std::chrono::steady_clock::now() < deadline) {
                if ((persistent && !lifeline.is_running()) || (online && !pump_win32_messages())) break;
                run_frame(engine);
                consume_callbacks(128, nullptr);
                observation = observe();
                request_ownership(observation);
                verdict = license.sample(observation.logged, observation.identity_matches,
                    observation.identity_guards, guards, observation.subscribed);
                if (verdict == WorkerAdmission::Rejected || verdict == WorkerAdmission::Authorized ||
                    (!online && observation.logged && observation.identity_matches && observation.subscribed)) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            ok = guards && callbacks == frees &&
                (online ? verdict == WorkerAdmission::Authorized
                        : observation.logged && observation.identity_matches && observation.subscribed);
            status.emit({
                {"stage", "authentication_result"}, {"dispatchResult", dispatch},
                {"nativeLoggedOn", observation.logged}, {"identityMatchesExpected", observation.identity_matches},
                {"identityReturnGuards", observation.identity_guards}, {"publicAppSubscribed", observation.subscribed},
                {"ownershipReceived", license.has_positive_ownership()}, {"candidateReady", ok},
                {"connectionResult", connection_result ? nlohmann::json(*connection_result) : nlohmann::json(nullptr)},
                {"callbackCount", callbacks}, {"callbackFreeCount", frees}, {"callbackGuards", guards},
            });

            if (ok && persistent) {
                game_integration::ResidentControlServer resident;
                std::string resident_ep;
                if (env.wine_selected) {
                    const game_integration::ResidentControlConfig control{expected_id};
                    ok = game_integration::ResidentControlCodec::build_platform_endpoint(
                        env.ipc_namespace, env.wine_prefix_nonce, "", resident_ep) &&
                        resident.start(resident_ep, control);
                }
                if (ok && lifeline.is_running()) {
                    lifeline.mark_active();
                    status.emit({{"stage", "native_host_authenticated"}, {"hostPID", current_pid()},
                                 {"authenticated", true}, {"ownershipTicketReceived", true},
                                 {"publicAppSubscribed", true}, {"gameLaunchAttempted", false}});
                    game_integration::ConnectionLifetimeStateMachine state(env.wine_selected);
                    const auto started = std::chrono::steady_clock::now();
                    int64_t next_health = 30000;
                    bool reported_online = true;
                    bool reported_logged = true;
                    bool activation_requested = false;
                    int stop_reason = 0;
                    while (lifeline.is_running()) {
                        if (!pump_win32_messages()) { stop_reason = 2; break; }
                        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - started).count();
                        const auto command = resident.take_command();
                        if (command == game_integration::ResidentCommand::Park) {
                            activation_requested = false;
                            state.park();
                            license.begin_activation();
                            log_off(user, pipe);
                        } else if (command == game_integration::ResidentCommand::Reconnect) {
                            activation_requested = true;
                        }
                        run_frame(engine);
                        consume_callbacks(32, &state);
                        if (!guards) { stop_reason = 3; break; }
                        if (activation_requested && state.request_activation(elapsed)) {
                            activation_requested = false;
                            license.begin_activation();
                            (void)log_on(user, pipe, expected_id);
                        }
                        observation = observe();
                        if (!state.parked()) request_ownership(observation);
                        verdict = license.sample(observation.logged, observation.identity_matches,
                            observation.identity_guards, guards, observation.subscribed);
                        if (verdict == WorkerAdmission::Rejected) {
                            stop_reason = !observation.identity_guards ? 7 : !observation.identity_matches ? 6 : 9;
                            break;
                        }
                        state.sample(elapsed, verdict == WorkerAdmission::Authorized,
                                     observation.identity_matches, observation.identity_guards);
                        if ((stop_reason = state.stop_reason_code()) != 0) break;
                        const bool authenticated = state.authenticated();
                        if (authenticated) activation_requested = false;
                        if (command == game_integration::ResidentCommand::Park || authenticated != reported_online ||
                            observation.logged != reported_logged || elapsed >= next_health) {
                            next_health = elapsed + 30000;
                            reported_online = authenticated;
                            reported_logged = observation.logged;
                            status.emit({{"stage", "native_host_health"}, {"authenticated", authenticated},
                                {"nativeLoggedOn", observation.logged}, {"reconnecting", state.reconnecting()},
                                {"platformParked", state.parked()}, {"publicAppSubscribed", observation.subscribed},
                                {"disconnectResult", disconnect_result ? nlohmann::json(*disconnect_result) : nlohmann::json(nullptr)},
                                {"elapsedMilliseconds", elapsed}});
                        }
                        std::this_thread::sleep_for(std::chrono::milliseconds(20));
                    }
                    const bool parent_closed = lifeline.eof_observed();
                    if (stop_reason == 0) stop_reason = parent_closed ? 1 : 3;
                    status.emit({{"stage", "native_host_lifetime_end"},
                        {"authenticated", parent_closed && state.authenticated()}, {"parentClosed", parent_closed},
                        {"lifetimeStopReasonCode", stop_reason}, {"callbackGuards", guards},
                        {"identityMatchesExpected", observation.identity_matches},
                        {"identityReturnGuards", observation.identity_guards},
                        {"callbackCount", callbacks}, {"callbackFreeCount", frees}});
                    ok = parent_closed && guards && callbacks == frees;
                } else {
                    ok = false;
                }
                resident.stop();
                lifeline.stop();
            }
        }
        ShutdownClientFn shutdown_fn = nullptr;
        if (mode != "--native-online-host" && mode != "--native-user-diagnostic" &&
            bind_abi(admission, module_base, client, "CAdapterSteamClient023", 22, status, shutdown_fn)) {
            (void)shutdown_fn(client);
        }
    }

    release_user(pipe, user);
    const bool released = (release_pipe(pipe) != 0);
    status.emit({
        {"stage", "released"},
        {"released", released},
        {"callbackCount", callbacks},
        {"callbackFreeCount", frees},
        {"callbackGuards", guards},
        {"steamUILoaded", GetModuleHandleW(L"SteamUI.dll") != nullptr},
        {"gameLaunchAttempted", false},
    });
    status.emit({{"stage", "module_retained_until_process_exit"}});
    return (ok && released && guards && callbacks == frees) ? 0 : 4;
}

} // namespace readysteam::host

#endif // _WIN32
