// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "Core/Logging.hpp"
#include "Networking/SteamCMClient.hpp"
#include "Protocol/PacketFraming.hpp"

#include <ReadySteam/ReadySteamTypes.h>

#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace readysteam::social {

struct FriendRecord {
    uint64_t steam_id{0};
    rs_persona_state_t persona_state{RS_PERSONA_OFFLINE};
    rs_friend_relationship_t relationship{RS_FRIEND_REL_NONE};
    uint32_t game_app_id{0};
    std::string display_name;
    std::string game_name;
    std::string avatar_hash;
};

struct SelfPersonaState {
    uint64_t steam_id{0};
    rs_persona_state_t persona_state{RS_PERSONA_OFFLINE};
    std::string account_name;
    std::string display_name;
};

class FriendsBasic final {
public:
    explicit FriendsBasic(const core::Logger* logger = nullptr) noexcept : logger_(logger) {}

    void reset();
    void set_self(uint64_t steam_id, std::string account_name);
    void set_self_persona_state(rs_persona_state_t state);
    void set_self_display_name(std::string display_name);
    SelfPersonaState self_persona() const;

    // Returns true if friends roster changed; fills `out_changed_friends` and `out_incremental`.
    bool on_friends_list(
        const protocol::DecodedPacket& pkt,
        networking::SteamCMClient& cm_client,
        bool& out_incremental,
        std::vector<FriendRecord>& out_friends);

    // Returns {self_updated, friends_updated}.
    std::pair<bool, bool> on_persona_state(
        const protocol::DecodedPacket& pkt,
        std::vector<FriendRecord>& out_updated_friends);

    std::vector<FriendRecord> snapshot_friends() const;
    std::vector<FriendRecord> fetch_page(uint32_t offset, uint32_t limit, uint32_t& out_total, uint32_t& out_next_offset, bool& out_has_more) const;

private:
    const core::Logger* logger_{nullptr};
    mutable std::mutex mutex_;
    SelfPersonaState self_;
    std::unordered_map<uint64_t, FriendRecord> friends_;
};

} // namespace readysteam::social
