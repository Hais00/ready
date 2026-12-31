// SPDX-License-Identifier: GPL-3.0-only
#include "Social/SocialConfirmation.hpp"

#include "Core/ErrorMapping.hpp"
#include "Core/StringUtils.hpp"

#include "steammessages_clientserver_friends.pb.h"
#include "steammessages_player.steamclient.pb.h"

#include <algorithm>
#include <cctype>
#include <vector>

namespace readysteam::social {

namespace {

bool serialize_proto(const google::protobuf::MessageLite& msg, std::vector<uint8_t>& out) {
    const size_t size = msg.ByteSizeLong();
    out.resize(size);
    if (size == 0) {
        return true;
    }
    return msg.SerializeToArray(out.data(), static_cast<int>(size));
}

bool is_ascii_control(unsigned char ch) noexcept {
    return ch < 0x20u || ch == 0x7Fu;
}

std::string operation_for_action(rs_friend_action_t action) {
    switch (action) {
        case RS_FRIEND_ACTION_ADD:
        case RS_FRIEND_ACTION_ACCEPT_REQUEST:
            return "add_friend";
        case RS_FRIEND_ACTION_REMOVE:
        case RS_FRIEND_ACTION_DECLINE_REQUEST:
            return "remove_friend";
        case RS_FRIEND_ACTION_BLOCK:
            return "block_friend";
        case RS_FRIEND_ACTION_UNBLOCK:
            return "unblock_friend";
        default:
            return {};
    }
}

} // namespace

bool SocialConfirmation::is_valid_display_name(std::string_view display_name) noexcept {
    if (display_name.empty() || display_name.size() > 128) {
        return false;
    }
    bool all_ws = true;
    for (unsigned char ch : display_name) {
        if (is_ascii_control(ch)) {
            return false;
        }
        if (std::isspace(ch) == 0) {
            all_ws = false;
        }
    }
    return !all_ws;
}

std::shared_ptr<SocialConfirmation::PendingSlot> SocialConfirmation::begin_persona_name(
    std::string display_name) {
    const std::string key = persona_key();
    std::lock_guard<std::mutex> lock(mutex_);
    if (slots_.find(key) != slots_.end()) {
        return nullptr;
    }
    auto slot = std::make_shared<PendingSlot>();
    slot->key = key;
    slot->operation = "set_persona_name";
    slot->action = 0;
    slot->target_name = std::move(display_name);
    slots_.emplace(key, slot);
    return slot;
}

std::shared_ptr<SocialConfirmation::PendingSlot> SocialConfirmation::begin_friend_action(
    rs_friend_action_t action,
    uint64_t target_steam_id) {
    std::string op = operation_for_action(action);
    if (op.empty() || !core::is_valid_individual_steam_id(target_steam_id)) {
        return nullptr;
    }
    const std::string key = friend_key(target_steam_id);
    std::lock_guard<std::mutex> lock(mutex_);
    if (slots_.find(key) != slots_.end()) {
        return nullptr;
    }
    auto slot = std::make_shared<PendingSlot>();
    slot->key = key;
    slot->operation = std::move(op);
    slot->action = action;
    slot->target_steam_id = target_steam_id;
    slots_.emplace(key, slot);
    return slot;
}

bool SocialConfirmation::complete_slot(
    const std::shared_ptr<PendingSlot>& slot,
    uint32_t steam_eresult,
    std::string status,
    bool server_acknowledged,
    bool request_sent) {
    if (!slot) {
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = slots_.find(slot->key);
        if (it == slots_.end() || it->second != slot) {
            return false;
        }
        slots_.erase(it);
    }

    SocialMutationResult res;
    res.action = slot->action;
    res.steam_eresult = steam_eresult;
    res.target_steam_id = slot->target_steam_id;
    res.server_acknowledged = server_acknowledged;
    res.request_sent = request_sent;
    res.pending = false;
    res.status = std::move(status);

    if (server_acknowledged && steam_eresult != 0 &&
        steam_eresult != static_cast<uint32_t>(core::EResult::OK)) {
        const auto mapped = core::map_eresult_to_rs_error(static_cast<core::EResult>(steam_eresult));
        res.error = (mapped == RS_OK) ? RS_ERR_INTERNAL : mapped;
        res.result_info = core::make_result_info(
            res.error,
            steam_eresult,
            RS_FAIL_REASON_UM_RESULT,
            0,
            "social_request_failed");
    } else {
        res.error = RS_OK;
        res.result_info = core::make_result_info(RS_OK, steam_eresult);
    }

    {
        std::lock_guard<std::mutex> slock(slot->mutex);
        slot->result = std::move(res);
        slot->done = true;
    }
    slot->cv.notify_all();
    return true;
}

bool SocialConfirmation::fail_slot(const std::shared_ptr<PendingSlot>& slot) {
    if (!slot) {
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = slots_.find(slot->key);
        if (it == slots_.end() || it->second != slot) {
            return false;
        }
        slots_.erase(it);
    }
    {
        std::lock_guard<std::mutex> slock(slot->mutex);
        slot->failed = true;
        slot->done = true;
    }
    slot->cv.notify_all();
    return true;
}

SocialMutationResult SocialConfirmation::wait(
    const std::shared_ptr<PendingSlot>& slot,
    std::chrono::milliseconds timeout,
    std::atomic<bool>& cancel_flag) {
    SocialMutationResult res;
    if (!slot) {
        res.error = RS_OK;
        res.result_info = core::make_ok_result_info();
        res.server_acknowledged = false;
        res.request_sent = false;
        res.pending = true;
        res.status = "awaiting_prior_confirmation";
        return res;
    }

    const auto effective_timeout = timeout.count() > 0 ? timeout : std::chrono::seconds(15);
    const auto deadline = std::chrono::steady_clock::now() + effective_timeout;

    std::unique_lock<std::mutex> slock(slot->mutex);
    while (!slot->done) {
        if (cancel_flag.load(std::memory_order_acquire)) {
            res.error = RS_ERR_CANCELLED;
            res.result_info = core::make_result_info(RS_ERR_CANCELLED, 0, RS_FAIL_REASON_NONE, 0, "cancelled");
            res.action = slot->action;
            res.target_steam_id = slot->target_steam_id;
            res.request_sent = true;
            res.pending = true;
            res.status = "awaiting_server_confirmation";
            return res;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            // Keep slot occupied in slots_ on timeout! Only a matching callback or reset frees it.
            res.error = RS_OK;
            res.result_info = core::make_ok_result_info();
            res.action = slot->action;
            res.target_steam_id = slot->target_steam_id;
            res.server_acknowledged = false;
            res.request_sent = true;
            res.pending = true;
            res.status = "awaiting_server_confirmation";
            return res;
        }
        const auto step = std::min(
            std::chrono::milliseconds(25),
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now));
        slot->cv.wait_for(slock, step);
    }

