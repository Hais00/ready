// SPDX-License-Identifier: GPL-3.0-only
#include "Achievements/AchievementService.hpp"

#include "Core/ErrorMapping.hpp"
#include "Core/StringUtils.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <condition_variable>
#include <unordered_set>

namespace readysteam::achievements {

namespace {

struct AchRpcWait {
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

std::string clip_text(std::string_view s, size_t max_len) {
    if (s.size() <= max_len) {
        return std::string(s);
    }
    return std::string(s.substr(0, max_len));
}

bool has_ascii_control(std::string_view s) noexcept {
    for (unsigned char ch : s) {
        if (ch < 0x20u || ch == 0x7Fu) {
            return true;
        }
    }
    return false;
}

bool is_allowed_icon_host(std::string_view host) noexcept {
    const std::string lower = core::ascii_tolower(host);
    auto ends_with = [&](std::string_view suffix) {
        return lower.size() >= suffix.size() &&
               lower.compare(lower.size() - suffix.size(), suffix.size(), suffix) == 0;
    };
    return lower == "steamstatic.com" ||
           ends_with(".steamstatic.com") ||
           ends_with(".steamusercontent.com") ||
           ends_with(".steampowered.com") ||
           lower == "steamcdn-a.akamaihd.net";
}

rs_result_info_t map_rpc_failure(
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
    const AchievementService::RpcSender& custom_rpc,
    const AchievementService::SessionCheck& session_is_current,
    protocol::JobResult& out_jr,
    rs_result_info_t& out_error,
    std::string_view detail_code) {
    if (cancel_flag.load(std::memory_order_acquire)) {
        out_error = core::make_result_info(RS_ERR_CANCELLED, 0, RS_FAIL_REASON_NONE, 0, "cancelled");
        return false;
    }
    const auto session_changed = [&] {
        if (!session_is_current || session_is_current()) return false;
        out_error = core::make_result_info(RS_ERR_DISCONNECTED, 0, RS_FAIL_REASON_NONE, 0, "disconnected");
        return true;
    };
    if (session_changed()) return false;
    if (!custom_rpc && (!cm_client.is_connected() || !core::is_valid_individual_steam_id(cm_client.steam_id()))) {
        out_error = core::make_result_info(RS_ERR_NOT_ONLINE, 0, RS_FAIL_REASON_NONE, 0, "not_online");
        return false;
    }

    std::vector<uint8_t> bytes;
    if (!serialize_proto(req, bytes)) {
        out_error = core::make_result_info(RS_ERR_INTERNAL, 0, RS_FAIL_REASON_NONE, 0, "serialize_failed");
        return false;
    }

    auto wait = std::make_shared<AchRpcWait>();
    const auto effective_timeout = timeout.count() > 0 ? timeout : std::chrono::seconds(15);
    auto cb = [wait](protocol::JobResult&& jr) {
        std::lock_guard<std::mutex> lk(wait->mutex);
        wait->result = std::move(jr);
        wait->done = true;
        wait->cv.notify_all();
    };

    if (session_changed()) return false;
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
        if (session_changed()) {
            lk.unlock();
            if (!custom_rpc) cm_client.cancel_job(job_id);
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

    if (session_changed()) return false;
    out_jr = std::move(wait->result);
    if (out_jr.status != protocol::JobStatus::Completed) {
        out_error = map_rpc_failure(out_jr, detail_code);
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

void AchievementService::reset() {
    std::lock_guard<std::mutex> lock(mutex_);
    cache_.clear();
}

std::string AchievementService::sanitize_language(std::string_view language) {
    if (language.empty() || language.size() > 32) {
        return "english";
    }
    for (unsigned char ch : language) {
        if (std::isalpha(ch) == 0 && ch != '_' && ch != '-') {
            return "english";
        }
    }
    return core::ascii_tolower(language);
}

std::string AchievementService::sanitize_icon_url(uint32_t app_id, std::string_view value) {
    std::string_view trimmed = core::trim(value);
    if (trimmed.empty() || value.size() > 512 || has_ascii_control(value)) {
        return {};
    }

    // Absolute HTTPS URL check
    if (value.find("://") != std::string_view::npos) {
        if (value.size() < 9 || !core::ascii_iequals(value.substr(0, 8), "https://")) {
            return {};
        }
        if (value.find('@') != std::string_view::npos || value.find('#') != std::string_view::npos) {
            return {};
        }
        const size_t host_start = 8;
        const size_t slash = value.find('/', host_start);
        const size_t query = value.find('?', host_start);
        const size_t auth_end = std::min({slash, query, value.size()});
        const std::string_view host = value.substr(host_start, auth_end - host_start);
        if (host.empty() || host.find(':') != std::string_view::npos) {
            return {};
        }
        if (!is_allowed_icon_host(host)) {
            return {};
        }
        return std::string(value);
    }

    // App-relative filename (e.g. "<hash>.jpg" or "ach_01.png")
    const size_t dot = value.rfind('.');
    if (app_id == 0 || dot == std::string_view::npos || dot < 1 || dot > 128) {
        return {};
    }
    const std::string_view ext = value.substr(dot);
    if (!core::ascii_iequals(ext, ".jpg") && !core::ascii_iequals(ext, ".png")) {
        return {};
    }
    const std::string_view stem = value.substr(0, dot);
    for (unsigned char ch : stem) {
        if (std::isalnum(ch) == 0 && ch != '_' && ch != '-') {
            return {};
        }
    }
    return "https://shared.akamai.steamstatic.com/community_assets/images/apps/" +
           std::to_string(app_id) + "/" + std::string(value);
}

rs_error_t AchievementService::validate_schema_and_state(
    const ::CPlayer_GetGameAchievements_Response& schema,
    const ::CPlayer_GetUserAchievements_Response& user,
    std::string& out_detail_code) noexcept {
    if (static_cast<uint32_t>(schema.achievements_size()) > RS_MAX_ACHIEVEMENTS_ITEMS ||
        static_cast<uint32_t>(user.achievements_size()) > RS_MAX_ACHIEVEMENTS_ITEMS) {
        out_detail_code = "achievement_schema_too_large";
        return RS_ERR_PROTOCOL;
    }

    bool matches = false;
    if (schema.has_schema_hash() && user.has_schema_hash()) {
        matches = (schema.schema_hash() == user.schema_hash());
    } else if (schema.has_schema_version() && user.has_schema_version()) {
        matches = (schema.schema_version() == user.schema_version());
    }

    const bool empty_without_metadata =
        schema.achievements_size() == 0 &&
        user.achievements_size() == 0 &&
        !schema.has_schema_hash() &&
        !user.has_schema_hash() &&
        !schema.has_schema_version() &&
        !user.has_schema_version();

    if (!matches && !empty_without_metadata) {
        out_detail_code = "achievement_schema_changed";
        return RS_ERR_ACHIEVEMENT_SCHEMA_CHANGED;
    }

    std::unordered_set<uint32_t> schema_keys;
    schema_keys.reserve(static_cast<size_t>(schema.achievements_size()));
    for (const auto& a : schema.achievements()) {
        if (!schema_keys.insert(a.internal_key()).second) {
            out_detail_code = "achievement_schema_invalid";
            return RS_ERR_PROTOCOL;
        }
    }

    std::unordered_set<uint32_t> user_keys;
    user_keys.reserve(static_cast<size_t>(user.achievements_size()));
    for (const auto& u : user.achievements()) {
        if (!user_keys.insert(u.internal_key()).second) {
            out_detail_code = "achievement_schema_invalid";
            return RS_ERR_PROTOCOL;
        }
    }

    out_detail_code.clear();
    return RS_OK;
}

AchievementsPageResult AchievementService::project_achievements(
    uint32_t app_id,
    std::string_view language,
    const ::CPlayer_GetGameAchievements_Response& schema,
    const ::CPlayer_GetUserAchievements_Response& user,
    uint32_t offset,
    uint32_t limit) {
    AchievementsPageResult res;
    res.app_id = app_id;
    res.language = sanitize_language(language);
    res.offset = offset;

    const uint32_t effective_limit = (limit == 0) ? kDefaultLimit : limit;
    if (app_id == 0 || offset > RS_MAX_ACHIEVEMENTS_ITEMS ||
        effective_limit < 1 || effective_limit > kMaxLimit) {
        res.error = RS_ERR_INVALID_ARG;
        res.result_info = core::make_result_info(RS_ERR_INVALID_ARG, 0, RS_FAIL_REASON_NONE, 0, "invalid_request");
        return res;
    }

    std::string detail;
    const rs_error_t val_err = validate_schema_and_state(schema, user, detail);
    if (val_err != RS_OK) {
        res.error = val_err;
        res.result_info = core::make_result_info(val_err, 0, RS_FAIL_REASON_NONE, 0, detail);
        return res;
    }

    std::unordered_map<uint32_t, const CPlayer_GetUserAchievements_Response::Achievement*> personal;
    personal.reserve(static_cast<size_t>(user.achievements_size()));
    for (const auto& u : user.achievements()) {
        personal.emplace(u.internal_key(), &u);
    }

    std::vector<const CPlayer_GetGameAchievements_Response::Achievement*> all;
    all.reserve(static_cast<size_t>(schema.achievements_size()));
    uint32_t unlocked_total = 0;
    for (const auto& a : schema.achievements()) {
        if (a.archived()) {
            continue;
        }
        all.push_back(&a);
        auto it = personal.find(a.internal_key());
        if (it != personal.end() && it->second->unlocked()) {
            ++unlocked_total;
        }
    }

    if (offset > all.size()) {
        res.error = RS_ERR_INVALID_ARG;
        res.result_info = core::make_result_info(RS_ERR_INVALID_ARG, 0, RS_FAIL_REASON_NONE, 0, "invalid_request");
        return res;
    }

    const size_t end = std::min<size_t>(all.size(), static_cast<size_t>(offset) + effective_limit);
    res.achievements.reserve(end - offset);

    for (size_t i = offset; i < end; ++i) {
        const auto& a = *all[i];
        auto it = personal.find(a.internal_key());
        const auto* u = (it != personal.end()) ? it->second : nullptr;

        // Sparse state: omitted entries are locked.
        const bool unlocked = (u != nullptr && u->unlocked());
        const bool secret = a.hidden() && !unlocked;

        AchievementItemModel item;
        item.key = a.internal_key();
        item.hidden = a.hidden();
        item.state_known = true;
        item.unlocked = unlocked;
        item.internal_name = clip_text(a.internal_name(), 256);

        if (unlocked) {
            item.has_progress = true;
            item.progress = 1.0;
            if (u->has_unlock_time()) {
                item.has_unlocked_at = true;
                item.unlocked_at_unix = u->unlock_time();
            }
        } else if (u != nullptr) {
            if (a.progress_type() == k_EAchievementProgressType_Int &&
                u->has_progress_int() &&
                a.max_progress_int() > a.min_progress_int()) {
                const double span = static_cast<double>(a.max_progress_int()) -
                                    static_cast<double>(a.min_progress_int());
                const double num = static_cast<double>(u->progress_int()) -
                                   static_cast<double>(a.min_progress_int());
                item.progress = std::clamp(num / span, 0.0, 1.0);
                item.has_progress = true;
            } else if (a.progress_type() == k_EAchievementProgressType_Float &&
                       u->has_progress_float() &&
                       std::isfinite(u->progress_float()) &&
                       std::isfinite(a.min_progress_float()) &&
                       std::isfinite(a.max_progress_float()) &&
                       a.max_progress_float() > a.min_progress_float()) {
                const double span = static_cast<double>(a.max_progress_float()) -
                                    static_cast<double>(a.min_progress_float());
                const double num = static_cast<double>(u->progress_float()) -
                                   static_cast<double>(a.min_progress_float());
                item.progress = std::clamp(num / span, 0.0, 1.0);
                item.has_progress = true;
            }
        }

        if (secret) {
            item.name = "Obiettivo nascosto";
            item.description.clear();
            item.icon_url.clear();
            item.locked_icon_url.clear();
        } else {
            item.name = clip_text(a.localized_name(), 256);
            item.description = clip_text(a.localized_desc(), 1024);
            item.icon_url = sanitize_icon_url(app_id, unlocked ? a.icon() : a.icon_gray());
            item.locked_icon_url = sanitize_icon_url(app_id, a.icon_gray());
        }

        res.achievements.push_back(std::move(item));
    }

    res.schema_hash = schema.schema_hash();
    res.schema_version = schema.schema_version() >= 0
        ? static_cast<uint32_t>(schema.schema_version())
        : 0u;
    res.schema_matches_state = true;
    res.total = static_cast<uint32_t>(all.size());
    res.unlocked = unlocked_total;
    res.personal_state_complete = true;
    res.has_more = (offset + res.achievements.size()) < all.size();
    res.read_only = true;
    res.error = RS_OK;
    res.result_info = core::make_ok_result_info();
    return res;
}

AchievementsPageResult AchievementService::parse_and_project(
    uint32_t app_id,
    std::string_view language,
    std::span<const uint8_t> schema_proto_bytes,
    std::span<const uint8_t> user_proto_bytes,
    uint32_t offset,
    uint32_t limit) {
    CPlayer_GetGameAchievements_Response schema;
    if (!schema.ParseFromArray(schema_proto_bytes.data(), static_cast<int>(schema_proto_bytes.size()))) {
        AchievementsPageResult res;
        res.error = RS_ERR_PROTOCOL;
        res.result_info = core::make_result_info(
            RS_ERR_PROTOCOL, 0, RS_FAIL_REASON_NONE, 0, "achievement_schema_invalid");
        return res;
    }

    CPlayer_GetUserAchievements_Response user;
    if (!user.ParseFromArray(user_proto_bytes.data(), static_cast<int>(user_proto_bytes.size()))) {
        AchievementsPageResult res;
        res.error = RS_ERR_PROTOCOL;
        res.result_info = core::make_result_info(
            RS_ERR_PROTOCOL, 0, RS_FAIL_REASON_NONE, 0, "achievement_schema_invalid");
        return res;
    }

    return project_achievements(app_id, language, schema, user, offset, limit);
}

AchievementsPageResult AchievementService::fetch_achievements(
    networking::SteamCMClient& cm_client,
    uint64_t self_steam_id,
    uint32_t app_id,
    uint32_t offset,
    uint32_t limit,
    bool refresh,
    std::string_view language,
    std::atomic<bool>& cancel_flag,
    std::chrono::milliseconds timeout,
    const RpcSender& custom_rpc,
    const SessionCheck& session_is_current) {
    const std::string clean_lang = sanitize_language(language);
    const uint32_t effective_limit = (limit == 0) ? kDefaultLimit : limit;

    if (app_id == 0 || offset > RS_MAX_ACHIEVEMENTS_ITEMS ||
        effective_limit < 1 || effective_limit > kMaxLimit) {
        AchievementsPageResult res;
        res.error = RS_ERR_INVALID_ARG;
        res.result_info = core::make_result_info(RS_ERR_INVALID_ARG, 0, RS_FAIL_REASON_NONE, 0, "invalid_request");
        return res;
    }

    if (session_is_current && !session_is_current()) {
        AchievementsPageResult res;
        res.error = RS_ERR_DISCONNECTED;
        res.result_info = core::make_result_info(RS_ERR_DISCONNECTED, 0, RS_FAIL_REASON_NONE, 0, "disconnected");
        return res;
    }
    if (!custom_rpc && (!cm_client.is_connected() || !core::is_valid_individual_steam_id(self_steam_id))) {
        AchievementsPageResult res;
        res.error = RS_ERR_NOT_ONLINE;
        res.result_info = core::make_result_info(RS_ERR_NOT_ONLINE, 0, RS_FAIL_REASON_NONE, 0, "not_online");
        return res;
    }

    const std::string cache_key = std::to_string(self_steam_id) + ":" +
                                  std::to_string(app_id) + ":" + clean_lang;
    const auto now = std::chrono::steady_clock::now();

    if (!refresh) {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = cache_.find(cache_key);
        if (it != cache_.end() && (now - it->second.created) <= kCacheTtl) {
            return project_achievements(
                app_id, clean_lang, it->second.schema, it->second.user, offset, effective_limit);
        }
    }

    for (int attempt = 0; attempt < 2; ++attempt) {
        CPlayer_GetGameAchievements_Request schema_req;
        schema_req.set_appid(app_id);
        schema_req.set_language(clean_lang);
        schema_req.set_hash_only(false);

        protocol::JobResult schema_jr;
        rs_result_info_t err_info{};
        if (!execute_rpc(
                cm_client,
                "Player.GetGameAchievements#1",
                schema_req,
                cancel_flag,
                timeout,
                custom_rpc,
                session_is_current,
                schema_jr,
                err_info,
                "achievement_schema_unavailable")) {
            AchievementsPageResult res;
            res.error = err_info.error;
            res.result_info = err_info;
            return res;
        }

        CPlayer_GetGameAchievements_Response schema_resp;
        if (!schema_resp.ParseFromArray(
                schema_jr.packet.body.data(),
                static_cast<int>(schema_jr.packet.body.size()))) {
            AchievementsPageResult res;
            res.error = RS_ERR_PROTOCOL;
            res.result_info = core::make_result_info(
                RS_ERR_PROTOCOL, 0, RS_FAIL_REASON_NONE, 0, "achievement_schema_unavailable");
            return res;
        }

        CPlayer_GetUserAchievements_Request user_req;
        user_req.set_steamid(self_steam_id);
        user_req.set_appid(app_id);

        protocol::JobResult user_jr;
        if (!execute_rpc(
                cm_client,
                "Player.GetUserAchievements#1",
                user_req,
                cancel_flag,
                timeout,
                custom_rpc,
                session_is_current,
                user_jr,
                err_info,
                "achievement_state_unavailable")) {
            AchievementsPageResult res;
            res.error = err_info.error;
            res.result_info = err_info;
            return res;
        }

        CPlayer_GetUserAchievements_Response user_resp;
        if (!user_resp.ParseFromArray(
                user_jr.packet.body.data(),
                static_cast<int>(user_jr.packet.body.size()))) {
            AchievementsPageResult res;
            res.error = RS_ERR_PROTOCOL;
            res.result_info = core::make_result_info(
                RS_ERR_PROTOCOL, 0, RS_FAIL_REASON_NONE, 0, "achievement_state_unavailable");
            return res;
        }

        std::string detail;
        const rs_error_t val_err = validate_schema_and_state(schema_resp, user_resp, detail);
        if (val_err == RS_ERR_ACHIEVEMENT_SCHEMA_CHANGED && attempt == 0) {
            if (logger_) {
                logger_->info("AchievementService", "Schema mismatch on attempt 0; retrying once");
            }
            continue;
        }
        if (val_err != RS_OK) {
            AchievementsPageResult res;
            res.error = val_err;
            res.result_info = core::make_result_info(val_err, 0, RS_FAIL_REASON_NONE, 0, detail);
            return res;
        }

        auto projected = project_achievements(
            app_id, clean_lang, schema_resp, user_resp, offset, effective_limit);
        if (projected.error == RS_OK) {
            std::lock_guard<std::mutex> lock(mutex_);
            if (cache_.size() >= kMaxCacheEntries) {
                cache_.clear();
            }
            CacheEntry entry;
            entry.self_steam_id = self_steam_id;
            entry.app_id = app_id;
            entry.language = clean_lang;
            entry.created = std::chrono::steady_clock::now();
            entry.schema = std::move(schema_resp);
            entry.user = std::move(user_resp);
            cache_[cache_key] = std::move(entry);
        }
        return projected;
    }

    AchievementsPageResult res;
    res.error = RS_ERR_ACHIEVEMENT_SCHEMA_CHANGED;
    res.result_info = core::make_result_info(
        RS_ERR_ACHIEVEMENT_SCHEMA_CHANGED, 0, RS_FAIL_REASON_NONE, 0, "achievement_schema_changed");
    return res;
}

} // namespace readysteam::achievements
