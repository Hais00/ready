// SPDX-License-Identifier: GPL-3.0-only
#include "Licensing/OwnershipTicket.hpp"
#include "Core/StringUtils.hpp"

#include "steammessages_clientserver.pb.h"

#include <openssl/crypto.h>

#include <array>
#include <condition_variable>
#include <mutex>
#include <vector>

namespace readysteam::licensing {

namespace {

struct TicketWaitState {
    std::mutex mutex;
    std::condition_variable cv;
    bool done{false};
    protocol::JobResult result;
};

bool serialize_proto(const google::protobuf::MessageLite& msg, std::vector<uint8_t>& out) {
    const size_t size = msg.ByteSizeLong();
    out.resize(size);
    if (size == 0) {
        return true;
    }
    return msg.SerializeToArray(out.data(), static_cast<int>(size));
}

OwnershipTicketEvaluation evaluate_span_internal(
    uint32_t requested_app_id,
    uint64_t session_steam_id,
    uint32_t raw_eresult,
    uint32_t response_app_id,
    std::span<const uint8_t> ticket_span) {
    OwnershipTicketEvaluation eval;
    eval.app_id = requested_app_id;
    eval.steam_eresult = raw_eresult;
    eval.steam_id = session_steam_id;
    eval.ownership_ticket_received = !ticket_span.empty();
    eval.app_matched = (requested_app_id != 0) && (response_app_id == requested_app_id);
    eval.steam_id_present = core::is_valid_individual_steam_id(session_steam_id);

    if (!ticket_span.empty()) {
        std::array<uint8_t, 32> digest{};
        if (core::sha256(ticket_span, digest)) {
            eval.ticket_sha256 = core::hex_encode(digest, false);
        }
    }

    const auto er = static_cast<core::EResult>(raw_eresult);
    if (er != core::EResult::OK) {
        eval.authorized = false;
        eval.error = core::map_ownership_eresult(er);
        eval.stage = "eresult_denied";
        return eval;
    }

    if (!eval.app_matched) {
        eval.authorized = false;
        eval.error = RS_ERR_PROTOCOL;
        eval.stage = "app_mismatch";
        return eval;
    }

    if (!eval.ownership_ticket_received) {
        eval.authorized = false;
        eval.error = RS_ERR_NOT_AUTHORIZED;
        eval.stage = "ticket_missing";
        return eval;
    }

    if (!eval.steam_id_present) {
        eval.authorized = false;
        eval.error = RS_ERR_ACCOUNT_MISMATCH;
        eval.stage = "invalid_steam_id";
        return eval;
    }

    if (eval.ticket_sha256.size() != 64) {
        eval.authorized = false;
        eval.error = RS_ERR_INTERNAL;
        eval.stage = "digest_failed";
        return eval;
    }

    eval.authorized = true;
    eval.error = RS_OK;
    eval.stage = "authorized";
    return eval;
}

} // namespace

OwnershipTicketEvaluation OwnershipTicket::evaluate_and_zeroize(
    uint32_t requested_app_id,
    uint64_t session_steam_id,
    uint32_t raw_eresult,
    uint32_t response_app_id,
    core::SecretBuffer& ticket_bytes) {
    OwnershipTicketEvaluation eval = evaluate_span_internal(
        requested_app_id,
        session_steam_id,
        raw_eresult,
        response_app_id,
        ticket_bytes.span());
    ticket_bytes.clear();
    return eval;
}

OwnershipTicketEvaluation OwnershipTicket::evaluate_and_zeroize(
    uint32_t requested_app_id,
    uint64_t session_steam_id,
    uint32_t raw_eresult,
    uint32_t response_app_id,
    std::span<uint8_t> mutable_ticket_bytes) {
    OwnershipTicketEvaluation eval = evaluate_span_internal(
        requested_app_id,
        session_steam_id,
        raw_eresult,
        response_app_id,
        mutable_ticket_bytes);
    if (!mutable_ticket_bytes.empty()) {
        OPENSSL_cleanse(mutable_ticket_bytes.data(), mutable_ticket_bytes.size());
    }
    return eval;
}

OwnershipTicketEvaluation OwnershipTicket::parse_and_evaluate_ticket_response(
    uint32_t requested_app_id,
    uint64_t session_steam_id,
    std::span<const uint8_t> serialized_response_body) {
    if (requested_app_id == 0) {
        OwnershipTicketEvaluation eval;
        eval.error = RS_ERR_INVALID_ARG;
        eval.stage = "invalid_app_id";
        return eval;
    }

    CMsgClientGetAppOwnershipTicketResponse resp;
    if (!resp.ParseFromArray(
            serialized_response_body.data(),
            static_cast<int>(serialized_response_body.size()))) {
        OwnershipTicketEvaluation eval;
        eval.app_id = requested_app_id;
        eval.steam_id = session_steam_id;
        eval.steam_id_present = core::is_valid_individual_steam_id(session_steam_id);
        eval.error = RS_ERR_PROTOCOL;
        eval.stage = "parse_failed";
        return eval;
    }

    core::SecretBuffer ticket_buf;
    if (resp.has_ticket() && !resp.ticket().empty()) {
        const auto& t = resp.ticket();
        ticket_buf.assign(std::span<const uint8_t>(
            reinterpret_cast<const uint8_t*>(t.data()),
            t.size()));
    }
    if (resp.has_ticket()) {
        std::string* mut = resp.mutable_ticket();
        if (!mut->empty()) {
            OPENSSL_cleanse(mut->data(), mut->size());
        }
        resp.clear_ticket();
    }

    const uint32_t eresult = resp.has_eresult()
        ? resp.eresult()
        : static_cast<uint32_t>(core::EResult::Fail);
    const uint32_t resp_app_id = resp.has_app_id() ? resp.app_id() : 0u;

    return evaluate_and_zeroize(
        requested_app_id,
        session_steam_id,
        eresult,
        resp_app_id,
        ticket_buf);
}

OwnershipTicketEvaluation OwnershipTicket::fetch_and_evaluate(
    networking::SteamCMClient& cm_client,
    uint32_t app_id,
    const core::Logger* logger,
    std::atomic<bool>& cancel_flag,
    std::chrono::milliseconds timeout) {
    OwnershipTicketEvaluation eval;
    eval.app_id = app_id;

    if (app_id == 0) {
        eval.error = RS_ERR_INVALID_ARG;
        eval.stage = "invalid_app_id";
        return eval;
    }
    if (cancel_flag.load(std::memory_order_acquire)) {
        eval.error = RS_ERR_CANCELLED;
        eval.stage = "cancelled";
        return eval;
    }

    const uint64_t self_id = cm_client.steam_id();
    if (!cm_client.is_connected() || !core::is_valid_individual_steam_id(self_id)) {
        eval.error = RS_ERR_NOT_ONLINE;
        eval.stage = "not_online";
        return eval;
    }

    CMsgClientGetAppOwnershipTicket req;
    req.set_app_id(app_id);

    std::vector<uint8_t> bytes;
    if (!serialize_proto(req, bytes)) {
        eval.error = RS_ERR_INTERNAL;
        eval.stage = "serialize_failed";
        return eval;
    }

    auto state = std::make_shared<TicketWaitState>();
    ::CMsgProtoBufHeader header;
    const uint64_t job_id = cm_client.send_proto_job(
        protocol::EMsg::ClientGetAppOwnershipTicket,
        std::move(header),
        bytes,
        [state](protocol::JobResult&& jr) {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->result = std::move(jr);
            state->done = true;
            state->cv.notify_all();
        },
        timeout);

    if (job_id == protocol::kInvalidJobId) {
        eval.error = RS_ERR_NETWORK;
        eval.stage = "send_failed";
        return eval;
    }

    {
        std::unique_lock<std::mutex> lock(state->mutex);
        while (!state->done) {
            if (cancel_flag.load(std::memory_order_acquire)) {
                lock.unlock();
                cm_client.cancel_job(job_id);
                eval.error = RS_ERR_CANCELLED;
                eval.stage = "cancelled";
                return eval;
            }
            state->cv.wait_for(lock, std::chrono::milliseconds(50));
        }
    }

    auto cleanse_body = [&]() {
        if (!state->result.packet.body.empty()) {
            OPENSSL_cleanse(state->result.packet.body.data(), state->result.packet.body.size());
            state->result.packet.body.clear();
        }
    };

    if (cancel_flag.load(std::memory_order_acquire)) {
        cleanse_body();
        eval.error = RS_ERR_CANCELLED;
        eval.stage = "cancelled";
        return eval;
    }

    switch (state->result.status) {
        case protocol::JobStatus::Completed:
            break;
        case protocol::JobStatus::TimedOut:
            cleanse_body();
            eval.error = RS_ERR_TIMEOUT;
            eval.stage = "timeout";
            return eval;
        case protocol::JobStatus::Cancelled:
            cleanse_body();
            eval.error = RS_ERR_CANCELLED;
            eval.stage = "cancelled";
            return eval;
        case protocol::JobStatus::Disconnected:
            cleanse_body();
            eval.error = RS_ERR_DISCONNECTED;
            eval.stage = "disconnected";
            return eval;
        case protocol::JobStatus::RemoteFailed:
        default:
            cleanse_body();
            eval.error = RS_ERR_NETWORK;
            eval.stage = "remote_failed";
            return eval;
    }

    if (state->result.packet.emsg != protocol::EMsg::ClientGetAppOwnershipTicketResponse ||
        !state->result.packet.is_proto) {
        cleanse_body();
        eval.error = RS_ERR_PROTOCOL;
        eval.stage = "unexpected_emsg";
        return eval;
    }

    eval = parse_and_evaluate_ticket_response(
        app_id,
        self_id,
        state->result.packet.body);
    cleanse_body();

    if (logger) {
        logger->debug(
            "OwnershipTicket",
            "App " + std::to_string(app_id) + " ownership check: stage=" + eval.stage +
                " eresult=" + std::to_string(eval.steam_eresult));
    }
    return eval;
}

} // namespace readysteam::licensing
