// SPDX-License-Identifier: GPL-3.0-only
#include "IPC/IpcStoreOperations.hpp"

#include "Core/ErrorMapping.hpp"
#include "Core/StringUtils.hpp"
#include "IPC/IpcSessionBridge.hpp"
#include "IPC/IpcSessionCodec.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <type_traits>

#include <cmath>
#include <cstring>
#include <tuple>
#include <utility>
#include <vector>

namespace readysteam::transport::ipc {
namespace {
constexpr size_t kMaxName = 1024;
constexpr size_t kMaxPath = 4096;
constexpr uint32_t kMaxMessagePage = 100;
constexpr uint32_t kMaxAchievementPage = 200;
constexpr uint32_t kMaxCloudPage = 100;

bool valid_text(std::string_view text, size_t limit) {
    return text.size() <= limit && text.find('\0') == text.npos;
}

bool read_value(BinaryReader& in, uint32_t& value) { return in.read_u32(value); }
bool read_value(BinaryReader& in, uint64_t& value) { return in.read_u64(value); }
bool read_value(BinaryReader& in, int64_t& value) { return in.read_i64(value); }
bool read_value(BinaryReader& in, double& value) { return in.read_f64(value); }
bool read_value(BinaryReader& in, bool& value) {
    uint8_t byte = 0;
    if (!in.read_u8(byte) || byte > 1) return false;
    value = byte != 0;
    return true;
}

bool read_text(BinaryReader& in, std::string& value, size_t limit) {
    return in.read_str(value) && valid_text(value, limit);
}

void write_value(BinaryWriter& out, uint32_t value) { out.write_u32(value); }
void write_value(BinaryWriter& out, uint64_t value) { out.write_u64(value); }
void write_value(BinaryWriter& out, int64_t value) { out.write_i64(value); }
void write_value(BinaryWriter& out, double value) { out.write_f64(value); }
void write_value(BinaryWriter& out, bool value) { out.write_bool(value); }

template <size_t N>
void write_value(BinaryWriter& out, const char (&value)[N]) {
    out.write_str(std::string_view(value, static_cast<size_t>(std::find(value, value + N, '\0') - value)));
}

template <size_t N>
bool read_value(BinaryReader& in, char (&value)[N]) {
    std::string text;
    if (!read_text(in, text, N - 1)) return false;
    core::copy_bounded(value, text);
    return true;
}

template <typename... T>
bool read(BinaryReader& in, T&... fields) { return (read_value(in, fields) && ...); }

template <typename... T>
void write(BinaryWriter& out, const T&... fields) { (write_value(out, fields), ...); }

// A single field list defines the wire order for each small fixed-layout result.
template <typename T>
auto fields(T& value) {
    using Value = std::remove_cv_t<T>;
    if constexpr (std::is_same_v<Value, rs_social_mutation_result_t>) {
        return std::tie(value.action, value.steam_eresult, value.target_steam_id, value.server_acknowledged,
                        value.request_sent, value.pending, value.status);
    } else if constexpr (std::is_same_v<Value, rs_privacy_settings_t>) {
        return std::tie(value.profile_privacy, value.game_details_privacy, value.playtime_privacy,
                        value.profile_privacy_known, value.game_details_privacy_known, value.playtime_privacy_known);
    } else if constexpr (std::is_same_v<Value, rs_presence_details_t>) {
        return std::tie(value.private_data_available, value.game_is_private, value.game_name_present,
                        value.rich_presence_present, value.persona_state, value.persona_state_flags, value.game_id);
    } else if constexpr (std::is_same_v<Value, rs_game_join_state_t>) {
        return std::tie(value.app_id, value.join_available, value.response_pending);
    } else if constexpr (std::is_same_v<Value, rs_game_invite_t>) {
        return std::tie(value.invite_id, value.friend_steam_id, value.app_id, value.kind,
                        value.received_at_unix, value.lobby_id, value.connect_string);
    } else if constexpr (std::is_same_v<Value, rs_cloud_transfer_result_t>) {
        return std::tie(value.app_id, value.bytes_transferred, value.identical_noop, value.new_sha1_hex, value.status);
    }
}

template <typename T>
void write_fields(BinaryWriter& out, const T& value) {
    std::apply([&](const auto&... f) { write(out, f...); }, fields(value));
}

template <typename T>
bool read_fields(BinaryReader& in, T& value) {
    return std::apply([&](auto&... f) { return read(in, f...); }, fields(value));
}

template <typename T>
void encode(BinaryWriter& out, const T& value) { write_fields(out, value); }

template <typename T>
struct Decoded {
    T value{};
    bool decode(BinaryReader& in) { return read_fields(in, value); }
};

void encode(BinaryWriter& out, const rs_presence_details_t& value) {
    write_fields(out, value);
    out.write_u32(std::bit_cast<uint32_t>(value.game_os_type));
}

template <>
struct Decoded<rs_presence_details_t> {
    rs_presence_details_t value{};
    bool decode(BinaryReader& in) {
        uint32_t os_type = 0;
        if (!read_fields(in, value) || !in.read_u32(os_type)) return false;
        value.game_os_type = std::bit_cast<int32_t>(os_type);
        return true;
    }
};

void encode(BinaryWriter& out, const rs_prepare_join_result_t& value) {
    write_fields(out, value.invite);
    write(out, value.requires_explicit_launch, value.delivered_to_running_game);
}

template <>
struct Decoded<rs_prepare_join_result_t> {
    rs_prepare_join_result_t value{};
    bool decode(BinaryReader& in) {
        return read_fields(in, value.invite) && read(in, value.requires_explicit_launch, value.delivered_to_running_game);
    }
};

void encode_chat(BinaryWriter& out, const rs_chat_message_t& item) {
    write(out, item.friend_steam_id, item.sender_steam_id, item.timestamp_unix, item.ordinal,
          item.state, item.outgoing, item.message_id);
    out.write_cstr(item.text);
}

bool decode_chat(BinaryReader& in, rs_chat_message_t& item, std::string& text) {
    if (!read(in, item.friend_steam_id, item.sender_steam_id, item.timestamp_unix, item.ordinal,
              item.state, item.outgoing, item.message_id) || !read_text(in, text, 4096)) return false;
    item.text = text.c_str();
    return true;
}

void encode(BinaryWriter& out, const rs_chat_history_t& value) {
    write(out, value.peer_steam_id, value.has_more, value.count);
    for (uint32_t i = 0; i < value.count; ++i) encode_chat(out, value.messages[i]);
}

template <>
struct Decoded<rs_chat_history_t> {
    rs_chat_history_t value{};
    std::vector<rs_chat_message_t> items;
    std::vector<std::string> storage;
    bool decode(BinaryReader& in) {
        if (!read(in, value.peer_steam_id, value.has_more, value.count) || value.count > kMaxMessagePage) return false;
        items.resize(value.count);
        storage.resize(value.count);
        for (size_t i = 0; i < items.size(); ++i) {
            if (!decode_chat(in, items[i], storage[i])) return false;
        }
        value.messages = items.empty() ? nullptr : items.data();
        return true;
    }
};

void encode(BinaryWriter& out, const rs_chat_send_result_t& value) {
    write(out, value.server_acknowledged, value.recipient_read, value.client_message_id);
    encode_chat(out, value.message);
}

template <>
struct Decoded<rs_chat_send_result_t> {
    rs_chat_send_result_t value{};
    std::string text;
    bool decode(BinaryReader& in) {
        return read(in, value.server_acknowledged, value.recipient_read, value.client_message_id) &&
               decode_chat(in, value.message, text);
    }
};

void encode(BinaryWriter& out, const rs_achievements_page_t& value) {
    write(out, value.app_id, value.schema_hash, value.schema_version, value.total, value.unlocked, value.offset,
          value.count, value.has_more, value.schema_matches_state, value.personal_state_complete, value.read_only, value.language);
    for (uint32_t i = 0; i < value.count; ++i) {
        const auto& item = value.achievements[i];
        write(out, item.key, item.unlocked_at_unix, item.progress, item.hidden, item.state_known, item.unlocked,
              item.has_unlocked_at, item.has_progress);
        for (const char* field : {item.internal_name, item.name, item.description, item.icon_url, item.locked_icon_url})
            out.write_cstr(field);
    }
}

template <>
struct Decoded<rs_achievements_page_t> {
    rs_achievements_page_t value{};
    std::vector<rs_achievement_item_t> items;
    std::vector<std::array<std::string, 5>> storage;
    bool decode(BinaryReader& in) {
        if (!read(in, value.app_id, value.schema_hash, value.schema_version, value.total, value.unlocked,
                  value.offset, value.count, value.has_more, value.schema_matches_state,
                  value.personal_state_complete, value.read_only, value.language) || value.count > kMaxAchievementPage ||
            value.offset > value.total || value.count > value.total - value.offset || value.unlocked > value.total) return false;
        items.resize(value.count);
        storage.resize(value.count);
        for (size_t i = 0; i < items.size(); ++i) {
            auto& item = items[i];
            auto& text = storage[i];
            if (!read(in, item.key, item.unlocked_at_unix, item.progress, item.hidden, item.state_known,
                      item.unlocked, item.has_unlocked_at, item.has_progress) ||
                !read_text(in, text[0], kMaxName) || !read_text(in, text[1], kMaxName) ||
                !read_text(in, text[2], kMaxPath) || !read_text(in, text[3], 2048) || !read_text(in, text[4], 2048) ||
                (item.has_progress && (!std::isfinite(item.progress) || item.progress < 0 || item.progress > 1))) return false;
            item.internal_name = text[0].c_str();
            item.name = text[1].c_str();
            item.description = text[2].c_str();
            item.icon_url = text[3].empty() ? nullptr : text[3].c_str();
            item.locked_icon_url = text[4].empty() ? nullptr : text[4].c_str();
        }
        value.achievements = items.empty() ? nullptr : items.data();
        return true;
    }
};

void encode(BinaryWriter& out, const rs_cloud_list_result_t& value) {
    write(out, value.app_id, value.offset, value.next_offset, value.has_more, value.count);
    for (uint32_t i = 0; i < value.count; ++i) {
        const auto& item = value.files[i];
        write(out, item.size_bytes, item.modified_unix, item.sha1_hex);
        out.write_cstr(item.name);
    }
}

template <>
struct Decoded<rs_cloud_list_result_t> {
    rs_cloud_list_result_t value{};
    std::vector<rs_cloud_file_info_t> items;
    std::vector<std::string> storage;
    bool decode(BinaryReader& in) {
        if (!read(in, value.app_id, value.offset, value.next_offset, value.has_more, value.count) ||
            value.count > kMaxCloudPage || (value.has_more && value.next_offset <= value.offset)) return false;
        items.resize(value.count);
        storage.resize(value.count);
        for (size_t i = 0; i < items.size(); ++i) {
            auto& item = items[i];
            if (!read(in, item.size_bytes, item.modified_unix, item.sha1_hex) || !read_text(in, storage[i], kMaxName)) return false;
            item.name = storage[i].c_str();
        }
        value.files = items.empty() ? nullptr : items.data();
        return true;
    }
};

using Context = std::shared_ptr<IpcRequestContext>;
using Profile = std::shared_ptr<session::ProfileSession>;

void reply_error(const Context& request, const rs_result_info_t* result) {
    if (result) {
        request->reply_error(result->error, result->steam_eresult, result->reason_enum, result->retry_after_sec, result->detail_code);
    } else {
        request->reply_error(RS_ERR_INTERNAL, 0, RS_FAIL_REASON_NONE, 0, "missing_result");
    }
}

void attach_cancel(const Profile& profile, const Context& request, rs_request_id_t id) {
    std::weak_ptr<session::ProfileSession> weak = profile;
    request->set_cancel_handler([weak, id] {
        if (const auto session = weak.lock()) (void)session->cancel_request(id);
    });
}

template <typename Result, typename Submit>
void submit_result(const Profile& profile, const Context& request, Submit submit) {
    auto* context = new Context(request);
    rs_request_id_t id = RS_REQUEST_ID_INVALID;
    const auto error = submit(&id, [](rs_request_id_t, const rs_result_info_t* result, const Result* payload, void* raw) {
        std::unique_ptr<Context> context(static_cast<Context*>(raw));
        const auto& request = *context;
        if (!result || result->error != RS_OK) return reply_error(request, result);
        if (!payload) return reply_error(request, nullptr);
        BinaryWriter out;
        encode(out, *payload);
        if (out.data().size() > kIpcMaxPayloadBytes) {
            request->reply_error(RS_ERR_PROTOCOL, 0, RS_FAIL_REASON_NONE, 0, "store_ipc_payload_too_large");
            return;
        }
        request->reply(out.data());
    }, context);
    if (error == RS_OK) {
        attach_cancel(profile, request, id);
    } else {
        delete context;
        const auto detail = error == RS_ERR_ACCOUNT_MISMATCH ? "cloud_account_changed" : "store_ipc_rejected";
        request->reply_error(error, 0, RS_FAIL_REASON_NONE, 0, detail);
    }
}

template <typename Submit>
void submit_status(const Profile& profile, const Context& request, Submit submit) {
    auto* context = new Context(request);
    rs_request_id_t id = RS_REQUEST_ID_INVALID;
    const auto error = submit(&id, [](rs_request_id_t, const rs_result_info_t* result, void* raw) {
        std::unique_ptr<Context> context(static_cast<Context*>(raw));
        if (result && result->error == RS_OK) (*context)->reply();
        else reply_error(*context, result);
    }, context);
    if (error == RS_OK) {
        attach_cancel(profile, request, id);
    } else {
        delete context;
        request->reply_error(error, 0, RS_FAIL_REASON_NONE, 0, "store_ipc_rejected");
    }
}

rs_result_info_t malformed_result() {
    return core::make_result_info(RS_ERR_PROTOCOL, 0, RS_FAIL_REASON_NONE, 0, "bad_store_ipc_payload");
}

template <typename Result, typename Callback>
auto result_callback(Callback callback, void* ctx) {
    return [callback, ctx](rs_request_id_t id, const rs_result_info_t& status, std::span<const uint8_t> bytes) {
        if (status.error != RS_OK) return callback(id, &status, nullptr, ctx);
        Decoded<Result> result;
        result.value.header = RS_STRUCT_HEADER_INIT(Result);
        BinaryReader in(bytes);
        if (!result.decode(in) || !in.at_end()) {
            const auto invalid = malformed_result();
            return callback(id, &invalid, nullptr, ctx);
        }
        callback(id, &status, &result.value, ctx);
    };
}

auto status_callback(rs_status_callback_t callback, void* ctx) {
    return [callback, ctx](rs_request_id_t id, const rs_result_info_t& status, std::span<const uint8_t> bytes) {
        const auto result = status.error == RS_OK && !bytes.empty() ? malformed_result() : status;
        callback(id, &result, ctx);
    };
}
} // namespace

bool dispatch_store_operation(const Profile& profile, const Context& request, std::span<const uint8_t> body) {
    BinaryReader in(body);
    uint32_t first = 0, second = 0, third = 0;
    uint64_t peer = 0;
    std::string text, extra;
    const auto type = static_cast<IpcMsgType>(request->msg_type());
    switch (type) {
        case IpcMsgType::SocialSetPersonaName:
            if (!read_text(in, text, 256) || !in.at_end()) break;
            submit_result<rs_social_mutation_result_t>(profile, request, [&](auto id, auto cb, auto ctx) {
                return profile->set_persona_name(std::move(text), id, cb, ctx);
            });
            return true;
        case IpcMsgType::SocialFriendAction:
            if (!read(in, first, peer) || !in.at_end()) break;
            submit_result<rs_social_mutation_result_t>(profile, request, [&](auto id, auto cb, auto ctx) {
                return profile->friend_action(first, peer, id, cb, ctx);
            });
            return true;
        case IpcMsgType::SocialGetPrivacy:
            if (!in.at_end()) break;
            submit_result<rs_privacy_settings_t>(profile, request, [&](auto id, auto cb, auto ctx) {
                return profile->get_privacy(id, cb, ctx);
            });
            return true;
        case IpcMsgType::SocialGetPresence:
            if (!in.at_end()) break;
            submit_result<rs_presence_details_t>(profile, request, [&](auto id, auto cb, auto ctx) {
                return profile->get_presence(id, cb, ctx);
            });
            return true;
        case IpcMsgType::SocialChatHistory:
            if (!read(in, peer) || !in.at_end()) break;
            submit_result<rs_chat_history_t>(profile, request, [&](auto id, auto cb, auto ctx) {
                return profile->chat_history(peer, id, cb, ctx);
            });
            return true;
        case IpcMsgType::SocialChatSend:
            if (!read(in, peer) || !read_text(in, text, 64) || !read_text(in, extra, 4096) || !in.at_end()) break;
            submit_result<rs_chat_send_result_t>(profile, request, [&](auto id, auto cb, auto ctx) {
                return profile->chat_send(peer, std::move(text), std::move(extra), id, cb, ctx);
            });
            return true;
        case IpcMsgType::SocialRichPresence:
            if (!read(in, peer) || !in.at_end()) break;
            submit_status(profile, request, [&](auto id, auto cb, auto ctx) {
                return profile->request_rich_presence(peer, id, cb, ctx);
            });
            return true;
        case IpcMsgType::SocialJoinState:
            if (!read(in, first) || !in.at_end()) break;
            submit_result<rs_game_join_state_t>(profile, request, [&](auto id, auto cb, auto ctx) {
                return profile->get_game_join_state(first, id, cb, ctx);
            });
            return true;
        case IpcMsgType::SocialInvite:
            if (!read(in, peer, first) || !in.at_end()) break;
            submit_status(profile, request, [&](auto id, auto cb, auto ctx) {
                return profile->invite_to_game(peer, first, id, cb, ctx);
            });
            return true;
        case IpcMsgType::SocialPrepareJoin:
            if (!read_text(in, text, 64) || !in.at_end()) break;
            submit_result<rs_prepare_join_result_t>(profile, request, [&](auto id, auto cb, auto ctx) {
                return profile->prepare_join(std::move(text), id, cb, ctx);
            });
            return true;
        case IpcMsgType::SocialDismissInvite:
            if (!read_text(in, text, 64) || !in.at_end()) break;
            submit_status(profile, request, [&](auto id, auto cb, auto ctx) {
                return profile->dismiss_invite(std::move(text), id, cb, ctx);
            });
            return true;
        case IpcMsgType::AchievementsFetch: {
            bool refresh = false;
            if (!read(in, first, second, third, refresh) || !read_text(in, text, 32) || !in.at_end()) break;
            submit_result<rs_achievements_page_t>(profile, request, [&](auto id, auto cb, auto ctx) {
                return profile->fetch_achievements(first, second, third, refresh, std::move(text), id, cb, ctx);
            });
            return true;
        }
        case IpcMsgType::CloudList:
            if (!read(in, first, second, peer) || !in.at_end()) break;
            submit_result<rs_cloud_list_result_t>(profile, request, [&](auto id, auto cb, auto ctx) {
                return profile->cloud_list(first, second, id, cb, ctx, peer);
            });
            return true;
        case IpcMsgType::CloudDownload: {
            std::string destination;
            if (!read(in, first, second, peer) || !read_text(in, text, kMaxName) || !read_text(in, extra, 64) ||
                !read_text(in, destination, kMaxPath) || !in.at_end()) break;
            submit_result<rs_cloud_transfer_result_t>(profile, request, [&](auto id, auto cb, auto ctx) {
                return profile->cloud_download(first, second, std::move(text), std::move(extra), std::move(destination),
                                               id, cb, ctx, peer);
            });
            return true;
        }
        case IpcMsgType::CloudUpload: {
            std::string source, backup;
            if (!read(in, first, second, peer) || !read_text(in, text, kMaxName) || !read_text(in, extra, 64) ||
                !read_text(in, source, kMaxPath) || !read_text(in, backup, kMaxPath) || !in.at_end()) break;
            submit_result<rs_cloud_transfer_result_t>(profile, request, [&](auto id, auto cb, auto ctx) {
                return profile->cloud_upload(first, second, std::move(text), std::move(extra), std::move(source),
                                             std::move(backup), id, cb, ctx, peer);
            });
            return true;
        }
        default:
            return false;
    }
    request->reply_error(RS_ERR_INVALID_ARG, 0, RS_FAIL_REASON_NONE, 0, "invalid_store_ipc_args");
    return true;
}

rs_error_t IpcSessionClient::set_persona_name(std::string name, rs_request_id_t* out, rs_social_mutation_callback_t cb, void* ctx) {
    if (!cb || !valid_text(name, 256)) return RS_ERR_INVALID_ARG;
    BinaryWriter body;
    body.write_str(name);
    return submit_extension(IpcMsgType::SocialSetPersonaName, body.data(), out, result_callback<rs_social_mutation_result_t>(cb, ctx));
}

rs_error_t IpcSessionClient::friend_action(rs_friend_action_t action, rs_steam_id_t peer, rs_request_id_t* out,
                                          rs_social_mutation_callback_t cb, void* ctx) {
    if (!cb) return RS_ERR_INVALID_ARG;
    BinaryWriter body;
    write(body, action, peer);
    return submit_extension(IpcMsgType::SocialFriendAction, body.data(), out, result_callback<rs_social_mutation_result_t>(cb, ctx));
}

rs_error_t IpcSessionClient::get_privacy(rs_request_id_t* out, rs_privacy_callback_t cb, void* ctx) {
    if (!cb) return RS_ERR_INVALID_ARG;
    return submit_extension(IpcMsgType::SocialGetPrivacy, {}, out, result_callback<rs_privacy_settings_t>(cb, ctx));
}

rs_error_t IpcSessionClient::get_presence(rs_request_id_t* out, rs_presence_details_callback_t cb, void* ctx) {
    if (!cb) return RS_ERR_INVALID_ARG;
    return submit_extension(IpcMsgType::SocialGetPresence, {}, out, result_callback<rs_presence_details_t>(cb, ctx));
}

rs_error_t IpcSessionClient::chat_history(rs_steam_id_t peer, rs_request_id_t* out, rs_chat_history_callback_t cb, void* ctx) {
    if (!cb) return RS_ERR_INVALID_ARG;
    BinaryWriter body;
    write(body, peer);
    return submit_extension(IpcMsgType::SocialChatHistory, body.data(), out, result_callback<rs_chat_history_t>(cb, ctx));
}

rs_error_t IpcSessionClient::chat_send(rs_steam_id_t peer, std::string uuid, std::string text, rs_request_id_t* out,
                                      rs_chat_send_callback_t cb, void* ctx) {
    if (!cb || !valid_text(uuid, 64) || !valid_text(text, 4096)) return RS_ERR_INVALID_ARG;
    BinaryWriter body;
    write(body, peer);
    body.write_str(uuid);
    body.write_str(text);
    return submit_extension(IpcMsgType::SocialChatSend, body.data(), out, result_callback<rs_chat_send_result_t>(cb, ctx));
}

rs_error_t IpcSessionClient::request_rich_presence(rs_steam_id_t peer, rs_request_id_t* out, rs_status_callback_t cb, void* ctx) {
    if (!cb) return RS_ERR_INVALID_ARG;
    BinaryWriter body;
    write(body, peer);
    return submit_extension(IpcMsgType::SocialRichPresence, body.data(), out, status_callback(cb, ctx));
}

rs_error_t IpcSessionClient::get_game_join_state(rs_app_id_t app, rs_request_id_t* out, rs_join_state_callback_t cb, void* ctx) {
    if (!cb) return RS_ERR_INVALID_ARG;
    BinaryWriter body;
    write(body, app);
    return submit_extension(IpcMsgType::SocialJoinState, body.data(), out, result_callback<rs_game_join_state_t>(cb, ctx));
}

rs_error_t IpcSessionClient::invite_to_game(rs_steam_id_t peer, rs_app_id_t app, rs_request_id_t* out, rs_status_callback_t cb, void* ctx) {
    if (!cb) return RS_ERR_INVALID_ARG;
    BinaryWriter body;
    write(body, peer, app);
    return submit_extension(IpcMsgType::SocialInvite, body.data(), out, status_callback(cb, ctx));
}

rs_error_t IpcSessionClient::prepare_join(std::string invite, rs_request_id_t* out, rs_prepare_join_callback_t cb, void* ctx) {
    if (!cb || !valid_text(invite, 64)) return RS_ERR_INVALID_ARG;
    BinaryWriter body;
    body.write_str(invite);
    return submit_extension(IpcMsgType::SocialPrepareJoin, body.data(), out, result_callback<rs_prepare_join_result_t>(cb, ctx));
}

rs_error_t IpcSessionClient::dismiss_invite(std::string invite, rs_request_id_t* out, rs_status_callback_t cb, void* ctx) {
    if (!cb || !valid_text(invite, 64)) return RS_ERR_INVALID_ARG;
    BinaryWriter body;
    body.write_str(invite);
    return submit_extension(IpcMsgType::SocialDismissInvite, body.data(), out, status_callback(cb, ctx));
}

rs_error_t IpcSessionClient::fetch_achievements(rs_app_id_t app, uint32_t offset, uint32_t limit, bool refresh,
                                               std::string language, rs_request_id_t* out, rs_achievements_callback_t cb, void* ctx) {
    if (!cb || !valid_text(language, 32)) return RS_ERR_INVALID_ARG;
    BinaryWriter body;
    write(body, app, offset, limit, refresh);
    body.write_str(language);
    return submit_extension(IpcMsgType::AchievementsFetch, body.data(), out, result_callback<rs_achievements_page_t>(cb, ctx));
}

rs_error_t IpcSessionClient::cloud_list(rs_app_id_t app, uint32_t offset, rs_request_id_t* out, rs_cloud_list_callback_t cb,
                                       void* ctx, rs_steam_id_t account) {
    if (!cb) return RS_ERR_INVALID_ARG;
    BinaryWriter body;
    write(body, app, offset, account);
    return submit_extension(IpcMsgType::CloudList, body.data(), out, result_callback<rs_cloud_list_result_t>(cb, ctx));
}

rs_error_t IpcSessionClient::cloud_download(rs_app_id_t app, uint32_t offset, std::string name, std::string sha,
                                           std::string destination, rs_request_id_t* out, rs_cloud_transfer_callback_t cb,
                                           void* ctx, rs_steam_id_t account) {
    if (!cb || !valid_text(name, kMaxName) || !valid_text(sha, 64) || !valid_text(destination, kMaxPath)) return RS_ERR_INVALID_ARG;
    BinaryWriter body;
    write(body, app, offset, account);
    body.write_str(name);
    body.write_str(sha);
    body.write_str(destination);
    return submit_extension(IpcMsgType::CloudDownload, body.data(), out, result_callback<rs_cloud_transfer_result_t>(cb, ctx));
}

rs_error_t IpcSessionClient::cloud_upload(rs_app_id_t app, uint32_t offset, std::string name, std::string sha,
                                         std::string source, std::string backup, rs_request_id_t* out,
                                         rs_cloud_transfer_callback_t cb, void* ctx, rs_steam_id_t account) {
    if (!cb || !valid_text(name, kMaxName) || !valid_text(sha, 64) || !valid_text(source, kMaxPath) || !valid_text(backup, kMaxPath))
        return RS_ERR_INVALID_ARG;
    BinaryWriter body;
    write(body, app, offset, account);
    body.write_str(name);
    body.write_str(sha);
    body.write_str(source);
    body.write_str(backup);
    return submit_extension(IpcMsgType::CloudUpload, body.data(), out, result_callback<rs_cloud_transfer_result_t>(cb, ctx));
}
} // namespace readysteam::transport::ipc
