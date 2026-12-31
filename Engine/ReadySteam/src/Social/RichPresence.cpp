// SPDX-License-Identifier: GPL-3.0-only
#include "Social/RichPresence.hpp"

#include "Core/ErrorMapping.hpp"
#include "Core/StringUtils.hpp"

#include "steammessages_clientserver_2.pb.h"

#include <algorithm>
#include <cctype>

namespace readysteam::social {

namespace {

bool has_ascii_control(std::string_view s) noexcept {
    for (unsigned char ch : s) {
        if (ch < 0x20u || ch == 0x7Fu) {
            return true;
        }
    }
    return false;
}

bool serialize_proto(const google::protobuf::MessageLite& msg, std::vector<uint8_t>& out) {
    const size_t size = msg.ByteSizeLong();
    out.resize(size);
    if (size == 0) {
        return true;
    }
    return msg.SerializeToArray(out.data(), static_cast<int>(size));
}

} // namespace

std::optional<std::string> RichPresenceEntry::find_value(std::string_view key) const {
    for (const auto& [k, v] : kvs) {
        if (k == key) {
            return v;
        }
    }
    return std::nullopt;
}

std::optional<std::string> RichPresenceEntry::connect_string() const {
    auto val = find_value("connect");
    if (!val.has_value() || !RichPresence::valid_join_connect(*val)) {
        return std::nullopt;
    }
    return val;
}

void RichPresence::reset() {
    std::lock_guard<std::mutex> lock(mutex_);
    cache_.clear();
    insertion_order_.clear();
}

void RichPresence::invalidate_self(uint64_t self_steam_id) {
    if (self_steam_id == 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = cache_.begin(); it != cache_.end();) {
        if (it->first.steam_id == self_steam_id) {
            it = cache_.erase(it);
        } else {
            ++it;
        }
    }
    insertion_order_.erase(
        std::remove_if(insertion_order_.begin(), insertion_order_.end(),
            [self_steam_id](const CacheKey& k) { return k.steam_id == self_steam_id; }),
        insertion_order_.end());
}

bool RichPresence::is_valid_kv_key(std::string_view key) noexcept {
    return !key.empty() && key.size() <= kMaxKeyBytes && !has_ascii_control(key);
}

bool RichPresence::is_valid_kv_value(std::string_view value) noexcept {
    return value.size() <= kMaxValueBytes && value.find('\0') == std::string_view::npos;
}

bool RichPresence::valid_join_connect(std::string_view connect) noexcept {
    if (connect.empty() || connect.size() > kMaxValueBytes) {
        return false;
    }
    bool all_ws = true;
    for (unsigned char ch : connect) {
        if (ch < 0x20u || ch == 0x7Fu) {
            return false;
        }
        if (std::isspace(ch) == 0) {
            all_ws = false;
        }
    }
    return !all_ws;
}

std::vector<RichPresenceEntry> RichPresence::on_packet(
    uint64_t self_steam_id,
    const protocol::DecodedPacket& pkt,
    const FriendCheckFn& is_friend) {
    std::vector<RichPresenceEntry> accepted;
    if (!pkt.is_proto || pkt.emsg != protocol::EMsg::ClientRichPresenceInfo) {
        return accepted;
    }
    const uint32_t app_id = pkt.proto_header.has_routing_appid()
        ? pkt.proto_header.routing_appid()
        : 0u;
    if (app_id == 0) {
        return accepted;
    }

    CMsgClientRichPresenceInfo info;
    if (!info.ParseFromArray(pkt.body.data(), static_cast<int>(pkt.body.size()))) {
        if (logger_) {
            logger_->warn("RichPresence", "Failed to parse CMsgClientRichPresenceInfo");
        }
        return accepted;
    }

    const int item_count = std::min<int>(info.rich_presence_size(), static_cast<int>(kMaxPacketItems));
    for (int i = 0; i < item_count; ++i) {
        const auto& item = info.rich_presence(i);
        const uint64_t user_id = item.steamid_user();
        if (!core::is_valid_individual_steam_id(user_id)) {
            continue;
        }
        const bool is_self = (self_steam_id != 0 && user_id == self_steam_id);
        if (!is_self && (!is_friend || !is_friend(user_id))) {
            continue;
        }

        RichPresenceEntry entry;
        entry.friend_steam_id = user_id;
        entry.app_id = app_id;

        const int kv_count = std::min<int>(item.rich_presense_size(), static_cast<int>(kMaxKvsPerItem));
        std::unordered_map<std::string, size_t> key_index;
        for (int j = 0; j < kv_count; ++j) {
            const auto& kv = item.rich_presense(j);
            if (!is_valid_kv_key(kv.key()) || !is_valid_kv_value(kv.value())) {
                continue;
            }
            auto existing = key_index.find(kv.key());
            if (existing != key_index.end()) {
                entry.kvs[existing->second].second = kv.value();
            } else {
                key_index.emplace(kv.key(), entry.kvs.size());
                entry.kvs.emplace_back(kv.key(), kv.value());
            }
        }

        {
            std::lock_guard<std::mutex> lock(mutex_);
            const CacheKey key{app_id, user_id};
            if (cache_.find(key) == cache_.end()) {
                while (cache_.size() >= kMaxCacheEntries && !insertion_order_.empty()) {
                    const CacheKey oldest = insertion_order_.front();
                    insertion_order_.pop_front();
                    cache_.erase(oldest);
                }
                insertion_order_.push_back(key);
            }
            cache_[key] = entry;
        }
        accepted.push_back(std::move(entry));
    }

    return accepted;
}

std::optional<RichPresenceEntry> RichPresence::get_entry(uint32_t app_id, uint64_t steam_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = cache_.find(CacheKey{app_id, steam_id});
    if (it == cache_.end()) {
        return std::nullopt;
    }
    return it->second;
}

std::optional<std::string> RichPresence::get_connect_string(uint32_t app_id, uint64_t steam_id) const {
    auto entry = get_entry(app_id, steam_id);
    if (!entry.has_value()) {
        return std::nullopt;
    }
    return entry->connect_string();
}

std::vector<RichPresenceEntry> RichPresence::entries_for_friend(uint64_t steam_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<RichPresenceEntry> out;
    for (const auto& [key, entry] : cache_) {
        if (key.steam_id == steam_id) {
            out.push_back(entry);
        }
    }
    return out;
}

size_t RichPresence::cache_size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return cache_.size();
}

