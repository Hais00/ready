// SPDX-License-Identifier: GPL-3.0-only
#include "SteamWorkerContract.hpp"

#include "Core/ErrorMapping.hpp"
#include "Core/StringUtils.hpp"

#include <limits>

namespace readysteam::game_integration {

std::optional<SdkPeerContext> SdkPeerContext::decode(std::span<const uint8_t> frame) noexcept {
    if (frame.size() != 16) return std::nullopt;
    const auto read_be = [](std::span<const uint8_t> bytes) {
        uint64_t value = 0;
        for (const auto byte : bytes) value = (value << 8) | byte;
        return value;
    };
    SdkPeerContext context{
        read_be(frame.first(8)),
        static_cast<uint32_t>(read_be(frame.subspan(8, 4))),
        static_cast<uint32_t>(read_be(frame.last(4))),
    };
    if (!core::is_valid_individual_steam_id(context.steam_id) || !context.host_pid ||
        !context.app_id || context.app_id == std::numeric_limits<uint32_t>::max()) return std::nullopt;
    return context;
}

CachedCredentialPath choose_cached_credential_path(
    bool fresh, bool explicit_reuse, uint8_t available, uint8_t selected) noexcept {
    if (fresh && !explicit_reuse) return CachedCredentialPath::Fresh;
    if (fresh || !explicit_reuse || available > 1 || selected > 1) return CachedCredentialPath::Invalid;
    if (!available) return CachedCredentialPath::Unavailable;
    return selected ? CachedCredentialPath::SelectedCache : CachedCredentialPath::PreviouslyAdmittedCache;
}

void WorkerLicenseAdmission::begin_activation() noexcept {
    requested_ = false;
    confirmed_ = false;
    denied_ = false;
    admitted_ = false;
}

void WorkerLicenseAdmission::ownership_requested() noexcept {
    requested_ = true;
}

void WorkerLicenseAdmission::ownership_result(uint32_t app, int32_t result) noexcept {
    if (!requested_ || app != app_id_) return;
    if (result != static_cast<int32_t>(core::EResult::OK)) denied_ = true;
    confirmed_ = !denied_;
}

WorkerAdmission WorkerLicenseAdmission::sample(bool logged, bool identity_matches, bool identity_return_guard,
                                              bool callback_guards, bool subscribed) noexcept {
    if (!callback_guards || denied_ || (logged && (!identity_matches || !identity_return_guard)) ||
        (logged && admitted_ && !subscribed)) {
        denied_ = true;
        return WorkerAdmission::Rejected;
    }
    if (!logged || !confirmed_ || !subscribed) return WorkerAdmission::Waiting;
    admitted_ = true;
    return WorkerAdmission::Authorized;
}

} // namespace readysteam::game_integration
