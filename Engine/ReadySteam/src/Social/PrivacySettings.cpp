// SPDX-License-Identifier: GPL-3.0-only
#include "Social/PrivacySettings.hpp"

#include "Core/ErrorMapping.hpp"
#include "Core/StringUtils.hpp"

#include <algorithm>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <vector>

namespace readysteam::social {

namespace {

struct RpcWaitState {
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

rs_result_info_t map_job_failure(
    const protocol::JobResult& jr,
    std::string_view detail_code) noexcept {
    switch (jr.status) {
        case protocol::JobStatus::TimedOut:
            return core::make_result_info(RS_ERR_TIMEOUT, 0, RS_FAIL_REASON_UM_TIMEOUT, 0, detail_code);
        case protocol::JobStatus::RemoteFailed:
            return core::make_result_info(RS_ERR_PROTOCOL, 0, RS_FAIL_REASON_UM_JOB_FAILED, 0, detail_code);
        case protocol::JobStatus::Cancelled:
            return core::make_result_info(RS_ERR_CANCELLED, 0, RS_FAIL_REASON_UM_JOB_CANCELLED, 0, detail_code);
        case protocol::JobStatus::Disconnected:
            return core::make_result_info(RS_ERR_DISCONNECTED, 0, RS_FAIL_REASON_UM_JOB_CANCELLED, 0, detail_code);
        case protocol::JobStatus::Completed:
            return core::make_ok_result_info();
    }
    return core::make_result_info(RS_ERR_INTERNAL, 0, RS_FAIL_REASON_NONE, 0, detail_code);
}

bool execute_rpc(
    networking::SteamCMClient& cm_client,
    std::string_view method_name,
    const google::protobuf::MessageLite& req,
    std::atomic<bool>& cancel_flag,
    std::chrono::milliseconds timeout,
    const PrivacySettings::RpcSender& custom_rpc,
    protocol::JobResult& out_jr,
    rs_result_info_t& out_error,
    std::string_view detail_code) {
    if (cancel_flag.load(std::memory_order_acquire)) {
        out_error = core::make_result_info(RS_ERR_CANCELLED, 0, RS_FAIL_REASON_NONE, 0, "cancelled");
        return false;
    }
    if (!custom_rpc && (!cm_client.is_connected() || !core::is_valid_individual_steam_id(cm_client.steam_id()))) {
        out_error = core::make_result_info(RS_ERR_NOT_ONLINE, 0, RS_FAIL_REASON_NONE, 0, "not_online");
        return false;
    }

    std::vector<uint8_t> bytes;
    if (!serialize_proto(req, bytes)) {
        out_error = core::make_result_info(RS_ERR_INTERNAL, 0, RS_FAIL_REASON_NONE, 0, "serialize_failed");
        return false;
    }

    auto wait = std::make_shared<RpcWaitState>();
    const auto effective_timeout = timeout.count() > 0 ? timeout : std::chrono::seconds(15);
    auto cb = [wait](protocol::JobResult&& jr) {
        std::lock_guard<std::mutex> lk(wait->mutex);
        wait->result = std::move(jr);
        wait->done = true;
        wait->cv.notify_all();
    };

    const uint64_t job_id = custom_rpc
        ? custom_rpc(method_name, bytes, std::move(cb), effective_timeout)
        : cm_client.send_service_method(method_name, bytes, true, std::move(cb), effective_timeout);

    if (job_id == protocol::kInvalidJobId) {
        out_error = core::make_result_info(RS_ERR_NETWORK, 0, RS_FAIL_REASON_NONE, 0, detail_code);
        return false;
    }

    const auto deadline = std::chrono::steady_clock::now() + effective_timeout + std::chrono::seconds(1);
    std::unique_lock<std::mutex> lk(wait->mutex);
    while (!wait->done) {
        if (cancel_flag.load(std::memory_order_acquire)) {
            lk.unlock();
            if (!custom_rpc) {
                cm_client.cancel_job(job_id);
            }
            out_error = core::make_result_info(RS_ERR_CANCELLED, 0, RS_FAIL_REASON_NONE, 0, "cancelled");
            return false;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            lk.unlock();
            if (!custom_rpc) {
                cm_client.cancel_job(job_id);
            }
            out_error = core::make_result_info(RS_ERR_TIMEOUT, 0, RS_FAIL_REASON_UM_TIMEOUT, 0, detail_code);
            return false;
        }
        wait->cv.wait_for(lk, std::min(
            std::chrono::milliseconds(25),
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now)));
    }

