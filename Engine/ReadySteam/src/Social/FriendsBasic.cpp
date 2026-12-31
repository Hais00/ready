// SPDX-License-Identifier: GPL-3.0-only
#include "Social/FriendsBasic.hpp"
#include "Core/StringUtils.hpp"

#include "steammessages_clientserver_friends.pb.h"

#include <algorithm>
#include <span>

namespace readysteam::social {

namespace {

// Matches SteamKit2 SteamConfigurationState.DefaultPersonaStateFlags
// Status(1) | PlayerName(2) | QueryPort(4) | SourceID(8) | Presence(16) | LastSeen(64) | GameExtraInfo(256) | GameDataBlob(512) | RichPresence(4096)
constexpr uint32_t kDefaultPersonaStateFlags = 1u | 2u | 4u | 8u | 16u | 64u | 256u | 512u | 4096u;
constexpr uint32_t kFlagPlayerName = 2u;
constexpr uint32_t kFlagPresence = 16u;
constexpr uint32_t kFlagGameExtraInfo = 256u;
constexpr uint32_t kFlagGameDataBlob = 512u;

std::string bound_text(std::string_view text, size_t max_len = 255) {
    if (text.size() > max_len) {
        return std::string(text.substr(0, max_len));
    }
    return std::string(text);
}

std::string format_avatar_hash(const std::string& raw) {
    if (raw.size() != 20) {
        return {};
    }
    bool all_zero = true;
    for (unsigned char b : raw) {
        if (b != 0) {
            all_zero = false;
            break;
        }
    }
    if (all_zero) {
        return {};
    }
    return core::hex_encode(
        std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(raw.data()), raw.size()),
        false);
}

uint32_t extract_game_app_id(uint32_t game_played_app_id, uint64_t gameid) noexcept {
    if (game_played_app_id > 0) {
        return game_played_app_id;
    }
    // SteamKit GameID: AppType == 0 (App) is bits 24..31 == 0, AppID is lower 24 bits.
    const uint64_t app_type = (gameid >> 24) & 0xFFu;
    const uint32_t low = static_cast<uint32_t>(gameid & 0xFFFFFFu);
    if (app_type == 0 && low > 0 && gameid == low) {
        return low;
    }
    return 0;
}

} // namespace

void FriendsBasic::reset() {
    std::lock_guard<std::mutex> lock(mutex_);
    self_ = {};
    friends_.clear();
}

void FriendsBasic::set_self(uint64_t steam_id, std::string account_name) {
    std::lock_guard<std::mutex> lock(mutex_);
    self_.steam_id = steam_id;
    self_.account_name = bound_text(account_name, 127);
    if (self_.display_name.empty()) {
        self_.display_name = self_.account_name;
    }
}

void FriendsBasic::set_self_persona_state(rs_persona_state_t state) {
    std::lock_guard<std::mutex> lock(mutex_);
    self_.persona_state = state;
}

void FriendsBasic::set_self_display_name(std::string display_name) {
    std::lock_guard<std::mutex> lock(mutex_);
    self_.display_name = bound_text(display_name, 255);
}

SelfPersonaState FriendsBasic::self_persona() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return self_;
}

bool FriendsBasic::on_friends_list(
    const protocol::DecodedPacket& pkt,
    networking::SteamCMClient& cm_client,
    bool& out_incremental,
    std::vector<FriendRecord>& out_friends) {
    out_friends.clear();
    if (pkt.emsg != protocol::EMsg::ClientFriendsList || !pkt.is_proto) {
        return false;
    }

    CMsgClientFriendsList msg;
    if (!msg.ParseFromArray(pkt.body.data(), static_cast<int>(pkt.body.size()))) {
        return false;
    }
    if (static_cast<uint32_t>(msg.friends_size()) > RS_MAX_FRIENDS_ITEMS) {
        return false;
    }

    out_incremental = msg.bincremental();
    std::vector<uint64_t> request_ids;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!out_incremental) {
            friends_.clear();
        }
        for (const auto& f : msg.friends()) {
            const uint64_t fid = f.ulfriendid();
            const uint32_t rel = f.efriendrelationship();
            if (!core::is_valid_individual_steam_id(fid) || fid == self_.steam_id || rel > 7u) {
                continue;
            }
            if (rel == RS_FRIEND_REL_NONE) {
                friends_.erase(fid);
            } else {
                auto& rec = friends_[fid];
                rec.steam_id = fid;
                rec.relationship = static_cast<rs_friend_relationship_t>(rel);
                if (!out_incremental) {
                    request_ids.push_back(fid);
                }
            }
        }
        out_friends.reserve(friends_.size());
        for (const auto& [fid, rec] : friends_) {
            out_friends.push_back(rec);
        }
    }

    std::sort(out_friends.begin(), out_friends.end(),
        [](const FriendRecord& a, const FriendRecord& b) {
            return a.steam_id < b.steam_id;
        });

    if (!request_ids.empty() && cm_client.is_connected()) {
        CMsgClientRequestFriendData req;
        req.set_persona_state_requested(kDefaultPersonaStateFlags);
        for (uint64_t fid : request_ids) {
            req.add_friends(fid);
        }
        std::vector<uint8_t> bytes(req.ByteSizeLong());
        if (!bytes.empty()) {
            req.SerializeWithCachedSizesToArray(bytes.data());
        }
        ::CMsgProtoBufHeader hdr;
        cm_client.send_proto(protocol::EMsg::ClientRequestFriendData, std::move(hdr), bytes);
    }

    if (logger_) {
        logger_->debug(
            "FriendsBasic",
            "Updated friends roster count=" + std::to_string(out_friends.size()) +
                " incremental=" + (out_incremental ? "true" : "false"));
    }

    return true;
}