RichPresenceRequestResult RichPresence::request_rich_presence(
    networking::SteamCMClient& cm_client,
    uint64_t self_steam_id,
    uint64_t peer_steam_id,
    uint32_t peer_game_app_id,
    bool is_friend) const {
    RichPresenceRequestResult res;
    if (!core::is_valid_individual_steam_id(peer_steam_id) || peer_steam_id == self_steam_id) {
        res.error = RS_ERR_INVALID_ARG;
        res.result_info = core::make_result_info(RS_ERR_INVALID_ARG, 0, RS_FAIL_REASON_NONE, 0, "invalid_request");
        return res;
    }
    if (!is_friend) {
        res.error = RS_ERR_NOT_A_FRIEND;
        res.result_info = core::make_result_info(RS_ERR_NOT_A_FRIEND, 0, RS_FAIL_REASON_NONE, 0, "not_a_friend");
        return res;
    }
    if (peer_game_app_id == 0) {
        res.error = RS_ERR_GAME_JOIN_NOT_PUBLISHED;
        res.result_info = core::make_result_info(
            RS_ERR_GAME_JOIN_NOT_PUBLISHED, 0, RS_FAIL_REASON_NONE, 0, "game_join_not_published");
        return res;
    }
    if (!cm_client.is_connected() || !core::is_valid_individual_steam_id(cm_client.steam_id())) {
        res.error = RS_ERR_NOT_ONLINE;
        res.result_info = core::make_result_info(RS_ERR_NOT_ONLINE, 0, RS_FAIL_REASON_NONE, 0, "not_online");
        return res;
    }

    CMsgClientRichPresenceRequest req;
    req.add_steamid_request(peer_steam_id);
    std::vector<uint8_t> bytes;
    if (!serialize_proto(req, bytes)) {
        res.error = RS_ERR_INTERNAL;
        res.result_info = core::make_result_info(RS_ERR_INTERNAL, 0, RS_FAIL_REASON_NONE, 0, "serialize_failed");
        return res;
    }

    ::CMsgProtoBufHeader hdr;
    hdr.set_routing_appid(peer_game_app_id);
    if (!cm_client.send_proto(protocol::EMsg::ClientRichPresenceRequest, std::move(hdr), bytes)) {
        res.error = RS_ERR_NETWORK;
        res.result_info = core::make_result_info(RS_ERR_NETWORK, 0, RS_FAIL_REASON_NONE, 0, "network_error");
        return res;
    }

    res.error = RS_OK;
    res.result_info = core::make_ok_result_info();
    res.request_sent = true;
    res.response_pending = true;
    return res;
}

GameJoinStateResult RichPresence::get_game_join_state(
    networking::SteamCMClient* cm_client,
    uint64_t self_steam_id,
    uint32_t app_id,
    bool is_playing_this_app) const {
    GameJoinStateResult res;
    res.state.header = RS_STRUCT_HEADER_INIT(rs_game_join_state_t);
    if (app_id == 0) {
        res.error = RS_ERR_INVALID_ARG;
        res.result_info = core::make_result_info(RS_ERR_INVALID_ARG, 0, RS_FAIL_REASON_NONE, 0, "invalid_game_id");
        return res;
    }

    auto cached = get_entry(app_id, self_steam_id);
    if (is_playing_this_app && cm_client && cm_client->is_connected() &&
        core::is_valid_individual_steam_id(self_steam_id)) {
        CMsgClientRichPresenceRequest req;
        req.add_steamid_request(self_steam_id);
        std::vector<uint8_t> bytes;
        if (serialize_proto(req, bytes)) {
            ::CMsgProtoBufHeader hdr;
            hdr.set_routing_appid(app_id);
            cm_client->send_proto(protocol::EMsg::ClientRichPresenceRequest, std::move(hdr), bytes);
        }
    }

    res.error = RS_OK;
    res.result_info = core::make_ok_result_info();
    res.state.app_id = app_id;
    res.state.join_available = is_playing_this_app && cached.has_value() && cached->connect_string().has_value();
    res.state.response_pending = is_playing_this_app && !cached.has_value();
    return res;
}

} // namespace readysteam::social
