// SPDX-License-Identifier: GPL-3.0-only
#include "Session/ProfileSession.hpp"

#include "ContentProvider/CDNClient.hpp"
#include "ContentProvider/ChunkAuthorization.hpp"
#include "Core/ErrorMapping.hpp"
#include "Core/StringUtils.hpp"

#include <algorithm>
#include <memory>
#include <mutex>

namespace readysteam::session {
namespace {

using content_provider::ChunkAuthorization;
using content_provider::CDNClient;
using content_provider::CDNServerInfo;
using content_provider::DepotManifest;

struct DepotTransport {
    CDNServerInfo server;
    ChunkAuthorization authorization;
    uint32_t app_id{0};
    uint32_t depot_id{0};
};

class SteamContentSource {
public:
    SteamContentSource(networking::SteamCMClient& connection, const core::Logger* logger,
                       uint32_t app, std::string branch, std::chrono::milliseconds timeout)
        : cm_(connection), cdn_(logger), app_(app), branch_(std::move(branch)), timeout_(timeout) {}

    rs_error_t load(const content::SelectedDepot& selected, content::InstallDepotPayload& output,
                    std::atomic<bool>& cancel) {
        if (servers_.empty()) {
            const auto code = cdn_.get_servers_for_steam_pipe(cm_, 0, 20, servers_, cancel, timeout_);
            if (code != RS_OK) return code;
        }
        const auto source_app = selected.source_app_id ? selected.source_app_id : app_;
        auto error = cdn_.get_depot_decryption_key(cm_, source_app, selected.depot_id,
                                                   output.depot_key, cancel, timeout_);
        if (error != RS_OK) return error;
        uint64_t request_code = 0;
        error = cdn_.get_manifest_request_code(cm_, source_app, selected.depot_id, selected.manifest_id,
                                               branch_, {}, request_code, cancel, timeout_);
        if (error != RS_OK) return error;

        // Only a CM-discovered origin eligible for this title can receive
        // either an anonymous content request or a host-specific CDN token.
        error = RS_ERR_NOT_FOUND;
        std::vector<std::shared_ptr<DepotTransport>> origins;
        for (const auto& server : servers_) {
            if (cancel.load(std::memory_order_acquire)) return RS_ERR_CANCELLED;
            if (server.use_as_proxy || !server.supports_https() ||
                (!server.allows_app(app_) && !server.allows_app(source_app))) continue;
            auto origin = std::make_shared<DepotTransport>();
            origin->server = server;
            origin->app_id = source_app;
            origin->depot_id = selected.depot_id;
            origins.push_back(std::move(origin));
            if (origins.size() == 4) break;
        }
        for (auto position = origins.begin(); position != origins.end(); ++position) {
            const auto& origin = *position;
            auto fetch = [&] {
                return cdn_.fetch_manifest(origin->server, selected.depot_id, selected.manifest_id, request_code,
                    origin->authorization.snapshot()->value.token, &output.depot_key, output.manifest, cancel, timeout_);
            };
            error = fetch();
            if (error == RS_ERR_NOT_AUTHORIZED) {
                error = authenticate(*origin, origin->authorization.snapshot(), cancel)->status;
                if (error == RS_OK) error = fetch();
            }
            if (error == RS_OK) {
                std::rotate(origins.begin(), position, position + 1);
                break;
            }
            if (error == RS_ERR_PROTOCOL || error == RS_ERR_CLOUD_INTEGRITY || error == RS_ERR_CANCELLED)
                return error;
        }
        if (error != RS_OK) return error;
        output.selection = selected;
        output.max_parallel_fetches = 12;
        auto preferred = std::make_shared<std::atomic<size_t>>(0);
        output.fetch_chunk = [this, origins = std::move(origins), preferred](
            const content_provider::DepotChunkData& chunk, std::vector<uint8_t>& bytes, std::atomic<bool>& stopped) {
            rs_error_t last = RS_ERR_NOT_FOUND;
            const size_t start = preferred->load(std::memory_order_relaxed);
            for (size_t i = 0; i < origins.size(); ++i) {
                if (stopped.load(std::memory_order_acquire)) return RS_ERR_CANCELLED;
                const size_t which = (start + i) % origins.size();
                const auto& origin = origins[which];
                auto ticket = origin->authorization.snapshot();
                auto fetch = [&] {
                    if (stopped.load(std::memory_order_acquire)) return RS_ERR_CANCELLED;
                    if (ticket->status != RS_OK) return ticket->status;
                    const auto timeout = i + 1 == origins.size() ?
                        std::max(timeout_, std::chrono::milliseconds(60000)) : std::chrono::milliseconds(12000);
                    return cdn_.fetch_chunk(origin->server, origin->depot_id, chunk.sha_hex(), chunk.cb_compressed,
                        ticket->value.token, bytes, stopped, timeout);
                };
                last = fetch();
                if (last == RS_ERR_NOT_AUTHORIZED && ticket->status == RS_OK) {
                    ticket = authenticate(*origin, ticket, stopped);
                    last = fetch();
                }
                if (last == RS_OK) {
                    // When a CDN fails, subsequent chunks start at the last
                    // working CM-approved origin instead of timing out again.
                    if (i) preferred->store(which, std::memory_order_relaxed);
                    return RS_OK;
                }
                if (last == RS_ERR_CANCELLED || last == RS_ERR_PROTOCOL || last == RS_ERR_CLOUD_INTEGRITY)
                    return last;
            }
            return last;
        };
        return RS_OK;
    }

private:
    ChunkAuthorization::Snapshot authenticate(DepotTransport& origin, const ChunkAuthorization::Snapshot& ticket,
                                               std::atomic<bool>& cancel) {
        return origin.authorization.refresh(ticket, cancel, [&](auto& token) {
            // Different origins share one CM connection. Chunk GETs never take this lock.
            std::lock_guard refresh(refresh_lock_);
            if (cancel.load(std::memory_order_acquire)) return RS_ERR_CANCELLED;
            return cdn_.get_cdn_auth_token(cm_, origin.app_id, origin.depot_id, origin.server.effective_host(),
                                           token, cancel, timeout_);
        });
    }

