// SPDX-License-Identifier: GPL-3.0-only
#include "Authentication/QRAuth.hpp"
#include "Core/ErrorMapping.hpp"

#include "steammessages_auth.steamclient.pb.h"

#include <algorithm>
#include <condition_variable>
#include <mutex>
#include <vector>

namespace readysteam::auth {

namespace {

struct BeginWaitState {
    std::mutex mutex;
    std::condition_variable cv;
    bool done{false};
    protocol::JobResult result;
};

} // namespace

AuthResult QRAuth::authenticate(
    networking::SteamCMClient& cm_client,
    const core::Logger* logger,
    const QRAuthRequest& request,
    const QRChallengeCallback& on_qr_challenge,
    std::atomic<bool>& cancel_flag,
    std::function<void()> on_remote_interaction) {
    AuthResult out;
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
        : std::chrono::seconds(30);
    const auto deadline = std::chrono::steady_clock::now() + total_timeout;

    const std::string friendly_name = request.device_friendly_name.empty()
        ? std::string("Ready for macOS")
        : request.device_friendly_name.substr(0, 128);

    CAuthentication_BeginAuthSessionViaQR_Request req;
    req.set_device_friendly_name(friendly_name);
    req.set_platform_type(k_EAuthTokenPlatformType_SteamClient);
    req.set_website_id("Client");

    auto* details = req.mutable_device_details();
    details->set_device_friendly_name(friendly_name);
    details->set_platform_type(k_EAuthTokenPlatformType_SteamClient);
    details->set_os_type(default_client_os_type());
    details->set_gaming_device_type(1u);

    std::vector<uint8_t> req_bytes;
    if (!AuthSession::serialize_proto(req, req_bytes)) {
        out.error = RS_ERR_INTERNAL;
        out.detail_code = "serialize_failed";
        return out;
    }

    auto state = std::make_shared<BeginWaitState>();
    const auto rpc_timeout = std::min<std::chrono::milliseconds>(
        std::chrono::seconds(15), total_timeout);
    const uint64_t job_id = cm_client.send_service_method(
        "Authentication.BeginAuthSessionViaQR#1",
        req_bytes,
        false,
        [state](protocol::JobResult&& res) {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->result = std::move(res);
            state->done = true;
            state->cv.notify_all();
        },
        rpc_timeout);

    if (job_id == protocol::kInvalidJobId) {
        out.error = RS_ERR_DISCONNECTED;
        out.detail_code = "send_failed";
        return out;
    }

    {
        std::unique_lock<std::mutex> lock(state->mutex);
        while (!state->done) {
            if (cancel_flag.load(std::memory_order_acquire)) {
                lock.unlock();
                cm_client.cancel_job(job_id);
                out.error = RS_ERR_CANCELLED;
                out.detail_code = "cancelled";
                return out;
            }
            state->cv.wait_for(lock, std::chrono::milliseconds(50));
        }
    }

    if (cancel_flag.load(std::memory_order_acquire) ||
        state->result.status == protocol::JobStatus::Cancelled) {
        out.error = RS_ERR_CANCELLED;
        out.detail_code = "cancelled";
        return out;
    }
    if (state->result.status == protocol::JobStatus::Disconnected) {
        out.error = RS_ERR_DISCONNECTED;
        out.detail_code = "disconnected";
        return out;
    }
    if (state->result.status == protocol::JobStatus::TimedOut) {
        out.error = RS_ERR_TIMEOUT;
        out.detail_code = "qr_begin_timeout";
        return out;
    }
    if (state->result.status == protocol::JobStatus::RemoteFailed) {
        out.error = RS_ERR_PROTOCOL;
        out.detail_code = "qr_begin_failed";
        return out;
    }

    const auto& pkt = state->result.packet;
    const auto eresult = static_cast<core::EResult>(pkt.proto_header.eresult());
    out.steam_eresult = static_cast<uint32_t>(eresult);
    if (eresult != core::EResult::OK) {
        out.error = core::map_eresult_to_rs_error(eresult);
        out.detail_code = "qr_begin_rejected";
        return out;
    }

    CAuthentication_BeginAuthSessionViaQR_Response resp;
    if (!resp.ParseFromArray(pkt.body.data(), static_cast<int>(pkt.body.size()))) {
        out.error = RS_ERR_PROTOCOL;
        out.detail_code = "qr_parse_failed";
        return out;
    }

    if (!AuthSession::is_valid_qr_url(resp.challenge_url()) || resp.client_id() == 0 || resp.request_id().empty()) {
        out.error = RS_ERR_PROTOCOL;
        out.detail_code = "invalid_qr";
        return out;
    }

    if (logger) {
        logger->info("QRAuth", "Received QR auth challenge");
    }

    if (on_qr_challenge) {
        on_qr_challenge(resp.challenge_url());
    }

    if (cancel_flag.load(std::memory_order_acquire)) {
        out.error = RS_ERR_CANCELLED;
        out.detail_code = "cancelled";
        return out;
    }

    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
        deadline - std::chrono::steady_clock::now());
    if (remaining.count() <= 0) {
        out.error = RS_ERR_TIMEOUT;
        out.detail_code = "auth_timeout";
        return out;
    }

    PollSessionParams poll_params;
    poll_params.client_id = resp.client_id();
    poll_params.request_id.assign(
        reinterpret_cast<const uint8_t*>(resp.request_id().data()),
        reinterpret_cast<const uint8_t*>(resp.request_id().data()) + resp.request_id().size());
    poll_params.interval_sec = resp.has_interval() ? resp.interval() : 5.0f;
    poll_params.timeout = remaining;
    poll_params.initial_challenge_url = resp.challenge_url();
    poll_params.on_remote_interaction = std::move(on_remote_interaction);

    return AuthSession::poll_until_complete(
        cm_client,
        logger,
        std::move(poll_params),
        on_qr_challenge,
        cancel_flag);
}

} // namespace readysteam::auth
