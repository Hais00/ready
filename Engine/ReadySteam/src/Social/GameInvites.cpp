// SPDX-License-Identifier: GPL-3.0-only
#include "Social/GameInvites.hpp"

#include "Core/Crypto.hpp"
#include "Core/ErrorMapping.hpp"
#include "Core/StringUtils.hpp"

#include "steammessages_clientserver.pb.h"
#include "steammessages_clientserver_mms.pb.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <ctime>

namespace readysteam::social {

namespace {

std::string generate_invite_uuid() {
    std::array<uint8_t, 16> bytes{};
    core::random_bytes(bytes);
    bytes[6] = static_cast<uint8_t>((bytes[6] & 0x0Fu) | 0x40u);
    bytes[8] = static_cast<uint8_t>((bytes[8] & 0x3Fu) | 0x80u);
    return core::format_uuid(bytes);
}

bool is_safe_connect_token_char(unsigned char ch) noexcept {
    if ((ch >= 'A' && ch <= 'Z') ||
        (ch >= 'a' && ch <= 'z') ||
        (ch >= '0' && ch <= '9')) {
        return true;
    }
    return ch == '.' || ch == '_' || ch == ':' || ch == '/' ||
           ch == '=' || ch == '+' || ch == '-';
}

bool is_allowed_plus_flag(std::string_view tok) noexcept {
    return tok == "+connect" || tok == "+connect_lobby" || tok == "+password";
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

rs_game_invite_t GameInviteRecord::to_c_struct() const noexcept {
    rs_game_invite_t out{};
    core::copy_bounded(out.invite_id, invite_id);
    out.friend_steam_id = friend_steam_id;
    out.app_id = app_id;
    out.kind = kind;
    out.received_at_unix = received_at_unix;
    out.lobby_id = lobby_id;
    core::copy_bounded(out.connect_string, connect_string);
    return out;
}

GameInvites::GameInvites(const core::Logger* logger, ClockFn clock) noexcept
    : logger_(logger), clock_(std::move(clock)) {}

int64_t GameInvites::now_unix() const {
    if (clock_) {
        return clock_();
    }
    return static_cast<int64_t>(std::time(nullptr));
}

void GameInvites::reset() {
    std::lock_guard<std::mutex> lock(mutex_);
    invites_.clear();
}

bool GameInvites::is_valid_lobby_steam_id(uint64_t steam_id) noexcept {
    const uint64_t universe = (steam_id >> 56) & 0xFFu;
    const uint64_t account_type = (steam_id >> 52) & 0xFu;
    const uint64_t instance = (steam_id >> 32) & 0xFFFFFu;
    const uint32_t account_id = static_cast<uint32_t>(steam_id & 0xFFFFFFFFu);
    constexpr uint64_t kChatAccountType = 8u;
    constexpr uint64_t kLobbyInstanceFlag = 0x40000u;
    return universe == 1u &&
           account_type == kChatAccountType &&
           (instance & kLobbyInstanceFlag) != 0u &&
           account_id != 0u;
}

bool GameInvites::is_valid_wire_connect_string(std::string_view connect) noexcept {
    if (connect.empty() || connect.size() > kMaxConnectBytes) {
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

bool GameInvites::extract_launch_arguments(
    const GameInviteRecord& invite,
    std::vector<std::string>& out_args) {
    out_args.clear();
    if (invite.app_id == 0) {
        return false;
    }

    if (invite.kind == RS_INVITE_KIND_LOBBY) {
        if (!is_valid_lobby_steam_id(invite.lobby_id)) {
            return false;
        }
        out_args.push_back("+connect_lobby");
        out_args.push_back(std::to_string(invite.lobby_id));
        return true;
    }

    if (invite.kind != RS_INVITE_KIND_GAME) {
        return false;
    }

    const std::string_view raw = invite.connect_string;
    if (!is_valid_wire_connect_string(raw)) {
        return false;
    }

    // Strict character allowlist: only ASCII space and safe host/port/flag chars.
    // Blocks quotes, backslashes, $, `, ;, |, &, <, >, (, ), {, }, [, ], *, ?, ~, !, tabs, newlines, NUL.
    std::vector<std::string> tokens;
    size_t i = 0;
    while (i < raw.size()) {
        while (i < raw.size() && raw[i] == ' ') {
            ++i;
        }
        if (i >= raw.size()) {
            break;
        }
        const size_t start = i;
        while (i < raw.size() && raw[i] != ' ') {
            const unsigned char ch = static_cast<unsigned char>(raw[i]);
            if (!is_safe_connect_token_char(ch)) {
                return false;
            }
            ++i;
        }
        std::string_view tok = raw.substr(start, i - start);
        if (tok.find("..") != std::string_view::npos) {
            return false;
        }
        tokens.emplace_back(tok);
        if (tokens.size() > 16) {
            return false;
        }
    }

    if (tokens.empty()) {
        return false;
    }

    // Bare endpoint (e.g. "127.0.0.1:27015"): normalize to {"+connect", "<endpoint>"}
    if (tokens[0][0] != '+' && tokens[0][0] != '-') {
        if (tokens.size() != 1) {
            return false;
        }
        out_args.push_back("+connect");
        out_args.push_back(tokens[0]);
        return true;
    }

    // Parse +flag <value> pairs strictly
    size_t idx = 0;
    while (idx < tokens.size()) {
        const std::string& flag = tokens[idx];
        if (flag[0] == '-') {
            return false;
        }
        if (!is_allowed_plus_flag(flag)) {
            return false;
        }
        if (idx + 1 >= tokens.size()) {
            return false;
        }
        const std::string& val = tokens[idx + 1];
        if (val.empty() || val[0] == '+' || val[0] == '-') {
            return false;
        }
        if (flag == "+connect_lobby") {
            if (val.size() > 20) {
                return false;
            }
            uint64_t parsed_lobby = 0;
            auto [ptr, ec] = std::from_chars(val.data(), val.data() + val.size(), parsed_lobby);
            if (ec != std::errc{} || ptr != val.data() + val.size() || parsed_lobby == 0) {
                return false;
            }
        }
        out_args.push_back(flag);
        out_args.push_back(val);
        idx += 2;
    }

    return !out_args.empty();
}

void GameInvites::prune_locked(int64_t now) {
    const int64_t oldest = now - kInviteTtlSeconds;
    for (auto it = invites_.begin(); it != invites_.end();) {
        if (it->second.received_at_unix < oldest) {
            it = invites_.erase(it);
        } else {
            ++it;
        }
    }
}

bool GameInvites::store_invite(GameInviteRecord invite, GameInviteRecord* out_stored) {
    if (invite.invite_id.empty()) {
        invite.invite_id = generate_invite_uuid();
    }
    if (invite.received_at_unix == 0) {
        invite.received_at_unix = now_unix();
    }

    std::lock_guard<std::mutex> lock(mutex_);
    prune_locked(now_unix());

    for (const auto& [id, existing] : invites_) {
        if (existing.friend_steam_id == invite.friend_steam_id &&
            existing.app_id == invite.app_id &&
            existing.lobby_id == invite.lobby_id &&
            existing.connect_string == invite.connect_string) {
            return false;
        }
    }

    if (invites_.size() >= kMaxInvites) {
        auto oldest_it = invites_.begin();
        for (auto it = invites_.begin(); it != invites_.end(); ++it) {
            if (it->second.received_at_unix < oldest_it->second.received_at_unix) {
                oldest_it = it;
            }
        }
        if (oldest_it != invites_.end()) {
            invites_.erase(oldest_it);
        }
    }

    const std::string id = invite.invite_id;
    auto [inserted_it, ok] = invites_.emplace(id, std::move(invite));
    if (ok && out_stored) {
        *out_stored = inserted_it->second;
    }
    return ok;
}

bool GameInvites::on_packet(
    uint64_t self_steam_id,
    const protocol::DecodedPacket& pkt,
    const FriendCheckFn& is_friend,
    GameInviteRecord& out_invite) {
    if (!pkt.is_proto || self_steam_id == 0) {
        return false;
    }

    if (pkt.emsg == protocol::EMsg::ClientInviteToGame) {
        CMsgClientInviteToGame msg;
        if (!msg.ParseFromArray(pkt.body.data(), static_cast<int>(pkt.body.size()))) {
            return false;
        }
        const uint64_t from = msg.steam_id_src();
        if (from == self_steam_id || !core::is_valid_individual_steam_id(from)) {
            return false;
        }
        if (msg.has_steam_id_dest() && msg.steam_id_dest() != self_steam_id) {
            return false;
        }
        if (!is_friend || !is_friend(from)) {
            return false;
        }
        if (!is_valid_wire_connect_string(msg.connect_string())) {
            return false;
        }

        const uint32_t routed_app = pkt.proto_header.has_routing_appid()
            ? pkt.proto_header.routing_appid()
            : 0u;

        GameInviteRecord rec;
        rec.invite_id = generate_invite_uuid();
        rec.friend_steam_id = from;
        rec.app_id = routed_app;
        rec.kind = RS_INVITE_KIND_GAME;
        rec.received_at_unix = now_unix();
        rec.lobby_id = 0;
        rec.connect_string = msg.connect_string();
        return store_invite(std::move(rec), &out_invite);
    }

    if (pkt.emsg == protocol::EMsg::ClientMMSInviteToLobby) {
        CMsgClientMMSInviteToLobby msg;
        if (!msg.ParseFromArray(pkt.body.data(), static_cast<int>(pkt.body.size()))) {
            return false;
        }
        if (msg.app_id() == 0 || !is_valid_lobby_steam_id(msg.steam_id_lobby())) {
            return false;
        }
        if (msg.has_steam_id_user_invited() && msg.steam_id_user_invited() != self_steam_id) {
            return false;
        }

        GameInviteRecord rec;
        rec.invite_id = generate_invite_uuid();
        rec.friend_steam_id = 0; // Packet does not assert inviter identity
        rec.app_id = msg.app_id();
        rec.kind = RS_INVITE_KIND_LOBBY;
        rec.received_at_unix = now_unix();
        rec.lobby_id = msg.steam_id_lobby();
        return store_invite(std::move(rec), &out_invite);
    }

    return false;
}

std::vector<GameInviteRecord> GameInvites::snapshot() {
    std::lock_guard<std::mutex> lock(mutex_);
    prune_locked(now_unix());
    std::vector<GameInviteRecord> out;
    out.reserve(invites_.size());
    for (const auto& [id, inv] : invites_) {
        out.push_back(inv);
    }
    std::sort(out.begin(), out.end(), [](const GameInviteRecord& a, const GameInviteRecord& b) {
        if (a.received_at_unix != b.received_at_unix) {
            return a.received_at_unix > b.received_at_unix;
        }
        return a.invite_id < b.invite_id;
    });
    return out;
}

std::optional<GameInviteRecord> GameInvites::find_invite(std::string_view invite_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    prune_locked(now_unix());
    auto it = invites_.find(std::string(invite_id));
    if (it == invites_.end()) {
        return std::nullopt;
    }
    return it->second;
}

PrepareJoinResult GameInvites::prepare_join(std::string_view invite_id) {
    PrepareJoinResult res;
    if (invite_id.empty() || invite_id.size() > 64) {
        res.error = RS_ERR_INVALID_ARG;
        res.result_info = core::make_result_info(RS_ERR_INVALID_ARG, 0, RS_FAIL_REASON_NONE, 0, "invalid_request");
        return res;
    }

    std::optional<GameInviteRecord> inv = find_invite(invite_id);
    if (!inv.has_value()) {
        res.error = RS_ERR_INVITE_EXPIRED;
        res.result_info = core::make_result_info(
            RS_ERR_INVITE_EXPIRED, 0, RS_FAIL_REASON_NONE, 0, "invite_expired");
        return res;
    }

    if (inv->app_id == 0) {
        res.error = RS_ERR_GAME_JOIN_NOT_PUBLISHED;
        res.result_info = core::make_result_info(
            RS_ERR_GAME_JOIN_NOT_PUBLISHED, 0, RS_FAIL_REASON_NONE, 0, "invite_game_unknown");
        return res;
    }

    std::vector<std::string> args;
    if (!extract_launch_arguments(*inv, args)) {
        res.error = RS_ERR_INVALID_ARG;
        res.result_info = core::make_result_info(
            RS_ERR_INVALID_ARG, 0, RS_FAIL_REASON_NONE, 0, "invalid_connect_string");
        return res;
    }

    res.error = RS_OK;
    res.result_info = core::make_ok_result_info();
    res.invite = std::move(*inv);
    res.launch_arguments = std::move(args);
    res.requires_explicit_launch = true;
    res.delivered_to_running_game = false;
    return res;
}

InviteActionResult GameInvites::dismiss_invite(std::string_view invite_id) {
    InviteActionResult res;
    if (invite_id.empty() || invite_id.size() > 64) {
        res.error = RS_ERR_INVALID_ARG;
        res.result_info = core::make_result_info(RS_ERR_INVALID_ARG, 0, RS_FAIL_REASON_NONE, 0, "invalid_request");
        return res;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    prune_locked(now_unix());
    auto it = invites_.find(std::string(invite_id));
    if (it == invites_.end()) {
        res.error = RS_ERR_INVITE_EXPIRED;
        res.result_info = core::make_result_info(
            RS_ERR_INVITE_EXPIRED, 0, RS_FAIL_REASON_NONE, 0, "invite_expired");
        return res;
    }
    invites_.erase(it);
    res.error = RS_OK;
    res.result_info = core::make_ok_result_info();
    return res;
}

InviteActionResult GameInvites::send_game_invite(
    networking::SteamCMClient& cm_client,
    uint64_t self_steam_id,
    uint64_t peer_steam_id,
    uint32_t app_id,
    std::string_view connect_string,
    bool is_friend,
    bool is_playing_this_app) const {
    InviteActionResult res;
    if (!core::is_valid_individual_steam_id(peer_steam_id) ||
        peer_steam_id == self_steam_id ||
        app_id == 0) {
        res.error = RS_ERR_INVALID_ARG;
        res.result_info = core::make_result_info(RS_ERR_INVALID_ARG, 0, RS_FAIL_REASON_NONE, 0, "invalid_request");
        return res;
    }
    if (!is_friend) {
        res.error = RS_ERR_NOT_A_FRIEND;
        res.result_info = core::make_result_info(RS_ERR_NOT_A_FRIEND, 0, RS_FAIL_REASON_NONE, 0, "not_a_friend");
        return res;
    }
    if (!is_playing_this_app || !is_valid_wire_connect_string(connect_string)) {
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

    CMsgClientInviteToGame msg;
    msg.set_steam_id_dest(peer_steam_id);
    msg.set_steam_id_src(self_steam_id);
    msg.set_connect_string(std::string(connect_string));
    std::vector<uint8_t> bytes;
    if (!serialize_proto(msg, bytes)) {
        res.error = RS_ERR_INTERNAL;
        res.result_info = core::make_result_info(RS_ERR_INTERNAL, 0, RS_FAIL_REASON_NONE, 0, "serialize_failed");
        return res;
    }

    ::CMsgProtoBufHeader hdr;
    hdr.set_routing_appid(app_id);
    if (!cm_client.send_proto(protocol::EMsg::ClientInviteToGame, std::move(hdr), bytes)) {
        res.error = RS_ERR_NETWORK;
        res.result_info = core::make_result_info(RS_ERR_NETWORK, 0, RS_FAIL_REASON_NONE, 0, "network_error");
        return res;
    }

    res.error = RS_OK;
    res.result_info = core::make_ok_result_info();
    res.request_sent = true;
    res.server_acknowledged = false;
    res.recipient_accepted = false;
    return res;
}

} // namespace readysteam::social