    networking::SteamCMClient& cm_;
    CDNClient cdn_;
    std::mutex refresh_lock_;
    uint32_t app_;
    std::string branch_;
    std::chrono::milliseconds timeout_;
    std::vector<CDNServerInfo> servers_;
};

} // namespace

rs_error_t ProfileSession::content_install(
    content::ContentInstallRequest request, rs_request_id_t* out_req_id,
    rs_content_install_progress_callback_t progress, void* progress_ctx,
    rs_content_install_callback_t completion, void* completion_ctx) {
    if (!out_req_id || !completion) return RS_ERR_INVALID_ARG;
    *out_req_id = RS_REQUEST_ID_INVALID;
    if (request.selection.platform != RS_PLATFORM_WINDOWS && request.selection.platform != RS_PLATFORM_MACOS)
        return RS_ERR_NOT_IMPLEMENTED;
    request.selection.mode = content::SelectionMode::ReadyDownloadV1;
    std::string reason;
    std::array<uint8_t, 16> job_uuid{};
    if (!content::DepotSelector::validate_request(request.selection, reason) ||
        !core::parse_uuid(request.job_id, job_uuid) ||
        request.expected_fingerprint.size() != 64 ||
        request.expected_fingerprint.find_first_not_of("0123456789abcdef") != std::string::npos)
        return RS_ERR_INVALID_ARG;
    request.job_id = core::format_uuid(job_uuid);
    request.profile_id = core::format_uuid(profile_uuid());

    uint64_t epoch = 0, account = 0;
    const auto status = require_online_epoch(epoch, account);
    if (status != RS_OK) return status;
    if (!request.steam_id || request.steam_id != account) return RS_ERR_ACCOUNT_MISMATCH;

    auto active = std::make_shared<ActiveRequest>();
    active->id = next_request_id_.fetch_add(1, std::memory_order_relaxed);
    if (active->id == RS_REQUEST_ID_INVALID)
        active->id = next_request_id_.fetch_add(1, std::memory_order_relaxed);
    active->worker_owns_terminal = true;
    const auto request_id = active->id;
    {
        std::lock_guard lock(requests_mutex_);
        if (destroying_.load(std::memory_order_acquire)) return RS_ERR_NOT_INITIALIZED;
        if (!active_requests_.emplace(request_id, active).second) return RS_ERR_BUSY;
    }
    auto self = shared_from_this();
    const auto timeout = std::chrono::seconds(config_.request_timeout_sec ? config_.request_timeout_sec : 30);
    if (!spawn_worker([self, active, request = std::move(request), request_id, timeout, epoch, account,
                       progress, progress_ctx, completion, completion_ctx]() {
        content::ContentInstallResult installed;
        const auto authorized = [&] {
            uint64_t current_epoch = 0, current_account = 0;
            return !active->cancel_flag.load(std::memory_order_acquire) &&
                self->require_online_epoch(current_epoch, current_account) == RS_OK &&
                current_epoch == epoch && current_account == account;
        };
        std::chrono::steady_clock::time_point last_progress{};
        std::string phase;
        const auto notify = [&](const content::ContentProgress& update) {
            if (!progress) return;
            const auto now = std::chrono::steady_clock::now();
            if (phase == update.phase && update.completed != update.total && now - last_progress < std::chrono::milliseconds(200))
                return;
            if (!authorized()) return;
            phase = update.phase;
            last_progress = now;
            rs_content_install_progress_t value{};
            value.header = RS_STRUCT_HEADER_INIT(rs_content_install_progress_t);
            value.phase = update.phase;
            value.bytes_completed = update.completed;
            value.bytes_total = update.total;
            value.network_bytes_received = update.network;
            self->invoke_callback_guarded([&] { progress(request_id, &value, progress_ctx); });
        };
        try {
            content::InstallPlanModel plan;
            const auto prior = content::ContentInstall::recover(request, authorized, active->cancel_flag);
            if (prior) {
                installed = *prior;
            } else {
                auto selected = content::InstallSizePlanner::build_install_plan(self->cm_client_, self->license_list_,
                    self->pics_, &self->pics_cache_, &self->entitlement_cache_, epoch, request.selection, true,
                    self->logger_, active->cancel_flag, timeout);
                if (selected.error != RS_OK) installed = {selected.error, selected.detail_code, {}};
                else plan = std::move(selected.plan);
            }
            if (!prior && installed.error == RS_OK) {
                SteamContentSource source(self->cm_client_, self->logger_, request.selection.app_id,
                                          request.selection.branch, timeout);
                installed = content::ContentInstall::run(request, plan,
                    [&](const auto& depot, auto& payload, auto& cancel) { return source.load(depot, payload, cancel); },
                    authorized, notify, active->cancel_flag);
            }
        } catch (...) {
            installed = {RS_ERR_INTERNAL, "steam_content_failed", {}};
        }
        if (installed.error != RS_OK && active->cancel_flag.load(std::memory_order_acquire))
            installed = {RS_ERR_CANCELLED, "cancelled", {}};
        if (!self->claim_delivery(active)) return;
        const auto result = installed.error == RS_OK ? core::make_ok_result_info() :
            core::make_result_info(installed.error, 0, RS_FAIL_REASON_NONE, 0, installed.detail);
        self->invoke_callback_guarded([&] {
            completion(request_id, &result, installed.json.empty() ? nullptr : installed.json.data(),
                       installed.json.size(), completion_ctx);
        });
    })) {
        erase_request(request_id);
        return RS_ERR_NOT_INITIALIZED;
    }
    *out_req_id = request_id;
    return RS_OK;
}

} // namespace readysteam::session
