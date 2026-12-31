// SPDX-License-Identifier: GPL-3.0-only
// Wine SDK admission follows Ready's existing Windows/Ready.SteamHost/NativeSdkPeer.cs contract.
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "HostPlatform.hpp"
#include "Core/StringUtils.hpp"
#include "GameIntegration/AbiAdmission.hpp"
#include "GameIntegration/ResidentControl.hpp"
#include "GameIntegration/SteamWorkerContract.hpp"

#include <openssl/crypto.h>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <filesystem>
#include <string>

namespace readysteam::host {
namespace {
namespace fs = std::filesystem;
using namespace game_integration;

struct FileHandle {
    HANDLE value{INVALID_HANDLE_VALUE};
    ~FileHandle() { if (value != INVALID_HANDLE_VALUE) CloseHandle(value); }
};

struct RegistryKey {
    HKEY value{};
    ~RegistryKey() { if (value) RegCloseKey(value); }
};

std::string utf8(const fs::path& path) {
    const auto text = path.u8string();
    return {reinterpret_cast<const char*>(text.data()), text.size()};
}

fs::path utf8_path(std::string_view text) {
    return fs::path(std::u8string(text.begin(), text.end()));
}

bool equal_path(const fs::path& left, const fs::path& right) {
    const auto first = left.lexically_normal().native();
    const auto second = right.lexically_normal().native();
    return CompareStringOrdinal(first.c_str(), static_cast<int>(first.size()),
        second.c_str(), static_cast<int>(second.size()), TRUE) == CSTR_EQUAL;
}

bool module_at(HMODULE module, const fs::path& expected) {
    if (!module) return false;
    std::wstring name(32768, L'\0');
    const auto length = GetModuleFileNameW(module, name.data(), static_cast<DWORD>(name.size()));
    if (length == 0 || length >= name.size()) return false;
    name.resize(length);
    return equal_path(fs::path(name), expected);
}

bool registry_matches(const fs::path& provider, uint32_t host) {
    RegistryKey key;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam\\ActiveProcess",
                     0, KEY_QUERY_VALUE, &key.value) != ERROR_SUCCESS) return false;
    DWORD pid = 0, size = sizeof(pid);
    if (RegGetValueW(key.value, nullptr, L"pid", RRF_RT_REG_DWORD, nullptr, &pid, &size) != ERROR_SUCCESS ||
        pid != host) return false;
    std::wstring path(32768, L'\0');
    size = static_cast<DWORD>(path.size() * sizeof(wchar_t));
    if (RegGetValueW(key.value, nullptr, sizeof(void*) == 8 ? L"SteamClientDll64" : L"SteamClientDll",
                     RRF_RT_REG_SZ | RRF_NOEXPAND, nullptr, path.data(), &size) != ERROR_SUCCESS ||
        size < sizeof(wchar_t) || size % sizeof(wchar_t) || size > path.size() * sizeof(wchar_t)) return false;
    path.resize(size / sizeof(wchar_t) - 1);
    return !path.empty() && path.find(L'\0') == path.npos && equal_path(fs::path(path), provider);
}

template<class Fn>
Fn export_function(HMODULE module, const char* name) {
    return module ? reinterpret_cast<Fn>(GetProcAddress(module, name)) : nullptr;
}

using Accessor = void*(CDECL*)();

Accessor sdk_accessor(HMODULE sdk, std::string_view name, int maximum, int minimum) {
    for (int version = maximum; version >= minimum; --version) {
        const auto label = std::string(name) + (version < 10 ? "00" : "0") + std::to_string(version);
        if (auto* access = export_function<Accessor>(sdk, label.c_str())) return access;
    }
    return nullptr;
}

nlohmann::json safe_init_reasons(std::span<const char> text) {
    const auto end = std::find(text.begin(), text.end(), '\0');
    const auto value = core::ascii_tolower(std::string_view(text.data(), end - text.begin()));
    nlohmann::json result = nlohmann::json::array();
    for (const std::string_view reason : {"ConnectToGlobalUser failed", "Cannot create IPC pipe",
             "No appID found", "Can't determine AppID", "not running", "not subscribed", "not own", "Failed to load"}) {
        if (value.find(core::ascii_tolower(reason)) != value.npos) result.push_back(reason);
    }
    return result;
}

