// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <cstdint>
#include <optional>
#include <span>

namespace readysteam::game_integration {

struct SdkPeerContext {
    uint64_t steam_id{};
    uint32_t app_id{};
    uint32_t host_pid{};

    static std::optional<SdkPeerContext> decode(std::span<const uint8_t> frame) noexcept;
};

enum class CachedCredentialPath { Fresh, SelectedCache, PreviouslyAdmittedCache, Unavailable, Invalid };

CachedCredentialPath choose_cached_credential_path(
    bool fresh, bool explicit_reuse, uint8_t available, uint8_t selected) noexcept;

enum class WorkerAdmission { Waiting, Authorized, Rejected };

// The SDK and client remain authoritative. Facts only advance after the
// current provider answers for the requested app and confirms its identity.
class WorkerLicenseAdmission final {
public:
    explicit WorkerLicenseAdmission(uint32_t app_id) noexcept : app_id_(app_id) {}
    void begin_activation() noexcept;
    void ownership_requested() noexcept;
    void ownership_result(uint32_t app_id, int32_t result) noexcept;
    WorkerAdmission sample(bool logged, bool identity_matches, bool identity_return_guard,
                           bool callback_guards, bool subscribed) noexcept;
    bool awaiting_ownership() const noexcept { return !requested_; }
    bool has_positive_ownership() const noexcept { return confirmed_; }
private:
    uint32_t app_id_;
    bool requested_{false};
    bool confirmed_{false};
    bool denied_{false};
    bool admitted_{false};
};

} // namespace readysteam::game_integration
