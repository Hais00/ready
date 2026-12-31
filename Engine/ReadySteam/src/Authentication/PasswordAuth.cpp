// SPDX-License-Identifier: GPL-3.0-only
#include "Authentication/PasswordAuth.hpp"
#include "Authentication/GuardChallenge.hpp"
#include "Core/Crypto.hpp"
#include "Core/ErrorMapping.hpp"

#include "steammessages_auth.steamclient.pb.h"

#include <algorithm>
#include <condition_variable>
#include <mutex>
#include <vector>

namespace readysteam::auth {

namespace {

struct RpcWaitState {
    std::mutex mutex;
    std::condition_variable cv;
    bool done{false};
    protocol::JobResult result;
};

protocol::JobResult invoke_non_authed_rpc(
    networking::SteamCMClient& cm_client,
    const char* method_name,
    const std::vector<uint8_t>& req_bytes,
    std::chrono::milliseconds timeout,
    std::atomic<bool>& cancel_flag) {
    auto state = std::make_shared<RpcWaitState>();
    const uint64_t job_id = cm_client.send_service_method(
        method_name,
        req_bytes,
        false,
        [state](protocol::JobResult&& res) {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->result = std::move(res);
            state->done = true;
            state->cv.notify_all();
        },
        timeout);

    if (job_id == protocol::kInvalidJobId) {
        return protocol::JobResult{protocol::JobStatus::Disconnected, {}};
    }

    std::unique_lock<std::mutex> lock(state->mutex);
    while (!state->done) {
        if (cancel_flag.load(std::memory_order_acquire)) {
            lock.unlock();
            cm_client.cancel_job(job_id);
            return protocol::JobResult{protocol::JobStatus::Cancelled, {}};
        }
        state->cv.wait_for(lock, std::chrono::milliseconds(50));
    }
    return std::move(state->result);
}

AuthResult map_rpc_failure(protocol::JobStatus status, const char* stage) {
    AuthResult res;
    switch (status) {
        case protocol::JobStatus::Cancelled:
            res.error = RS_ERR_CANCELLED;
            res.detail_code = "cancelled";
            break;
        case protocol::JobStatus::Disconnected:
            res.error = RS_ERR_DISCONNECTED;
            res.detail_code = "disconnected";
            break;
        case protocol::JobStatus::TimedOut:
            res.error = RS_ERR_TIMEOUT;
            res.detail_code = stage;
            break;
        default:
            res.error = RS_ERR_PROTOCOL;
            res.detail_code = stage;
            break;
    }
    return res;
}

} // namespace

AuthResult PasswordAuth::authenticate(
    networking::SteamCMClient& cm_client,
    const core::Logger* logger,
    CredentialsAuthRequest& request,
    const GuardProvider& guard,
    std::atomic<bool>& cancel_flag) {
    AuthResult out;
    if (request.username.empty() || request.password.empty()) {
        out.error = RS_ERR_INVALID_ARG;
        out.detail_code = "invalid_credentials_request";
        return out;
    }
    if (cancel_flag.load(std::memory_order_acquire)) {
        out.error = RS_ERR_CANCELLED;
        out.detail_code = "cancelled";
        return out;
    }
    if (!cm_client.is_connected()) {
        out.error = RS_ERR_DISCONNECTED;
        out.detail_code = "disconnected";
        return out;
    }

    const auto total_timeout = request.timeout.count() > 0
        ? request.timeout
        : std::chrono::seconds(120);
    const auto deadline = std::chrono::steady_clock::now() + total_timeout;

    // 1. GetPasswordRSAPublicKey#1
    CAuthentication_GetPasswordRSAPublicKey_Request rsa_req;
    rsa_req.set_account_name(request.username);
    std::vector<uint8_t> rsa_req_bytes;
    if (!AuthSession::serialize_proto(rsa_req, rsa_req_bytes)) {
        out.error = RS_ERR_INTERNAL;
        out.detail_code = "serialize_failed";
        return out;
    }

    auto rsa_job = invoke_non_authed_rpc(
        cm_client,
        "Authentication.GetPasswordRSAPublicKey#1",
        rsa_req_bytes,
        std::min<std::chrono::milliseconds>(std::chrono::seconds(15), total_timeout),
        cancel_flag);
    if (rsa_job.status != protocol::JobStatus::Completed) {
        return map_rpc_failure(rsa_job.status, "rsa_key_failed");
    }

    const auto rsa_eresult = static_cast<core::EResult>(rsa_job.packet.proto_header.eresult());
    if (rsa_eresult != core::EResult::OK) {
        out.error = core::map_eresult_to_rs_error(rsa_eresult);
        out.steam_eresult = static_cast<uint32_t>(rsa_eresult);
        out.detail_code = "rsa_key_rejected";
        return out;
    }

    CAuthentication_GetPasswordRSAPublicKey_Response rsa_resp;
    if (!rsa_resp.ParseFromArray(
            rsa_job.packet.body.data(),
            static_cast<int>(rsa_job.packet.body.size())) ||
        rsa_resp.publickey_mod().empty() ||
        rsa_resp.publickey_exp().empty()) {
        out.error = RS_ERR_PROTOCOL;
        out.detail_code = "rsa_key_parse_failed";
        return out;
    }

    // 2. RSA PKCS#1 v1.5 encryption of UTF-8 password
    std::vector<uint8_t> ciphertext;
    if (!core::rsa_encrypt_pkcs1(
            rsa_resp.publickey_mod(),
            rsa_resp.publickey_exp(),
            request.password.span(),
            ciphertext)) {
        out.error = RS_ERR_INTERNAL;
        out.detail_code = "rsa_encrypt_failed";
        return out;
    }
    // No password is retained while waiting for the user or switching methods.
    request.password.clear();
    const std::string encrypted_b64 = core::base64_encode(ciphertext);
    if (encrypted_b64.empty()) {
        out.error = RS_ERR_INTERNAL;
        out.detail_code = "rsa_encode_failed";
        return out;
    }

    // 3. BeginAuthSessionViaCredentials#1
    const std::string friendly_name = request.device_friendly_name.empty()
        ? std::string("Ready for macOS")
        : request.device_friendly_name.substr(0, 128);

    CAuthentication_BeginAuthSessionViaCredentials_Request begin_req;
    begin_req.set_device_friendly_name(friendly_name);
    begin_req.set_account_name(request.username);
    begin_req.set_encrypted_password(encrypted_b64);
    begin_req.set_encryption_timestamp(rsa_resp.timestamp());
    begin_req.set_remember_login(request.persistent_session);
    begin_req.set_platform_type(k_EAuthTokenPlatformType_SteamClient);
    begin_req.set_persistence(
        request.persistent_session
            ? k_ESessionPersistence_Persistent
            : k_ESessionPersistence_Ephemeral);
    begin_req.set_website_id("Client");
    if (!request.guard_data.empty()) {
        begin_req.set_guard_data(request.guard_data);
    }

    auto* details = begin_req.mutable_device_details();
    details->set_device_friendly_name(friendly_name);
    details->set_platform_type(k_EAuthTokenPlatformType_SteamClient);
    details->set_os_type(default_client_os_type());
    details->set_gaming_device_type(1u);

    std::vector<uint8_t> begin_bytes;
    if (!AuthSession::serialize_proto(begin_req, begin_bytes)) {
        out.error = RS_ERR_INTERNAL;
        out.detail_code = "serialize_failed";
        return out;
    }

    auto begin_rem = std::chrono::duration_cast<std::chrono::milliseconds>(
        deadline - std::chrono::steady_clock::now());
    if (begin_rem.count() <= 0) {
        out.error = RS_ERR_TIMEOUT;
        out.detail_code = "auth_timeout";
        return out;
    }

    auto begin_job = invoke_non_authed_rpc(
        cm_client,
        "Authentication.BeginAuthSessionViaCredentials#1",
        begin_bytes,
        std::min<std::chrono::milliseconds>(std::chrono::seconds(15), begin_rem),
        cancel_flag);
    if (begin_job.status != protocol::JobStatus::Completed) {
        return map_rpc_failure(begin_job.status, "credentials_begin_failed");
    }

    const auto begin_eresult = static_cast<core::EResult>(begin_job.packet.proto_header.eresult());
    out.steam_eresult = static_cast<uint32_t>(begin_eresult);
    if (begin_eresult != core::EResult::OK) {
        out.error = core::map_eresult_to_rs_error(begin_eresult);
        out.detail_code = "credentials_rejected";
        return out;
    }

    CAuthentication_BeginAuthSessionViaCredentials_Response begin_resp;
    if (!begin_resp.ParseFromArray(
            begin_job.packet.body.data(),
            static_cast<int>(begin_job.packet.body.size()))) {
        out.error = RS_ERR_PROTOCOL;
        out.detail_code = "credentials_parse_failed";
        return out;
    }

    if (begin_resp.allowed_confirmations_size() == 0) {
        out.error = RS_ERR_PROTOCOL;
        out.detail_code = "no_allowed_confirmations";
        return out;
    }

    uint8_t offered = 0;
    bool no_guard = false;
    for (const auto& option : begin_resp.allowed_confirmations()) {
        switch (option.confirmation_type()) {
            case k_EAuthSessionGuardType_None: no_guard = true; break;
            case k_EAuthSessionGuardType_DeviceConfirmation:
                offered |= GuardChallengeStateMachine::bit(RS_GUARD_DEVICE_CONFIRMATION); break;
            case k_EAuthSessionGuardType_DeviceCode:
                offered |= GuardChallengeStateMachine::bit(RS_GUARD_DEVICE_CODE); break;
            case k_EAuthSessionGuardType_EmailCode:
                offered |= GuardChallengeStateMachine::bit(RS_GUARD_EMAIL_CODE); break;
            default: break;
        }
    }
    if (!no_guard && !offered) {
        out.error = RS_ERR_NOT_IMPLEMENTED;
        out.detail_code = "unsupported_guard_method";
        return out;
    }

    PollSessionParams params;
    params.client_id = begin_resp.client_id();
    params.request_id.assign(begin_resp.request_id().begin(), begin_resp.request_id().end());
    params.interval_sec = begin_resp.has_interval() ? begin_resp.interval() : 5.0f;
    if (!params.client_id || params.request_id.empty()) {
        out.error = RS_ERR_PROTOCOL;
        out.detail_code = "invalid_auth_session";
        return out;
    }
    std::string unused_url;
    auto remaining = [&] {
        return std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
    };
    auto poll = [&] {
        const auto rem = remaining();
        if (rem.count() <= 0) return map_rpc_failure(protocol::JobStatus::TimedOut, "auth_timeout");
        return AuthSession::poll_once(cm_client, logger, params.client_id, params.request_id,
            unused_url, {}, cancel_flag, std::min<std::chrono::milliseconds>(std::chrono::seconds(15), rem));
    };
    if (!no_guard) {
        const auto preferred = offered & GuardChallengeStateMachine::bit(RS_GUARD_DEVICE_CONFIRMATION)
            ? RS_GUARD_DEVICE_CONFIRMATION : offered & GuardChallengeStateMachine::bit(RS_GUARD_DEVICE_CODE)
            ? RS_GUARD_DEVICE_CODE : RS_GUARD_EMAIL_CODE;
        const auto interval = std::chrono::milliseconds(static_cast<int64_t>(
            std::clamp(params.interval_sec > 0 ? params.interval_sec : 5.0f, 1.0f, 30.0f) * 1000.0f));
        auto next_poll = std::chrono::steady_clock::now() + interval;
        bool previous_incorrect = false;
        while (true) {
            if (cancel_flag.load(std::memory_order_acquire)) {
                return map_rpc_failure(protocol::JobStatus::Cancelled, "cancelled");
            }
            if (remaining().count() <= 0) return map_rpc_failure(protocol::JobStatus::TimedOut, "guard_timeout");
            rs_guard_method_t method = preferred;
            std::string code;
            out.error = guard ? guard(offered, preferred, previous_incorrect, next_poll, deadline, method, code)
                              : RS_ERR_AUTH_REQUIRED;
            if (out.error != RS_OK) {
                out.detail_code = out.error == RS_ERR_TIMEOUT ? "guard_timeout" :
                    out.error == RS_ERR_CANCELLED ? "cancelled" : "guard_unavailable";
                return out;
            }
            previous_incorrect = false;
            if (cancel_flag.load(std::memory_order_acquire)) {
                return map_rpc_failure(protocol::JobStatus::Cancelled, "cancelled");
            }
            if (!(offered & GuardChallengeStateMachine::bit(method))) {
                out.error = RS_ERR_INVALID_ARG;
                out.detail_code = "guard_not_offered";
                return out;
            }
            if (method == RS_GUARD_DEVICE_CONFIRMATION) {
                auto status = poll();
                if (status.error != RS_ERR_BUSY) return status;
                next_poll = std::chrono::steady_clock::now() + interval;
                continue;
            }
            if (code.empty()) {
                out.error = RS_ERR_INVALID_GUARD_CODE;
                out.detail_code = "empty_guard_code";
                return out;
            }

            CAuthentication_UpdateAuthSessionWithSteamGuardCode_Request guard_req;
            guard_req.set_client_id(params.client_id);
            guard_req.set_steamid(begin_resp.steamid());
            guard_req.set_code(code);
            guard_req.set_code_type(method == RS_GUARD_EMAIL_CODE
                ? k_EAuthSessionGuardType_EmailCode : k_EAuthSessionGuardType_DeviceCode);

            std::vector<uint8_t> guard_bytes;
            if (!AuthSession::serialize_proto(guard_req, guard_bytes)) {
                out.error = RS_ERR_INTERNAL;
                out.detail_code = "serialize_failed";
                return out;
            }

            const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - std::chrono::steady_clock::now());
            if (rem.count() <= 0) {
                out.error = RS_ERR_TIMEOUT;
                out.detail_code = "guard_timeout";
                return out;
            }

            auto guard_job = invoke_non_authed_rpc(
                cm_client,
                "Authentication.UpdateAuthSessionWithSteamGuardCode#1",
                guard_bytes,
                std::min<std::chrono::milliseconds>(std::chrono::seconds(15), rem),
                cancel_flag);
            if (guard_job.status != protocol::JobStatus::Completed) {
                return map_rpc_failure(guard_job.status, "guard_submit_failed");
            }

            const auto gres = static_cast<core::EResult>(guard_job.packet.proto_header.eresult());
            if (gres == core::EResult::OK || gres == core::EResult::DuplicateRequest) {
                break;
            }
            if (gres == core::EResult::InvalidLoginAuthCode ||
                gres == core::EResult::TwoFactorCodeMismatch ||
                gres == core::EResult::ExpiredLoginAuthCode) {
                previous_incorrect = true;
                continue;
            }

            out.steam_eresult = static_cast<uint32_t>(gres);
            out.error = core::map_eresult_to_rs_error(gres);
            out.detail_code = "guard_rejected";
            return out;
        }
    }

    // A code accepted by the update RPC is not authorization. Only a
    // successful poll on the original request may complete sign-in.
    auto status = poll();
    if (status.error != RS_ERR_BUSY) return status;
    params.timeout = remaining();
    if (params.timeout.count() <= 0) return map_rpc_failure(protocol::JobStatus::TimedOut, "auth_timeout");
    return AuthSession::poll_until_complete(cm_client, logger, std::move(params), {}, cancel_flag);
}

} // namespace readysteam::auth