struct SdkShutdown {
    using Call = void(CDECL*)();
    Call call{};
    bool initialized{false};
    ~SdkShutdown() { if (initialized && call) call(); }
};

struct PipeObservation {
    bool created{false};
    bool connected{false};
    bool closed{false};
};

PipeObservation probe_client_pipe(HMODULE provider) {
    using Create = int(CDECL*)();
    using Connect = int(CDECL*)(int);
    using ReleaseUser = void(CDECL*)(int, int);
    using Release = uint8_t(CDECL*)(int);
    const auto create = export_function<Create>(provider, "Steam_CreateSteamPipe");
    const auto connect = export_function<Connect>(provider, "Steam_ConnectToGlobalUser");
    const auto release_user = export_function<ReleaseUser>(provider, "Steam_ReleaseUser");
    const auto release = export_function<Release>(provider, "Steam_BReleaseSteamPipe");
    if (!create || !connect || !release_user || !release) return {};
    const int pipe = create();
    if (pipe <= 0) return {false, false, true};
    const int user = connect(pipe);
    if (user > 0) release_user(pipe, user);
    return {true, user > 0, release(pipe) != 0};
}
} // namespace

int HostPlatform::run_wine_sdk_peer(
    std::string_view provider_root, std::string_view sdk_path, const HostEnvironment& env, StatusWriter& status) {
    const char* phase = "peer_input";
    try {
        if (!env.wine_selected || !is_wine_runtime() || !env.private_registry_selector.empty() ||
            !ResidentControlCodec::is_valid_ipc_namespace(env.ipc_namespace) ||
            !ResidentControlCodec::is_valid_hex_uuid32(env.wine_prefix_nonce)) return 2;
        status.emit({{"stage", "native_sdk_waiting_for_context"}, {"sdkLoaded", false}});
        std::array<uint8_t, 16> frame{};
        const auto context = read_private_stdin(frame, 3000) ? SdkPeerContext::decode(frame) : std::nullopt;
        OPENSSL_cleanse(frame.data(), frame.size());
        if (!context) return 2;

        phase = "sdk_admission";
        const auto sdk = utf8_path(sdk_path).lexically_normal();
        const auto root = utf8_path(provider_root).lexically_normal();
        const auto expected_leaf = sizeof(void*) == 8 ? L"steam_api64.dll" : L"steam_api.dll";
        const auto pin = std::getenv("READY_STEAM_SDK_SHA256");
        if (!sdk.is_absolute() || !root.is_absolute() || !equal_path(sdk.filename(), fs::path(expected_leaf)) ||
            !pin || !AbiAdmission::is_valid_sha256_hex(pin)) return 2;
        const FileHandle sdk_handle{CreateFileW(sdk.c_str(), GENERIC_READ, FILE_SHARE_READ,
            nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr)};
        if (sdk_handle.value == INVALID_HANDLE_VALUE ||
            AbiAdmission::verify_pinned_file(utf8(sdk), pin, utf8(sdk.parent_path())) != AbiAdmissionError::Ok) return 2;

        phase = "provider_admission";
        AbiProviderAdmission provider;
        if (AbiProviderAdmission::open(utf8(root), sizeof(void*) == 8 ? 64 : 32,
            AbiMap::built_in_maps(), provider) != AbiAdmissionError::Ok) return 4;
        const auto client_path = utf8_path(provider.client_path());
        if (!registry_matches(client_path, context->host_pid)) return 4;
        if (GetModuleHandleW(client_path.filename().c_str()) != nullptr) {
            status.emit({{"stage", "native_sdk_peer"}, {"initialized", false},
                         {"providerPreloaded", true}});
            return 4;
        }
        const auto app_id = std::to_wstring(context->app_id);
        if (!SetEnvironmentVariableW(L"SteamAppId", app_id.c_str())) return 4;
        SetEnvironmentVariableW(L"SteamGameId", nullptr);

        phase = "sdk_load";
        const auto loaded = LoadLibraryExW(sdk.c_str(), nullptr,
            LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!module_at(loaded, sdk) ||
            AbiAdmission::verify_pinned_file(utf8(sdk), pin, utf8(sdk.parent_path())) != AbiAdmissionError::Ok) return 4;

        phase = "sdk_initialize";
        using Init = uint8_t(CDECL*)();
        using InitEx = int(CDECL*)(const char*, char*);
        using Void = void(CDECL*)();
        using Logged = uint8_t(CDECL*)(void*);
        using Identity = uint64_t(CDECL*)(void*);
        using Subscribed = uint8_t(CDECL*)(void*, uint32_t);
        using AppID = uint32_t(CDECL*)(void*);
        SdkShutdown lifecycle{export_function<Void>(loaded, "SteamAPI_Shutdown")};
        if (!lifecycle.call) return 4;
        std::array<char, 1024> error{};
        nlohmann::json result = {{"stage", "native_sdk_peer"}, {"providerPreloaded", false},
            {"privateRegistry", true}, {"privateNamespace", true}, {"credentialsRead", false},
            {"initResult", nullptr}, {"legacyInitResult", nullptr}};
        if (const auto initialize = export_function<InitEx>(loaded, "SteamInternal_SteamAPI_Init")) {
            const int code = initialize(nullptr, error.data());
            result["initApi"] = "SteamInternal_SteamAPI_Init";
            result["initResult"] = code;
            lifecycle.initialized = code == 0;
        } else if (const auto initialize = export_function<Init>(loaded, "SteamAPI_Init")) {
            lifecycle.initialized = initialize() != 0;
            result["initApi"] = "SteamAPI_Init";
            result["legacyInitResult"] = lifecycle.initialized;
        } else {
            return 4;
        }
        result["reasons"] = safe_init_reasons(error);
        OPENSSL_cleanse(error.data(), error.size());

        const auto provider_module = GetModuleHandleW(client_path.filename().c_str());
        const bool provider_matches = module_at(provider_module, client_path) &&
            provider.matches_loaded_modules(reinterpret_cast<uintptr_t>(provider_module));
        const auto pipe = provider_matches ? probe_client_pipe(provider_module) : PipeObservation{};
        const auto steam_running = export_function<Init>(loaded, "SteamAPI_IsSteamRunning");
        const bool running = steam_running && steam_running() != 0;

        phase = "sdk_accessors";
        bool logged = false, identity = false, subscribed = false, app_matches = false;
        if (lifecycle.initialized && provider_matches) {
            const auto open_user = sdk_accessor(loaded, "SteamAPI_SteamUser_v", 23, 19);
            const auto open_apps = sdk_accessor(loaded, "SteamAPI_SteamApps_v", 9, 6);
            const auto open_utils = sdk_accessor(loaded, "SteamAPI_SteamUtils_v", 10, 7);
            const auto callbacks = export_function<Void>(loaded, "SteamAPI_RunCallbacks");
            const auto is_online = export_function<Logged>(loaded, "SteamAPI_ISteamUser_BLoggedOn");
            const auto get_id = export_function<Identity>(loaded, "SteamAPI_ISteamUser_GetSteamID");
            const auto owns = export_function<Subscribed>(loaded, "SteamAPI_ISteamApps_BIsSubscribedApp");
            const auto app = export_function<AppID>(loaded, "SteamAPI_ISteamUtils_GetAppID");
            if (open_user && open_apps && open_utils && callbacks && is_online && get_id && owns && app) {
                auto* user = open_user();
                auto* apps = open_apps();
                auto* utils = open_utils();
                if (user && apps && utils) {
                    callbacks();
                    logged = is_online(user) != 0;
                    identity = get_id(user) == context->steam_id;
                    subscribed = owns(apps, context->app_id) != 0;
                    app_matches = app(utils) == context->app_id;
                }
            }
        }
        const bool registry_unchanged = registry_matches(client_path, context->host_pid);
        result.update({
            {"initialized", lifecycle.initialized}, {"providerMatches", provider_matches},
            {"running", running}, {"factoryPipeCreated", pipe.created}, {"factoryConnected", pipe.connected},
            {"pipeClosed", pipe.closed}, {"loggedOn", logged}, {"identityMatchesExpected", identity},
            {"publicAppSubscribed", subscribed}, {"appMatches", app_matches}, {"privateRegistry", registry_unchanged}
        });
        status.emit(result);
        return lifecycle.initialized && provider_matches && logged && identity && subscribed &&
            app_matches && registry_unchanged && pipe.closed ? 0 : 4;
    } catch (...) {
        status.emit({{"stage", "native_sdk_peer_failure"}, {"phase", phase}});
        return 4;
    }
}
} // namespace readysteam::host
#endif
