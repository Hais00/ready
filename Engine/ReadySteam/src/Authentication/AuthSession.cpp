// SPDX-License-Identifier: GPL-3.0-only
#include "Authentication/AuthSession.hpp"
#include "Core/ErrorMapping.hpp"

#include <algorithm>
#include <condition_variable>
#include <mutex>

namespace readysteam::auth {

namespace {

constexpr size_t kMaxQrUrlBytes = 4096;

struct WaitState {
    std::mutex mutex;
    std::condition_variable cv;
    bool done{false};
    protocol::JobResult result;
};

} // namespace

bool AuthSession::is_valid_qr_url(const std::string& url) noexcept {
    if (url.empty() || url.size() > kMaxQrUrlBytes) {
        return false;
    }
    if (url.rfind("https://", 0) != 0) {
        return false;
    }
    for (unsigned char ch : url) {
        if (ch < 0x21 || ch == 0x7F) {
            return false;
        }
    }
    return true;
}

bool AuthSession::serialize_proto(const google::protobuf::MessageLite& msg, std::vector<uint8_t>& out) {
    const size_t size = msg.ByteSizeLong();
    out.resize(size);
    if (size == 0) {
        return true;
    }
    return msg.SerializeToArray(out.data(), static_cast<int>(size));
}

AuthResult AuthSession::poll_once(
    networking::SteamCMClient& cm_client,
    const core::Logger* logger,
    uint64_t& client_id,
    const std::vector<uint8_t>& request_id,
    std::string& last_challenge_url,
    const ChallengeUrlCallback& on_challenge_url_changed,
    std::atomic<bool>& cancel_flag,
    std::chrono::milliseconds rpc_timeout) {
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

    CAuthentication_PollAuthSessionStatus_Request req;
    req.set_client_id(client_id);
    req.set_request_id(request_id.data(), static_cast<int>(request_id.size()));

    std::vector<uint8_t> req_bytes;
    if (!serialize_proto(req, req_bytes)) {
        out.error = RS_ERR_INTERNAL;
        out.detail_code = "serialize_failed";
        return out;
    }

    auto state = std::make_shared<WaitState>();
    const uint64_t job_id = cm_client.send_service_method(
        "Authentication.PollAuthSessionStatus#1",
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
        out.detail_code = "poll_timeout";
        return out;
    }
    if (state->result.status == protocol::JobStatus::RemoteFailed) {
        out.error = RS_ERR_PROTOCOL;
        out.detail_code = "poll_remote_failed";
        return out;
    }

    const auto& pkt = state->result.packet;
    const auto eresult = static_cast<core::EResult>(pkt.proto_header.eresult());
    out.steam_eresult = static_cast<uint32_t>(eresult);
    if (eresult != core::EResult::OK) {
        out.error = core::map_eresult_to_rs_error(eresult);
        out.detail_code = "poll_eresult";
        if (logger) {
            logger->warn(
                "AuthSession",
                "PollAuthSessionStatus returned EResult=" + std::to_string(out.steam_eresult));
        }
        return out;
    }

    CAuthentication_PollAuthSessionStatus_Response resp;
    if (!resp.ParseFromArray(pkt.body.data(), static_cast<int>(pkt.body.size()))) {
        out.error = RS_ERR_PROTOCOL;
        out.detail_code = "poll_parse_failed";
        return out;
    }

    if (resp.has_new_client_id() && resp.new_client_id() != 0) {
        client_id = resp.new_client_id();
    }

    if (resp.has_new_challenge_url() && !resp.new_challenge_url().empty() &&
        resp.new_challenge_url() != last_challenge_url) {
        if (!is_valid_qr_url(resp.new_challenge_url())) {
            out.error = RS_ERR_PROTOCOL;
            out.detail_code = "invalid_qr";
            return out;
        }
        last_challenge_url = resp.new_challenge_url();
        if (on_challenge_url_changed) {
            on_challenge_url_changed(last_challenge_url);
        }
    }

    out.had_remote_interaction = resp.had_remote_interaction();
    if (!resp.refresh_token().empty()) {
        out.error = RS_OK;
        out.steam_eresult = static_cast<uint32_t>(core::EResult::OK);
        out.credentials.account_name = resp.account_name();
        out.credentials.refresh_token.assign(resp.refresh_token());
        if (!resp.access_token().empty()) {
            out.credentials.access_token.assign(resp.access_token());
        }
        if (resp.has_new_guard_data()) {
            out.credentials.new_guard_data = resp.new_guard_data();
        }
        return out;
    }

    // Still pending confirmation.
    out.error = RS_ERR_BUSY;
    out.detail_code = "poll_pending";
    return out;
}

AuthResult AuthSession::poll_until_complete(
    networking::SteamCMClient& cm_client,
    const core::Logger* logger,
    PollSessionParams params,
    const ChallengeUrlCallback& on_challenge_url_changed,
    std::atomic<bool>& cancel_flag) {
    const auto clamped_interval_ms = static_cast<int64_t>(
        std::clamp(params.interval_sec > 0.0f ? params.interval_sec : 5.0f, 1.0f, 30.0f) * 1000.0f);
    const auto interval = std::chrono::milliseconds(clamped_interval_ms);
    const auto deadline = std::chrono::steady_clock::now() +
        (params.timeout.count() > 0 ? params.timeout : std::chrono::seconds(30));

    uint64_t client_id = params.client_id;
    std::string last_url = std::move(params.initial_challenge_url);

    while (true) {
        if (cancel_flag.load(std::memory_order_acquire)) {
            AuthResult res;
            res.error = RS_ERR_CANCELLED;
            res.detail_code = "cancelled";
            return res;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            AuthResult res;
            res.error = RS_ERR_TIMEOUT;
            res.detail_code = "auth_timeout";
            return res;
        }

        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
        const auto sleep_dur = std::min(interval, remaining);
        const auto wake_at = now + sleep_dur;
        while (std::chrono::steady_clock::now() < wake_at) {
            if (cancel_flag.load(std::memory_order_acquire)) {
                AuthResult res;
                res.error = RS_ERR_CANCELLED;
                res.detail_code = "cancelled";
                return res;
            }
            const auto step = std::min<std::chrono::milliseconds>(
                std::chrono::milliseconds(50),
                std::chrono::duration_cast<std::chrono::milliseconds>(wake_at - std::chrono::steady_clock::now()));
            if (step.count() > 0) {
                std::this_thread::sleep_for(step);
            }
        }

        if (cancel_flag.load(std::memory_order_acquire)) {
            AuthResult res;
            res.error = RS_ERR_CANCELLED;
            res.detail_code = "cancelled";
            return res;
        }
        const auto remaining_after_sleep =
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
        if (remaining_after_sleep.count() <= 0) {
            AuthResult res;
            res.error = RS_ERR_TIMEOUT;
            res.detail_code = "auth_timeout";
            return res;
        }

        const auto rpc_timeout = std::min<std::chrono::milliseconds>(
            std::chrono::seconds(15), remaining_after_sleep);
        AuthResult poll = poll_once(
            cm_client,
            logger,
            client_id,
            params.request_id,
            last_url,
            on_challenge_url_changed,
            cancel_flag,
            rpc_timeout);

        if (!cancel_flag.load(std::memory_order_acquire)) {
            params.observe_interaction(poll.had_remote_interaction);
        }
        if (poll.error == RS_OK) {
            return poll;
        }
        if (poll.error != RS_ERR_BUSY) {
            return poll;
        }
    }
}

} // namespace readysteam::auth
