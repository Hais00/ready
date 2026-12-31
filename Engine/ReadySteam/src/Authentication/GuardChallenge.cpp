// SPDX-License-Identifier: GPL-3.0-only
#include "Authentication/GuardChallenge.hpp"

#include "Core/StringUtils.hpp"

#include <algorithm>
#include <cctype>

namespace readysteam::auth {

GuardChallengeStateMachine::GuardChallengeStateMachine(uint32_t max_attempts) noexcept
    : max_attempts_(std::max<uint32_t>(1u, max_attempts)) {}

bool GuardChallengeStateMachine::is_valid_method(rs_guard_method_t method) noexcept {
    return method == RS_GUARD_DEVICE_CODE ||
           method == RS_GUARD_EMAIL_CODE ||
           method == RS_GUARD_DEVICE_CONFIRMATION;
}

bool GuardChallengeStateMachine::normalize_and_validate_code(
    rs_guard_method_t method,
    std::string_view raw_code,
    std::string& out_normalized) {
    out_normalized.clear();
    if (method != RS_GUARD_DEVICE_CODE && method != RS_GUARD_EMAIL_CODE) {
        return false;
    }

    const std::string_view trimmed = core::trim(raw_code);
    if (trimmed.size() < 5 || trimmed.size() > 8) {
        return false;
    }

    std::string normalized;
    normalized.reserve(trimmed.size());
    for (unsigned char ch : trimmed) {
        if (ch >= 'a' && ch <= 'z') {
            normalized.push_back(static_cast<char>(ch - 'a' + 'A'));
        } else if ((ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9')) {
            normalized.push_back(static_cast<char>(ch));
        } else {
            return false;
        }
    }

    out_normalized = std::move(normalized);
    return true;
}

rs_error_t GuardChallengeStateMachine::begin(const GuardChallenge& challenge) {
    return begin(
        challenge.method,
        challenge.challenge_id,
        challenge.instructions,
        challenge.previous_incorrect);
}

rs_error_t GuardChallengeStateMachine::begin(
    rs_guard_method_t method,
    std::string challenge_id,
    std::string instructions,
    bool previous_incorrect,
    uint8_t offered) {
    const auto supported = bit(RS_GUARD_DEVICE_CODE) | bit(RS_GUARD_EMAIL_CODE) | bit(RS_GUARD_DEVICE_CONFIRMATION);
    if (!is_valid_method(method) || (offered && (!(offered & bit(method)) || (offered & ~supported)))) {
        return RS_ERR_INVALID_ARG;
    }
    if (method != RS_GUARD_DEVICE_CONFIRMATION && challenge_id.empty()) {
        return RS_ERR_INVALID_ARG;
    }

    offered_ = offered ? offered : bit(method);
    challenge_.method = method;
    challenge_.challenge_id = std::move(challenge_id);
    challenge_.instructions = std::move(instructions);
    challenge_.previous_incorrect = previous_incorrect;
    attempts_used_ = 0;

    if (method == RS_GUARD_DEVICE_CONFIRMATION) {
        state_ = GuardChallengeState::AwaitingConfirmation;
    } else {
        state_ = GuardChallengeState::AwaitingCode;
    }
    return RS_OK;
}

rs_error_t GuardChallengeStateMachine::select_method(
    std::string_view challenge_id, rs_guard_method_t method, std::string next_id) {
    if (challenge_id.empty() || challenge_id != challenge_.challenge_id) return RS_ERR_AUTH_REQUIRED;
    if (state_ == GuardChallengeState::Exhausted) return RS_ERR_RATE_LIMITED;
    if (state_ == GuardChallengeState::Cancelled) return RS_ERR_CANCELLED;
    if (state_ == GuardChallengeState::Expired) return RS_ERR_TIMEOUT;
    if (state_ != GuardChallengeState::AwaitingCode &&
        state_ != GuardChallengeState::AwaitingConfirmation) return RS_ERR_BUSY;
    if (!(offered_ & bit(method)) || method == challenge_.method ||
        next_id.empty() || next_id == challenge_id) return RS_ERR_INVALID_ARG;
    challenge_ = GuardChallenge{method, false, std::move(next_id), {}};
    state_ = method == RS_GUARD_DEVICE_CONFIRMATION
        ? GuardChallengeState::AwaitingConfirmation : GuardChallengeState::AwaitingCode;
    return RS_OK;
}

rs_error_t GuardChallengeStateMachine::retry_after_rejection(std::string next_id) {
    if (next_id.empty() || next_id == challenge_.challenge_id) return RS_ERR_INVALID_ARG;
    const auto status = record_verification_result(false, true);
    if (status != RS_ERR_INVALID_GUARD_CODE) return status;
    challenge_.challenge_id = std::move(next_id);
    return RS_OK;
}

rs_error_t GuardChallengeStateMachine::submit_code(
    std::string_view challenge_id,
    std::string_view raw_code,
    std::string& out_normalized_code) {
    out_normalized_code.clear();

    if (state_ == GuardChallengeState::Exhausted) {
        return RS_ERR_RATE_LIMITED;
    }
    if (state_ == GuardChallengeState::Cancelled) {
        return RS_ERR_CANCELLED;
    }
    if (state_ == GuardChallengeState::Expired) {
        return RS_ERR_TIMEOUT;
    }
    if (state_ != GuardChallengeState::AwaitingCode) {
        return RS_ERR_INVALID_ARG;
    }
    if (!challenge_.challenge_id.empty() && challenge_id != challenge_.challenge_id) {
        return RS_ERR_INVALID_ARG;
    }
    if (attempts_used_ >= max_attempts_) {
        state_ = GuardChallengeState::Exhausted;
        return RS_ERR_RATE_LIMITED;
    }

    ++attempts_used_;

    std::string normalized;
    if (!normalize_and_validate_code(challenge_.method, raw_code, normalized)) {
        challenge_.previous_incorrect = true;
        if (attempts_used_ >= max_attempts_) {
            state_ = GuardChallengeState::Exhausted;
            return RS_ERR_RATE_LIMITED;
        }
        return RS_ERR_INVALID_GUARD_CODE;
    }

    out_normalized_code = std::move(normalized);
    state_ = GuardChallengeState::Submitted;
    return RS_OK;
}

rs_error_t GuardChallengeStateMachine::record_verification_result(
    bool accepted,
    bool code_incorrect,
    bool challenge_expired) noexcept {
    if (state_ != GuardChallengeState::Submitted) {
        return RS_ERR_INVALID_ARG;
    }
    if (accepted) {
        challenge_.previous_incorrect = false;
        state_ = GuardChallengeState::Accepted;
        return RS_OK;
    }
    if (challenge_expired) {
        state_ = GuardChallengeState::Expired;
        return RS_ERR_TIMEOUT;
    }
    if (code_incorrect) {
        challenge_.previous_incorrect = true;
        if (attempts_used_ >= max_attempts_) {
            state_ = GuardChallengeState::Exhausted;
            return RS_ERR_RATE_LIMITED;
        }
        state_ = GuardChallengeState::AwaitingCode;
        return RS_ERR_INVALID_GUARD_CODE;
    }
    state_ = GuardChallengeState::AwaitingCode;
    return RS_OK;
}

rs_error_t GuardChallengeStateMachine::confirm_device_approval() noexcept {
    if (state_ == GuardChallengeState::Cancelled) {
        return RS_ERR_CANCELLED;
    }
    if (state_ == GuardChallengeState::Expired) {
        return RS_ERR_TIMEOUT;
    }
    if (state_ != GuardChallengeState::AwaitingConfirmation ||
        challenge_.method != RS_GUARD_DEVICE_CONFIRMATION) {
        return RS_ERR_INVALID_ARG;
    }
    state_ = GuardChallengeState::Accepted;
    return RS_OK;
}

void GuardChallengeStateMachine::cancel() noexcept {
    if (state_ != GuardChallengeState::Accepted) {
        state_ = GuardChallengeState::Cancelled;
    }
}

void GuardChallengeStateMachine::expire() noexcept {
    if (state_ != GuardChallengeState::Accepted && state_ != GuardChallengeState::Cancelled) {
        state_ = GuardChallengeState::Expired;
    }
}

void GuardChallengeStateMachine::reset() noexcept {
    state_ = GuardChallengeState::Idle;
    challenge_ = GuardChallenge{};
    offered_ = 0;
    attempts_used_ = 0;
}

uint32_t GuardChallengeStateMachine::attempts_remaining() const noexcept {
    if (attempts_used_ >= max_attempts_) {
        return 0;
    }
    return max_attempts_ - attempts_used_;
}

} // namespace readysteam::auth
