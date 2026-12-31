// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "GameIntegration/HostCoordinator.hpp"
#include "GameIntegration/RdyAuth1.hpp"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <mutex>
#include <span>
#include <string>
#include <string_view>

namespace readysteam::host {

struct HostEnvironment {
    bool wine_selected{false};
    bool cached_first_candidate{false};
    bool cached_explicit_reuse{false};
    bool cached_fresh_credential{false};
    std::string ipc_namespace;
    std::string wine_prefix_nonce;
    std::string private_registry_selector;
    std::string private_ip_override;
    std::string resident_runtime_dir;
    std::string ipc_socket_path;
    void* wine_lifeline{nullptr};
};

// Captures the original stdout handle/FD and optionally redirects process stdout
// and stderr to /dev/null (or NUL) so untrusted third-party DLL output cannot
// forge structured status events.
class StatusWriter final {
public:
    StatusWriter() = default;
    ~StatusWriter();

    StatusWriter(const StatusWriter&) = delete;
    StatusWriter& operator=(const StatusWriter&) = delete;

    bool init(bool redirect_stdio);
    void emit(const nlohmann::json& event);
    void close() noexcept;

private:
    std::mutex mutex_;
    bool initialized_{false};
    bool owns_fd_{false};
#if defined(_WIN32)
    void* status_handle_{nullptr};
#else
    int status_fd_{-1};
#endif
};

class HostPlatform final {
public:
    static HostEnvironment read_environment();
    static game_integration::HostRuntimeArch current_runtime_arch() noexcept;
    static bool is_wine_runtime() noexcept;
    static bool is_appcontainer_process() noexcept;
    static uint32_t current_pid() noexcept;
    static bool prepare_worker_process() noexcept;
    static bool read_stdin_8_bytes(uint8_t out_bytes[8], uint32_t timeout_ms) noexcept;

    static int run_wine_lifeline_check(StatusWriter& status, void* preopened = nullptr);
    static bool read_private_stdin(std::span<uint8_t> output, uint32_t timeout_ms);
#if defined(_WIN32)
    static int run_wine_sdk_peer(
        std::string_view provider_root, std::string_view sdk_path,
        const HostEnvironment& env, StatusWriter& status);
#endif
    static int run_native_provider_mode(
        std::string_view mode,
        std::string_view provider_root,
        const HostEnvironment& env,
        StatusWriter& status,
        game_integration::RdyAuth1Credential* credential);
    static int run_rdsm_ipc_worker(
        std::string_view endpoint_path, StatusWriter& status, std::string_view private_profile = {});
};

} // namespace readysteam::host