std::pair<bool, bool> FriendsBasic::on_persona_state(
    const protocol::DecodedPacket& pkt,
    std::vector<FriendRecord>& out_updated_friends) {
    out_updated_friends.clear();
    if (pkt.emsg != protocol::EMsg::ClientPersonaState || !pkt.is_proto) {
        return {false, false};
    }

    CMsgClientPersonaState msg;
    if (!msg.ParseFromArray(pkt.body.data(), static_cast<int>(pkt.body.size()))) {
        return {false, false};
    }

    const uint32_t flags = msg.status_flags();
    bool self_updated = false;
    bool friends_updated = false;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& entry : msg.friends()) {
            const uint64_t fid = entry.friendid();
            if (!core::is_valid_individual_steam_id(fid)) {
                continue;
            }
            if (fid == self_.steam_id && self_.steam_id != 0) {
                if ((flags & kFlagPlayerName) != 0 && entry.has_player_name() &&
                    !entry.player_name().empty()) {
                    self_.display_name = bound_text(entry.player_name(), 255);
                }
                if ((flags & kFlagPresence) != 0 && entry.has_persona_state() &&
                    entry.persona_state() <= RS_PERSONA_INVISIBLE) {
                    self_.persona_state = static_cast<rs_persona_state_t>(entry.persona_state());
                }
                self_updated = true;
                continue;
            }

            auto it = friends_.find(fid);
            if (it == friends_.end()) {
                // Only cache persona state for known roster entries, or create placeholder with None?
                // SteamKit caches all individual users seen, while Friends() filters by roster.
                // Retaining only roster entries prevents unbounded memory growth.
                continue;
            }
            FriendRecord& rec = it->second;
            if ((flags & kFlagPlayerName) != 0 && entry.has_player_name()) {
                rec.display_name = bound_text(entry.player_name(), 255);
            }
            if ((flags & kFlagPresence) != 0) {
                if (entry.has_persona_state() && entry.persona_state() <= RS_PERSONA_INVISIBLE) {
                    rec.persona_state = static_cast<rs_persona_state_t>(entry.persona_state());
                }
                if (entry.has_avatar_hash()) {
                    std::string hex = format_avatar_hash(entry.avatar_hash());
                    if (!hex.empty()) {
                        rec.avatar_hash = std::move(hex);
                    }
                }
            }
            if ((flags & (kFlagGameDataBlob | kFlagGameExtraInfo)) != 0) {
                rec.game_name = bound_text(entry.game_name(), 255);
                rec.game_app_id = extract_game_app_id(entry.game_played_app_id(), entry.gameid());
            }
            out_updated_friends.push_back(rec);
            friends_updated = true;
        }
    }

    return {self_updated, friends_updated};
}

std::vector<FriendRecord> FriendsBasic::snapshot_friends() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<FriendRecord> out;
    out.reserve(friends_.size());
    for (const auto& [fid, rec] : friends_) {
        out.push_back(rec);
    }
    std::sort(out.begin(), out.end(),
        [](const FriendRecord& a, const FriendRecord& b) {
            return a.steam_id < b.steam_id;
        });
    return out;
}

std::vector<FriendRecord> FriendsBasic::fetch_page(
    uint32_t offset,
    uint32_t limit,
    uint32_t& out_total,
    uint32_t& out_next_offset,
    bool& out_has_more) const {
    auto all = snapshot_friends();
    out_total = static_cast<uint32_t>(all.size());
    if (offset >= out_total) {
        out_next_offset = out_total;
        out_has_more = false;
        return {};
    }
    const uint32_t effective_limit = (limit == 0)
        ? RS_MAX_FRIENDS_ITEMS
        : std::min<uint32_t>(limit, RS_MAX_FRIENDS_ITEMS);
    const uint32_t count = std::min<uint32_t>(effective_limit, out_total - offset);
    out_next_offset = offset + count;
    out_has_more = out_next_offset < out_total;

    std::vector<FriendRecord> page;
    page.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        page.push_back(std::move(all[offset + i]));
    }
    return page;
}

} // namespace readysteam::social