    out_jr = std::move(wait->result);
    if (out_jr.status != protocol::JobStatus::Completed) {
        out_error = map_job_failure(out_jr, detail_code);
        return false;
    }
    const auto eresult = out_jr.packet.proto_header.has_eresult()
        ? static_cast<core::EResult>(out_jr.packet.proto_header.eresult())
        : core::EResult::OK;
    if (eresult != core::EResult::OK) {
        rs_error_t mapped = core::map_eresult_to_rs_error(eresult);
        if (mapped == RS_OK) {
            mapped = RS_ERR_PROTOCOL;
        }
        out_error = core::make_result_info(
            mapped,
            static_cast<uint32_t>(eresult),
            RS_FAIL_REASON_UM_RESULT,
            0,
            detail_code);
        return false;
    }
    return true;
}

} // namespace

rs_privacy_level_t PrivacySettings::normalize_privacy(bool present, int32_t wire_value) noexcept {
    if (!present) {
        return RS_PRIVACY_UNKNOWN;
    }
    // Steam ECommunityPrivacy: Private=1, FriendsOnly=2, Public=3.
    switch (wire_value) {
        case 1: return RS_PRIVACY_PRIVATE;
        case 2: return RS_PRIVACY_FRIENDS_ONLY;
        case 3: return RS_PRIVACY_PUBLIC;
        default: return RS_PRIVACY_UNKNOWN;
    }
}

rs_privacy_settings_t PrivacySettings::project_privacy_settings(
    const ::CPlayer_GetPrivacySettings_Response& response) noexcept {
    rs_privacy_settings_t out{};
    out.header = RS_STRUCT_HEADER_INIT(rs_privacy_settings_t);

    if (!response.has_privacy_settings()) {
        out.profile_privacy = RS_PRIVACY_UNKNOWN;
        out.game_details_privacy = RS_PRIVACY_UNKNOWN;
        out.playtime_privacy = RS_PRIVACY_UNKNOWN;
        return out;
    }

    const auto& s = response.privacy_settings();
    out.profile_privacy = normalize_privacy(s.has_privacy_state(), s.privacy_state());
    out.game_details_privacy = normalize_privacy(s.has_privacy_state_ownedgames(), s.privacy_state_ownedgames());
    out.playtime_privacy = normalize_privacy(s.has_privacy_state_playtime(), s.privacy_state_playtime());
    out.profile_privacy_known = (out.profile_privacy != RS_PRIVACY_UNKNOWN);
    out.game_details_privacy_known = (out.game_details_privacy != RS_PRIVACY_UNKNOWN);
    out.playtime_privacy_known = (out.playtime_privacy != RS_PRIVACY_UNKNOWN);
    return out;
}

PresenceDetailsResult PrivacySettings::project_player_link_details(
    uint64_t self_steam_id,
    const ::CPlayer_GetPlayerLinkDetails_Response& response) noexcept {
    PresenceDetailsResult out;
    out.details.header = RS_STRUCT_HEADER_INIT(rs_presence_details_t);

    if (!core::is_valid_individual_steam_id(self_steam_id)) {
        out.error = RS_ERR_INVALID_ARG;
        out.result_info = core::make_result_info(RS_ERR_INVALID_ARG, 0, RS_FAIL_REASON_NONE, 0, "invalid_steam_id");
        return out;
    }

    if (response.accounts_size() != 1 ||
        !response.accounts(0).has_public_data() ||
        response.accounts(0).public_data().steamid() != self_steam_id) {
        out.error = RS_ERR_ACCOUNT_MISMATCH;
        out.result_info = core::make_result_info(
            RS_ERR_ACCOUNT_MISMATCH, 0, RS_FAIL_REASON_NONE, 0, "presence_account_mismatch");
        return out;
    }

    const auto& acct = response.accounts(0);
    out.details.private_data_available = acct.has_private_data();
    if (acct.has_private_data()) {
        const auto& priv = acct.private_data();
        if (priv.has_persona_state() && priv.persona_state() >= 0 &&
            static_cast<uint32_t>(priv.persona_state()) <= RS_PERSONA_INVISIBLE) {
            out.details.persona_state = static_cast<rs_persona_state_t>(priv.persona_state());
        }
        if (priv.has_persona_state_flags()) {
            out.details.persona_state_flags = priv.persona_state_flags();
        }
        if (priv.has_game_id()) {
            out.details.game_id = priv.game_id();
        }
        if (priv.has_game_is_private()) {
            out.details.game_is_private = priv.game_is_private();
        }
        out.details.game_name_present = priv.has_game_extra_info() && !priv.game_extra_info().empty();
        out.details.rich_presence_present = priv.has_rich_presence_kv() && !priv.rich_presence_kv().empty();
        if (priv.has_game_os_type()) {
            out.details.game_os_type = priv.game_os_type();
        }
    }

    out.error = RS_OK;
    out.result_info = core::make_ok_result_info();
    return out;
}

PrivacySettingsResult PrivacySettings::fetch_privacy_settings(
    networking::SteamCMClient& cm_client,
    const core::Logger* logger,
    std::atomic<bool>& cancel_flag,
    std::chrono::milliseconds timeout,
    const RpcSender& custom_rpc) {
    PrivacySettingsResult res;
    CPlayer_GetPrivacySettings_Request req;
    protocol::JobResult jr;
    rs_result_info_t err_info{};
    if (!execute_rpc(
            cm_client,
            "Player.GetPrivacySettings#1",
            req,
            cancel_flag,
            timeout,
            custom_rpc,
            jr,
            err_info,
            "privacy_settings_unavailable")) {
        res.error = err_info.error;
        res.result_info = err_info;
        return res;
    }

    CPlayer_GetPrivacySettings_Response resp;
    if (!resp.ParseFromArray(jr.packet.body.data(), static_cast<int>(jr.packet.body.size()))) {
        if (logger) {
            logger->warn("PrivacySettings", "Failed to parse CPlayer_GetPrivacySettings_Response");
        }
        res.error = RS_ERR_PROTOCOL;
        res.result_info = core::make_result_info(
            RS_ERR_PROTOCOL, 0, RS_FAIL_REASON_NONE, 0, "privacy_settings_unavailable");
        return res;
    }

    res.settings = project_privacy_settings(resp);
    res.error = RS_OK;
    res.result_info = core::make_ok_result_info();
    return res;
}

PresenceDetailsResult PrivacySettings::fetch_presence_details(
    networking::SteamCMClient& cm_client,
    uint64_t self_steam_id,
    const core::Logger* logger,
    std::atomic<bool>& cancel_flag,
    std::chrono::milliseconds timeout,
    const RpcSender& custom_rpc) {
    PresenceDetailsResult res;
    if (!core::is_valid_individual_steam_id(self_steam_id)) {
        res.error = custom_rpc ? RS_ERR_INVALID_ARG : RS_ERR_NOT_ONLINE;
        res.result_info = core::make_result_info(
            res.error, 0, RS_FAIL_REASON_NONE, 0, custom_rpc ? "invalid_steam_id" : "not_online");
        return res;
    }

    CPlayer_GetPlayerLinkDetails_Request req;
    req.add_steamids(self_steam_id);

    protocol::JobResult jr;
    rs_result_info_t err_info{};
    if (!execute_rpc(
            cm_client,
            "Player.GetPlayerLinkDetails#1",
            req,
            cancel_flag,
            timeout,
            custom_rpc,
            jr,
            err_info,
            "presence_unavailable")) {
        res.error = err_info.error;
        res.result_info = err_info;
        return res;
    }

    CPlayer_GetPlayerLinkDetails_Response resp;
    if (!resp.ParseFromArray(jr.packet.body.data(), static_cast<int>(jr.packet.body.size()))) {
        if (logger) {
            logger->warn("PrivacySettings", "Failed to parse CPlayer_GetPlayerLinkDetails_Response");
        }
        res.error = RS_ERR_PROTOCOL;
        res.result_info = core::make_result_info(
            RS_ERR_PROTOCOL, 0, RS_FAIL_REASON_NONE, 0, "presence_unavailable");
        return res;
    }

    return project_player_link_details(self_steam_id, resp);
}

} // namespace readysteam::social