    if (slot->cancelled_or_reset) {
        res.error = RS_ERR_DISCONNECTED;
        res.result_info = core::make_result_info(RS_ERR_DISCONNECTED, 0, RS_FAIL_REASON_NONE, 0, "disconnected");
        res.action = slot->action;
        res.target_steam_id = slot->target_steam_id;
        return res;
    }
    if (slot->failed) {
        res.error = RS_ERR_NETWORK;
        res.result_info = core::make_result_info(RS_ERR_NETWORK, 0, RS_FAIL_REASON_UM_JOB_FAILED, 0, "social_request_failed");
        res.action = slot->action;
        res.target_steam_id = slot->target_steam_id;
        return res;
    }
    return slot->result;
}

bool SocialConfirmation::on_persona_change(std::string_view returned_name, uint32_t steam_eresult) {
    std::shared_ptr<PendingSlot> match;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = slots_.find(persona_key());
        if (it != slots_.end() && it->second->target_name == returned_name) {
            match = it->second;
        }
    }
    if (!match) {
        return false;
    }
    return complete_slot(match, steam_eresult, "server_acknowledged", true, true);
}

bool SocialConfirmation::on_friend_added(uint64_t steam_id, uint32_t steam_eresult) {
    std::shared_ptr<PendingSlot> match;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = slots_.find(friend_key(steam_id));
        if (it != slots_.end() && it->second->operation == "add_friend") {
            match = it->second;
        }
    }
    if (!match) {
        return false;
    }
    return complete_slot(match, steam_eresult, "friend_request_acknowledged", true, true);
}

