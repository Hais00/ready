// SPDX-License-Identifier: GPL-3.0-only
#include "Library/PICSBasic.hpp"
#include "Core/ErrorMapping.hpp"

#include "steammessages_clientserver_appinfo.pb.h"

#include <algorithm>

namespace readysteam::library {

namespace {

struct TokenWaitState {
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

PICSBasic::~PICSBasic() {
    reset();
}

void PICSBasic::reset() {
    std::unordered_map<uint64_t, std::shared_ptr<PendingRequest>> to_abort;
    {
        std::lock_guard<std::mutex> lock(pending_mutex_);
        to_abort.swap(pending_);
    }
    for (auto& [id, req] : to_abort) {
        std::lock_guard<std::mutex> rlock(req->mutex);
        req->aborted = true;
        req->complete = true;
        req->cv.notify_all();
    }
}

bool PICSBasic::on_product_info_response(const protocol::DecodedPacket& pkt) {
    if (pkt.emsg != protocol::EMsg::ClientPICSProductInfoResponse || !pkt.is_proto) {
        return false;
    }

    std::shared_ptr<PendingRequest> req;
    {
        std::lock_guard<std::mutex> lock(pending_mutex_);
        auto it = pending_.find(pkt.target_job_id);
        if (it == pending_.end()) {
            return false;
        }
        req = it->second;
    }

    CMsgClientPICSProductInfoResponse resp;
    if (!resp.ParseFromArray(pkt.body.data(), static_cast<int>(pkt.body.size()))) {
        std::lock_guard<std::mutex> lock(pending_mutex_);
        pending_.erase(pkt.target_job_id);
        std::lock_guard<std::mutex> rlock(req->mutex);
        req->aborted = true;
        req->complete = true;
        req->cv.notify_all();
        return true;
    }

    {
        std::lock_guard<std::mutex> rlock(req->mutex);
        for (const auto& app : resp.apps()) {
            PICSAppRecord rec;
            rec.app_id = app.appid();
            rec.change_number = app.change_number();
            rec.missing_token = app.missing_token();
            if (app.has_buffer() && !app.buffer().empty()) {
                std::string_view text(app.buffer().data(), app.buffer().size());
                while (!text.empty() && text.back() == '\0') {
                    text.remove_suffix(1);
                }
                if (!text.empty()) {
                    protocol::KeyValue kv;
                    if (protocol::KeyValue::parse_text(text, kv)) {
                        rec.kv = std::move(kv);
                    } else if (logger_) {
                        logger_->warn(
                            "PICSBasic",
                            "Failed to parse PICS text VDF for app " + std::to_string(rec.app_id));
                    }
                }
            }
            // Multipart replies can include a metadata-only record. A later
            // placeholder must not replace the parsed app in the same job.
            if (!rec.kv.children.empty() || !req->result.apps.contains(rec.app_id)) {
                req->result.apps[rec.app_id] = std::move(rec);
            }
        }

        for (const auto& pkg : resp.packages()) {
            PICSPackageRecord rec;
            rec.package_id = pkg.packageid();
            rec.change_number = pkg.change_number();
            rec.missing_token = pkg.missing_token();
            if (pkg.has_buffer() && pkg.buffer().size() > 4) {
                // SteamKit PICSProductInfoCallback skips the leading 4-byte uint32 header.
                const auto span = std::span<const uint8_t>(
                    reinterpret_cast<const uint8_t*>(pkg.buffer().data()) + 4,
                    pkg.buffer().size() - 4);
                protocol::KeyValue kv;
                if (protocol::KeyValue::parse_binary(span, kv)) {
                    rec.kv = std::move(kv);
                } else if (logger_) {
                    logger_->warn(
                        "PICSBasic",
                        "Failed to parse PICS binary KV for package " + std::to_string(rec.package_id));
                }
            }
            req->result.packages[rec.package_id] = std::move(rec);
        }

        for (uint32_t unknown_app : resp.unknown_appids()) {
            req->result.unknown_apps.push_back(unknown_app);
        }
        for (uint32_t unknown_pkg : resp.unknown_packageids()) {
            req->result.unknown_packages.push_back(unknown_pkg);
        }

        if (!resp.response_pending()) {
            req->complete = true;
            std::lock_guard<std::mutex> plock(pending_mutex_);
            pending_.erase(pkt.target_job_id);
        }
        req->cv.notify_all();
    }

    return true;
}

bool PICSBasic::fetch_access_tokens(
    networking::SteamCMClient& cm_client,
    const std::vector<uint32_t>& app_ids,
    const std::vector<uint32_t>& package_ids,
    PICSAccessTokens& out,
    std::atomic<bool>& cancel_flag,
    std::chrono::milliseconds timeout) {
    out = {};
    if (app_ids.empty() && package_ids.empty()) {
        return true;
    }
    if (cancel_flag.load(std::memory_order_acquire) || !cm_client.is_connected()) {
        return false;
    }

    CMsgClientPICSAccessTokenRequest req;
    for (uint32_t id : app_ids) {
        req.add_appids(id);
    }
    for (uint32_t id : package_ids) {
        req.add_packageids(id);
    }

    std::vector<uint8_t> bytes;
    if (!serialize_proto(req, bytes)) {
        return false;
    }

    auto state = std::make_shared<TokenWaitState>();
    ::CMsgProtoBufHeader header;
    const uint64_t job_id = cm_client.send_proto_job(
        protocol::EMsg::ClientPICSAccessTokenRequest,
        std::move(header),
        bytes,
        [state](protocol::JobResult&& res) {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->result = std::move(res);
            state->done = true;
            state->cv.notify_all();
        },
        timeout);

    if (job_id == protocol::kInvalidJobId) {
        return false;
    }

    {
        std::unique_lock<std::mutex> lock(state->mutex);
        while (!state->done) {
            if (cancel_flag.load(std::memory_order_acquire)) {
                lock.unlock();
                cm_client.cancel_job(job_id);
                return false;
            }
            state->cv.wait_for(lock, std::chrono::milliseconds(50));
        }
    }

    if (cancel_flag.load(std::memory_order_acquire) ||
        state->result.status != protocol::JobStatus::Completed) {
        return false;
    }

    CMsgClientPICSAccessTokenResponse resp;
    if (!resp.ParseFromArray(
            state->result.packet.body.data(),
            static_cast<int>(state->result.packet.body.size()))) {
        return false;
    }

    for (const auto& t : resp.app_access_tokens()) {
        out.app_tokens[t.appid()] = t.access_token();
    }
    for (const auto& t : resp.package_access_tokens()) {
        out.package_tokens[t.packageid()] = t.access_token();
    }
    return true;
}

bool PICSBasic::fetch_product_info(
    networking::SteamCMClient& cm_client,
    const std::vector<PICSQuery>& app_queries,
    const std::vector<PICSQuery>& package_queries,
    PICSProductInfoResult& out,
    std::atomic<bool>& cancel_flag,
    std::chrono::milliseconds timeout) {
    out = {};
    if (app_queries.empty() && package_queries.empty()) {
        return true;
    }
    if (cancel_flag.load(std::memory_order_acquire) || !cm_client.is_connected()) {
        return false;
    }

    CMsgClientPICSProductInfoRequest req;
    for (const auto& q : app_queries) {
        auto* a = req.add_apps();
        a->set_appid(q.id);
        a->set_access_token(q.access_token);
        a->set_only_public_obsolete(false);
    }
    for (const auto& q : package_queries) {
        auto* p = req.add_packages();
        p->set_packageid(q.id);
        p->set_access_token(q.access_token);
    }
    req.set_meta_data_only(false);

    std::vector<uint8_t> bytes;
    if (!serialize_proto(req, bytes)) {
        return false;
    }

    const uint64_t job_id = cm_client.job_id_generator().next();
    auto pending = std::make_shared<PendingRequest>();
    {
        std::lock_guard<std::mutex> lock(pending_mutex_);
        pending_[job_id] = pending;
    }

    ::CMsgProtoBufHeader header;
    header.set_jobid_source(job_id);
    if (!cm_client.send_proto(protocol::EMsg::ClientPICSProductInfoRequest, std::move(header), bytes)) {
        std::lock_guard<std::mutex> lock(pending_mutex_);
        pending_.erase(job_id);
        return false;
    }

    const auto deadline = std::chrono::steady_clock::now() + timeout;
    {
        std::unique_lock<std::mutex> lock(pending->mutex);
        while (!pending->complete) {
            if (cancel_flag.load(std::memory_order_acquire) || !cm_client.is_connected()) {
                lock.unlock();
                std::lock_guard<std::mutex> plock(pending_mutex_);
                pending_.erase(job_id);
                return false;
            }
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
                lock.unlock();
                std::lock_guard<std::mutex> plock(pending_mutex_);
                pending_.erase(job_id);
                return false;
            }
            const auto step = std::min<std::chrono::milliseconds>(
                std::chrono::milliseconds(50),
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now));
            pending->cv.wait_for(lock, step);
        }
        if (pending->aborted) {
            return false;
        }
        out = std::move(pending->result);
    }
    return true;
}

} // namespace readysteam::library
