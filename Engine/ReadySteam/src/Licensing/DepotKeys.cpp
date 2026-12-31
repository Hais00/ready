// SPDX-License-Identifier: GPL-3.0-only
#include "Licensing/DepotKeys.hpp"

#include "steammessages_clientserver_2.pb.h"

#include <openssl/crypto.h>

#include <condition_variable>
#include <mutex>

namespace readysteam::licensing {

namespace {

struct DepotKeyWaitState {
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

} // namespace

DepotKeyResult DepotKeys::parse_depot_key_response(
    uint32_t requested_depot_id,
    std::span<const uint8_t> serialized_response_body) {
    DepotKeyResult res;
    res.depot_id = requested_depot_id;

    if (requested_depot_id == 0) {
        res.error = RS_ERR_INVALID_ARG;
        res.detail_code = "invalid_depot_id";
        return res;
    }

    CMsgClientGetDepotDecryptionKeyResponse resp;
    if (!resp.ParseFromArray(
            serialized_response_body.data(),
            static_cast<int>(serialized_response_body.size()))) {
        res.error = RS_ERR_PROTOCOL;
        res.detail_code = "parse_failed";
        return res;
    }

    const uint32_t raw_er = resp.has_eresult()
        ? static_cast<uint32_t>(resp.eresult())
        : static_cast<uint32_t>(core::EResult::Fail);
    res.steam_eresult = raw_er;

    core::SecretBuffer key_buf;
    if (resp.has_depot_encryption_key() && !resp.depot_encryption_key().empty()) {
        const auto& k = resp.depot_encryption_key();
        key_buf.assign(std::span<const uint8_t>(
            reinterpret_cast<const uint8_t*>(k.data()),
            k.size()));
    }
    if (resp.has_depot_encryption_key()) {
        std::string* mut = resp.mutable_depot_encryption_key();
        if (!mut->empty()) {
            OPENSSL_cleanse(mut->data(), mut->size());
        }
        resp.clear_depot_encryption_key();
    }

    const auto er = static_cast<core::EResult>(raw_er);
    if (er != core::EResult::OK) {
        key_buf.clear();
        res.error = core::map_ownership_eresult(er);
        res.detail_code = "depot_key_denied";
        return res;
    }

    if (!resp.has_depot_id() || resp.depot_id() != requested_depot_id) {
        key_buf.clear();
        res.error = RS_ERR_PROTOCOL;
        res.detail_code = "depot_id_mismatch";
        return res;
    }

    if (key_buf.empty()) {
        res.error = RS_ERR_NOT_AUTHORIZED;
        res.detail_code = "depot_key_missing";
        return res;
    }

    res.key = std::move(key_buf);
    res.authorized = true;
    res.error = RS_OK;
    res.detail_code = "authorized";
    return res;
}

DepotKeyResult DepotKeys::fetch_depot_key(
    networking::SteamCMClient& cm_client,
    uint32_t depot_id,
    uint32_t app_id,
    const core::Logger* logger,
    std::atomic<bool>& cancel_flag,
    std::chrono::milliseconds timeout) {
    DepotKeyResult res;
    res.depot_id = depot_id;

    if (depot_id == 0 || app_id == 0) {
        res.error = RS_ERR_INVALID_ARG;
        res.detail_code = "invalid_arg";
        return res;
    }
    if (cancel_flag.load(std::memory_order_acquire)) {
        res.error = RS_ERR_CANCELLED;
        res.detail_code = "cancelled";
        return res;
    }
    if (!cm_client.is_connected()) {
        res.error = RS_ERR_NOT_ONLINE;
        res.detail_code = "not_online";
        return res;
    }

    CMsgClientGetDepotDecryptionKey req;
    req.set_depot_id(depot_id);
    req.set_app_id(app_id);

    std::vector<uint8_t> bytes;
    if (!serialize_proto(req, bytes)) {
        res.error = RS_ERR_INTERNAL;
        res.detail_code = "serialize_failed";
        return res;
    }

    auto state = std::make_shared<DepotKeyWaitState>();
    ::CMsgProtoBufHeader header;
    const uint64_t job_id = cm_client.send_proto_job(
        protocol::EMsg::ClientGetDepotDecryptionKey,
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
        res.error = RS_ERR_NETWORK;
        res.detail_code = "send_failed";
        return res;
    }

    {
        std::unique_lock<std::mutex> lock(state->mutex);
        while (!state->done) {
            if (cancel_flag.load(std::memory_order_acquire)) {
                lock.unlock();
                cm_client.cancel_job(job_id);
                res.error = RS_ERR_CANCELLED;
                res.detail_code = "cancelled";
                return res;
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
        res.error = RS_ERR_CANCELLED;
        res.detail_code = "cancelled";
        return res;
    }

    switch (state->result.status) {
        case protocol::JobStatus::Completed:
            break;
        case protocol::JobStatus::TimedOut:
            cleanse_body();
            res.error = RS_ERR_TIMEOUT;
            res.detail_code = "timeout";
            return res;
        case protocol::JobStatus::Cancelled:
            cleanse_body();
            res.error = RS_ERR_CANCELLED;
            res.detail_code = "cancelled";
            return res;
        case protocol::JobStatus::Disconnected:
            cleanse_body();
            res.error = RS_ERR_DISCONNECTED;
            res.detail_code = "disconnected";
            return res;
        case protocol::JobStatus::RemoteFailed:
        default:
            cleanse_body();
            res.error = RS_ERR_NETWORK;
            res.detail_code = "remote_failed";
            return res;
    }

    if (state->result.packet.emsg != protocol::EMsg::ClientGetDepotDecryptionKeyResponse ||
        !state->result.packet.is_proto) {
        cleanse_body();
        res.error = RS_ERR_PROTOCOL;
        res.detail_code = "unexpected_emsg";
        return res;
    }

    res = parse_depot_key_response(depot_id, state->result.packet.body);
    cleanse_body();

    if (logger) {
        logger->debug(
            "DepotKeys",
            "Depot " + std::to_string(depot_id) + " key check: status=" + res.detail_code +
                " eresult=" + std::to_string(res.steam_eresult));
    }
    return res;
}

bool DepotKeys::verify_depot_keys(
    networking::SteamCMClient& cm_client,
    const std::vector<DepotVerifyQuery>& depots,
    const core::Logger* logger,
    std::atomic<bool>& cancel_flag,
    rs_error_t& out_error,
    std::string& out_reason,
    std::chrono::milliseconds timeout) {
    out_error = RS_OK;
    out_reason.clear();

    if (depots.empty()) {
        out_error = RS_ERR_NOT_FOUND;
        out_reason = "no_selected_depots";
        return false;
    }

    for (const auto& q : depots) {
        if (cancel_flag.load(std::memory_order_acquire)) {
            out_error = RS_ERR_CANCELLED;
            out_reason = "cancelled";
            return false;
        }
        DepotKeyResult key_res = fetch_depot_key(
            cm_client, q.depot_id, q.source_app_id, logger, cancel_flag, timeout);
        const bool ok = key_res.authorized && (key_res.error == RS_OK) && !key_res.key.empty();
        key_res.zeroize();
        if (!ok) {
            out_error = key_res.error != RS_OK ? key_res.error : RS_ERR_NOT_AUTHORIZED;
            out_reason = key_res.detail_code.empty() ? "depot_key_denied" : key_res.detail_code;
            return false;
        }
    }

    return true;
}

} // namespace readysteam::licensing