void SocialConfirmation::on_relationships(
    bool incremental,
    const std::unordered_map<uint64_t, rs_friend_relationship_t>& relationships) {
    std::vector<std::shared_ptr<PendingSlot>> matches;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& [key, slot] : slots_) {
            if (slot->operation != "remove_friend") {
                continue;
            }
            auto rit = relationships.find(slot->target_steam_id);
            const bool removed = (rit != relationships.end())
                ? (rit->second == RS_FRIEND_REL_NONE)
                : !incremental;
            if (removed) {
                matches.push_back(slot);
            }
        }
    }
    for (const auto& slot : matches) {
        complete_slot(slot, 0, "relationship_removed", true, true);
    }
}

bool SocialConfirmation::on_packet(const protocol::DecodedPacket& pkt, uint64_t self_steam_id) {
    if (!pkt.is_proto) {
        return false;
    }
    switch (pkt.emsg) {
        case protocol::EMsg::ClientPersonaChangeResponse: {
            CMsgPersonaChangeResponse msg;
            if (!msg.ParseFromArray(pkt.body.data(), static_cast<int>(pkt.body.size()))) {
                return false;
            }
            return on_persona_change(msg.player_name(), msg.result());
        }
        case protocol::EMsg::ClientAddFriendResponse: {
            CMsgClientAddFriendResponse msg;
            if (!msg.ParseFromArray(pkt.body.data(), static_cast<int>(pkt.body.size())) ||
                !msg.has_eresult() || msg.eresult() == 0) {
                return false;
            }
            return on_friend_added(msg.steam_id_added(), static_cast<uint32_t>(msg.eresult()));
        }
        case protocol::EMsg::ClientFriendsList: {
            CMsgClientFriendsList msg;
            if (!msg.ParseFromArray(pkt.body.data(), static_cast<int>(pkt.body.size()))) {
                return false;
            }
            if (static_cast<uint32_t>(msg.friends_size()) > RS_MAX_FRIENDS_ITEMS) {
                return false;
            }
            std::unordered_map<uint64_t, rs_friend_relationship_t> rels;
            for (const auto& f : msg.friends()) {
                const uint64_t fid = f.ulfriendid();
                const uint32_t rel = f.efriendrelationship();
                if (!core::is_valid_individual_steam_id(fid) || fid == self_steam_id || rel > 7u) {
                    continue;
                }
                rels[fid] = static_cast<rs_friend_relationship_t>(rel);
            }
            on_relationships(msg.bincremental(), rels);
            return true;
        }
        default:
            return false;
    }
}

void SocialConfirmation::reset() {
    std::unordered_map<std::string, std::shared_ptr<PendingSlot>> stale;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stale.swap(slots_);
    }
    for (auto& [key, slot] : stale) {
        {
            std::lock_guard<std::mutex> slock(slot->mutex);
            slot->cancelled_or_reset = true;
            slot->done = true;
        }
        slot->cv.notify_all();
    }
}

bool SocialConfirmation::has_pending_persona() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return slots_.find(persona_key()) != slots_.end();
}

bool SocialConfirmation::has_pending_friend(uint64_t target_steam_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return slots_.find(friend_key(target_steam_id)) != slots_.end();
}

size_t SocialConfirmation::pending_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return slots_.size();
}

