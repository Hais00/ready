// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "Authentication/AuthTypes.hpp"

#include <ReadySteam/ReadySteamTypes.h>

#include <cstdint>
#include <string>
#include <string_view>

namespace readysteam::auth {

enum class GuardChallengeState {
    Idle = 0,
    AwaitingCode,
    AwaitingConfirmation,
    Submitted,
    Accepted,
    Exhausted,
    Cancelled,
    Expired,
};

class GuardChallengeStateMachine final {
public:
    static constexpr uint32_t kDefaultMaxAttempts = 5;

    explicit GuardChallengeStateMachine(uint32_t max_attempts = kDefaultMaxAttempts) noexcept;

    rs_error_t begin(const GuardChallenge& challenge);
    rs_error_t begin(
        rs_guard_method_t method,
        std::string challenge_id,
        std::string instructions = {},
        bool previous_incorrect = false,
        uint8_t offered = 0);

    // Replacing a challenge never starts a fresh attempt budget.
    rs_error_t select_method(std::string_view challenge_id, rs_guard_method_t method, std::string next_id);
    rs_error_t retry_after_rejection(std::string next_id);
    uint8_t offered() const noexcept { return offered_; }
    static uint8_t bit(rs_guard_method_t method) noexcept {
        return is_valid_method(method) ? static_cast<uint8_t>(1u << method) : 0;
    }

    // Validates and normalizes a Steam Guard code (DeviceCode / EmailCode) and
    // transitions AwaitingCode -> Submitted (or Exhausted if retry limit reached).
    rs_error_t submit_code(
        std::string_view challenge_id,
        std::string_view raw_code,
        std::string& out_normalized_code);

    // Applies backend verification outcome for a Submitted code.
    // Returns RS_OK if accepted or retryable, RS_ERR_RATE_LIMITED if exhausted,
    // RS_ERR_TIMEOUT if expired, or RS_ERR_INVALID_STATE if not awaiting verification.
    rs_error_t record_verification_result(
        bool accepted,
        bool code_incorrect,
        bool challenge_expired = false) noexcept;

    // Transitions AwaitingConfirmation -> Accepted for RS_GUARD_DEVICE_CONFIRMATION.
    rs_error_t confirm_device_approval() noexcept;

    void cancel() noexcept;
    void expire() noexcept;
    void reset() noexcept;

    static bool is_valid_method(rs_guard_method_t method) noexcept;
    static bool normalize_and_validate_code(
        rs_guard_method_t method,
        std::string_view raw_code,
        std::string& out_normalized);

    GuardChallengeState state() const noexcept { return state_; }
    rs_guard_method_t method() const noexcept { return challenge_.method; }
    const GuardChallenge& challenge() const noexcept { return challenge_; }
    uint32_t attempts_used() const noexcept { return attempts_used_; }
    uint32_t max_attempts() const noexcept { return max_attempts_; }
    uint32_t attempts_remaining() const noexcept;
    bool previous_incorrect() const noexcept { return challenge_.previous_incorrect; }

private:
    uint32_t max_attempts_{kDefaultMaxAttempts};
    GuardChallengeState state_{GuardChallengeState::Idle};
    GuardChallenge challenge_;
    uint32_t attempts_used_{0};
    uint8_t offered_{0};
};

} // namespace readysteam::auth