SocialMutationResult SocialConfirmation::set_persona_name(
    networking::SteamCMClient& cm_client,
    std::string_view display_name,
    std::string_view current_confirmed_name,
    rs_persona_state_t current_persona_state,
    std::atomic<bool>& cancel_flag,
    std::chrono::milliseconds timeout) {
    SocialMutationResult res;
    if (!is_valid_display_name(display_name)) {
        res.error = RS_ERR_INVALID_ARG;
        res.result_info = core::make_result_info(RS_ERR_INVALID_ARG, 0, RS_FAIL_REASON_NONE, 0, "invalid_request");
        return res;
    }
    if (cancel_flag.load(std::memory_order_acquire)) {
        res.error = RS_ERR_CANCELLED;
        res.result_info = core::make_result_info(RS_ERR_CANCELLED, 0, RS_FAIL_REASON_NONE, 0, "cancelled");
        return res;
    }
    if (!cm_client.is_connected() || !core::is_valid_individual_steam_id(cm_client.steam_id())) {
        res.error = RS_ERR_NOT_ONLINE;
        res.result_info = core::make_result_info(RS_ERR_NOT_ONLINE, 0, RS_FAIL_REASON_NONE, 0, "not_online");
        return res;
    }

    auto slot = begin_persona_name(std::string(display_name));
    if (!slot) {
        return wait(nullptr, timeout, cancel_flag);
    }
    if (display_name == current_confirmed_name) {
        complete_slot(slot, 0, "unchanged", false, false);
        res.error = RS_OK;
        res.result_info = core::make_ok_result_info();
        res.server_acknowledged = false;
        res.request_sent = false;
        res.pending = false;
        res.status = "unchanged";
        return res;
    }

    CMsgClientChangeStatus msg;
    msg.set_persona_state(static_cast<uint32_t>(current_persona_state));
    msg.set_player_name(std::string(display_name));
    msg.set_persona_set_by_user(true);
    std::vector<uint8_t> bytes;
    if (!serialize_proto(msg, bytes)) {
        fail_slot(slot);
        res.error = RS_ERR_INTERNAL;
        res.result_info = core::make_result_info(RS_ERR_INTERNAL, 0, RS_FAIL_REASON_NONE, 0, "serialize_failed");
        return res;
    }
    ::CMsgProtoBufHeader hdr;
    if (!cm_client.send_proto(protocol::EMsg::ClientChangeStatus, std::move(hdr), bytes)) {
        fail_slot(slot);
        res.error = RS_ERR_NETWORK;
        res.result_info = core::make_result_info(RS_ERR_NETWORK, 0, RS_FAIL_REASON_NONE, 0, "network_error");
        return res;
    }

    return wait(slot, timeout, cancel_flag);
}

SocialMutationResult SocialConfirmation::friend_action(
    networking::SteamCMClient& cm_client,
    rs_friend_action_t action,
    uint64_t self_steam_id,
    uint64_t target_steam_id,
    rs_friend_relationship_t current_relationship,
    std::atomic<bool>& cancel_flag,
    std::chrono::milliseconds timeout,
    const RpcSender& custom_rpc) {
    SocialMutationResult res;
    res.action = action;
    res.target_steam_id = target_steam_id;

    if (action < RS_FRIEND_ACTION_ADD || action > RS_FRIEND_ACTION_DECLINE_REQUEST ||
        !core::is_valid_individual_steam_id(target_steam_id) ||
        target_steam_id == self_steam_id) {
        res.error = RS_ERR_INVALID_ARG;
        res.result_info = core::make_result_info(RS_ERR_INVALID_ARG, 0, RS_FAIL_REASON_NONE, 0, "invalid_request");
        return res;
    }
    if (cancel_flag.load(std::memory_order_acquire)) {
        res.error = RS_ERR_CANCELLED;
        res.result_info = core::make_result_info(RS_ERR_CANCELLED, 0, RS_FAIL_REASON_NONE, 0, "cancelled");
        return res;
    }
    if (!custom_rpc && (!cm_client.is_connected() || !core::is_valid_individual_steam_id(cm_client.steam_id()))) {
        res.error = RS_ERR_NOT_ONLINE;
        res.result_info = core::make_result_info(RS_ERR_NOT_ONLINE, 0, RS_FAIL_REASON_NONE, 0, "not_online");
        return res;
    }

    if ((action == RS_FRIEND_ACTION_ACCEPT_REQUEST || action == RS_FRIEND_ACTION_DECLINE_REQUEST) &&
        current_relationship != RS_FRIEND_REL_REQUEST_RECIPIENT) {
        res.error = RS_ERR_REQUEST_NO_LONGER_PENDING;
        res.result_info = core::make_result_info(
            RS_ERR_REQUEST_NO_LONGER_PENDING, 0, RS_FAIL_REASON_NONE, 0, "request_no_longer_pending");
        return res;
    }

    if (action == RS_FRIEND_ACTION_REMOVE && current_relationship == RS_FRIEND_REL_NONE) {
        res.error = RS_OK;
        res.result_info = core::make_ok_result_info();
        res.server_acknowledged = false;
        res.request_sent = false;
        res.pending = false;
        res.status = "unchanged";
        return res;
    }

    auto slot = begin_friend_action(action, target_steam_id);
    if (!slot) {
        return wait(nullptr, timeout, cancel_flag);
    }

    if (action == RS_FRIEND_ACTION_ADD || action == RS_FRIEND_ACTION_ACCEPT_REQUEST) {
        CMsgClientAddFriend msg;
        msg.set_steamid_to_add(target_steam_id);
        std::vector<uint8_t> bytes;
        if (!serialize_proto(msg, bytes)) {
            fail_slot(slot);
            res.error = RS_ERR_INTERNAL;
            res.result_info = core::make_result_info(RS_ERR_INTERNAL, 0, RS_FAIL_REASON_NONE, 0, "serialize_failed");
            return res;
        }
        ::CMsgProtoBufHeader hdr;
        if (!cm_client.send_proto(protocol::EMsg::ClientAddFriend, std::move(hdr), bytes)) {
            fail_slot(slot);
            res.error = RS_ERR_NETWORK;
            res.result_info = core::make_result_info(RS_ERR_NETWORK, 0, RS_FAIL_REASON_NONE, 0, "network_error");
            return res;
        }
        return wait(slot, timeout, cancel_flag);
    }

    if (action == RS_FRIEND_ACTION_REMOVE || action == RS_FRIEND_ACTION_DECLINE_REQUEST) {
        CMsgClientRemoveFriend msg;
        msg.set_friendid(target_steam_id);
        std::vector<uint8_t> bytes;
        if (!serialize_proto(msg, bytes)) {
            fail_slot(slot);
            res.error = RS_ERR_INTERNAL;
            res.result_info = core::make_result_info(RS_ERR_INTERNAL, 0, RS_FAIL_REASON_NONE, 0, "serialize_failed");
            return res;
        }
        ::CMsgProtoBufHeader hdr;
        if (!cm_client.send_proto(protocol::EMsg::ClientRemoveFriend, std::move(hdr), bytes)) {
            fail_slot(slot);
            res.error = RS_ERR_NETWORK;
            res.result_info = core::make_result_info(RS_ERR_NETWORK, 0, RS_FAIL_REASON_NONE, 0, "network_error");
            return res;
        }
        return wait(slot, timeout, cancel_flag);
    }

    // RS_FRIEND_ACTION_BLOCK / RS_FRIEND_ACTION_UNBLOCK via Player.IgnoreFriend#1 (job-tracked)
    CPlayer_IgnoreFriend_Request req;
    req.set_steamid(target_steam_id);
    req.set_unignore(action == RS_FRIEND_ACTION_UNBLOCK);
    std::vector<uint8_t> bytes;
    if (!serialize_proto(req, bytes)) {
        fail_slot(slot);
        res.error = RS_ERR_INTERNAL;
        res.result_info = core::make_result_info(RS_ERR_INTERNAL, 0, RS_FAIL_REASON_NONE, 0, "serialize_failed");
        return res;
    }

    auto cb = [this, slot](protocol::JobResult&& jr) {
        if (jr.status != protocol::JobStatus::Completed) {
            fail_slot(slot);
            return;
        }
        if (!jr.packet.proto_header.has_eresult()) {
            fail_slot(slot);
            return;
        }
        const uint32_t er = static_cast<uint32_t>(jr.packet.proto_header.eresult());
        complete_slot(slot, er, "server_acknowledged", true, true);
    };

    const uint64_t job_id = custom_rpc
        ? custom_rpc("Player.IgnoreFriend#1", bytes, std::move(cb), timeout)
        : cm_client.send_service_method("Player.IgnoreFriend#1", bytes, true, std::move(cb), timeout);

    if (job_id == protocol::kInvalidJobId) {
        fail_slot(slot);
        res.error = RS_ERR_NETWORK;
        res.result_info = core::make_result_info(RS_ERR_NETWORK, 0, RS_FAIL_REASON_NONE, 0, "network_error");
        return res;
    }

    return wait(slot, timeout, cancel_flag);
}

} // namespace readysteam::social
