// SPDX-License-Identifier: GPL-3.0-only

#include <doctest/doctest.h>

#include <ReadySteam/ReadySteam.h>

#include "Core/Crypto.hpp"
#include "Core/ErrorMapping.hpp"
#include "Core/Logging.hpp"
#include "Core/StringUtils.hpp"
#include "Library/OwnedGames.hpp"
#include "Licensing/LicenseList.hpp"
#include "Networking/CMDirectory.hpp"
#include "Networking/SteamCMClient.hpp"
#include "Protocol/Compression.hpp"
#include "Protocol/EMsg.hpp"
#include "Protocol/JobRegistry.hpp"
#include "Protocol/KeyValue.hpp"
#include "Protocol/PacketFraming.hpp"
#if !defined(__APPLE__) || __has_include("Darwin/DarwinPowerObserver.hpp")
#  include "Session/ProfileSession.hpp"
#  include "Session/SessionManager.hpp"
#  define RS_HAS_SESSION_INTERNALS 1
#else
#  define RS_HAS_SESSION_INTERNALS 0
#endif
#include "Social/FriendsBasic.hpp"

#include "steammessages_clientserver.pb.h"
#include "steammessages_clientserver_friends.pb.h"

#include <openssl/bn.h>
#include <openssl/evp.h>
#include <openssl/rsa.h>
#include <zlib.h>
#include <zstd.h>

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

std::filesystem::path fixture_path(const char* filename) {
    return std::filesystem::path(__FILE__).parent_path().parent_path() / "Fixtures" / "phase1" / filename;
}

std::string read_text_file(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    REQUIRE(in.is_open());
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

std::vector<uint8_t> compress_with_zlib(std::span<const uint8_t> input, int window_bits) {
    z_stream zs{};
    REQUIRE(deflateInit2(&zs, Z_DEFAULT_COMPRESSION, Z_DEFLATED, window_bits, 8, Z_DEFAULT_STRATEGY) == Z_OK);
    zs.next_in = const_cast<Bytef*>(reinterpret_cast<const Bytef*>(input.data()));
    zs.avail_in = static_cast<uInt>(input.size());

    std::vector<uint8_t> out;
    uint8_t chunk[16384];
    int rc = Z_OK;
    do {
        zs.next_out = chunk;
        zs.avail_out = sizeof(chunk);
        rc = deflate(&zs, Z_FINISH);
        REQUIRE((rc == Z_OK || rc == Z_STREAM_END));
        const size_t produced = sizeof(chunk) - zs.avail_out;
        out.insert(out.end(), chunk, chunk + produced);
    } while (rc != Z_STREAM_END);

    deflateEnd(&zs);
    return out;
}

std::vector<uint8_t> aes_256_encrypt_for_test(
    const EVP_CIPHER* cipher,
    std::span<const uint8_t, 32> key,
    const uint8_t* iv,
    std::span<const uint8_t> plaintext,
    bool pkcs7_padding) {
    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    REQUIRE(ctx != nullptr);
    REQUIRE(EVP_EncryptInit_ex(ctx, cipher, nullptr, key.data(), iv) == 1);
    EVP_CIPHER_CTX_set_padding(ctx, pkcs7_padding ? 1 : 0);

    std::vector<uint8_t> out(plaintext.size() + 32);
    int len1 = 0;
    REQUIRE(EVP_EncryptUpdate(ctx, out.data(), &len1, plaintext.data(), static_cast<int>(plaintext.size())) == 1);
    int len2 = 0;
    REQUIRE(EVP_EncryptFinal_ex(ctx, out.data() + len1, &len2) == 1);
    out.resize(static_cast<size_t>(len1 + len2));
    EVP_CIPHER_CTX_free(ctx);
    return out;
}

void append_u32_le(std::vector<uint8_t>& dst, uint32_t v) {
    dst.push_back(static_cast<uint8_t>(v & 0xFFu));
    dst.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    dst.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    dst.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
}

struct SyncWaiter {
    std::mutex mutex;
    std::condition_variable cv;
    bool done{false};
    rs_request_id_t req_id{RS_REQUEST_ID_INVALID};
    rs_result_info_t result{};

    void complete(rs_request_id_t id, const rs_result_info_t* info) {
        std::lock_guard<std::mutex> lock(mutex);
        req_id = id;
        if (info) {
            result = *info;
        }
        done = true;
        cv.notify_all();
    }

    bool wait(std::chrono::milliseconds timeout = std::chrono::milliseconds(3000)) {
        std::unique_lock<std::mutex> lock(mutex);
        return cv.wait_for(lock, timeout, [&]() { return done; });
    }
};

void dummy_status_cb(rs_request_id_t, const rs_result_info_t*, void*) {}
void dummy_auth_cb(rs_request_id_t, const rs_result_info_t*, const rs_account_info_t*, void*) {}
void dummy_connect_cb(rs_request_id_t, const rs_result_info_t*, const rs_account_info_t*, bool, void*) {}
void dummy_library_cb(rs_request_id_t, const rs_result_info_t*, const rs_library_snapshot_t*, void*) {}
void dummy_friends_cb(rs_request_id_t, const rs_result_info_t*, const rs_friends_snapshot_t*, void*) {}
void dummy_catalog_cb(rs_request_id_t, const rs_result_info_t*, const rs_catalog_details_t*, void*) {}
void dummy_game_auth_cb(rs_request_id_t, const rs_result_info_t*, const rs_game_auth_result_t*, void*) {}
void dummy_install_plan_cb(rs_request_id_t, const rs_result_info_t*, const rs_install_plan_t*, void*) {}
void dummy_social_mutation_cb(rs_request_id_t, const rs_result_info_t*, const rs_social_mutation_result_t*, void*) {}
void dummy_privacy_cb(rs_request_id_t, const rs_result_info_t*, const rs_privacy_settings_t*, void*) {}
void dummy_presence_cb(rs_request_id_t, const rs_result_info_t*, const rs_presence_details_t*, void*) {}
void dummy_chat_history_cb(rs_request_id_t, const rs_result_info_t*, const rs_chat_history_t*, void*) {}
void dummy_chat_send_cb(rs_request_id_t, const rs_result_info_t*, const rs_chat_send_result_t*, void*) {}
void dummy_join_state_cb(rs_request_id_t, const rs_result_info_t*, const rs_game_join_state_t*, void*) {}
void dummy_prepare_join_cb(rs_request_id_t, const rs_result_info_t*, const rs_prepare_join_result_t*, void*) {}
void dummy_achievements_cb(rs_request_id_t, const rs_result_info_t*, const rs_achievements_page_t*, void*) {}
void dummy_cloud_list_cb(rs_request_id_t, const rs_result_info_t*, const rs_cloud_list_result_t*, void*) {}
void dummy_cloud_transfer_cb(rs_request_id_t, const rs_result_info_t*, const rs_cloud_transfer_result_t*, void*) {}

} // namespace

// ============================================================================
// 1. C ABI Types, Struct Headers, Error Strings & Nullability Validation
// ============================================================================

TEST_CASE("C ABI fixed-width typedefs, struct sizes, version & error strings") {
    CHECK(sizeof(rs_request_id_t) == 8);
    CHECK(sizeof(rs_steam_id_t) == 8);
    CHECK(sizeof(rs_app_id_t) == 4);
    CHECK(sizeof(rs_struct_header_t) == 8);
    CHECK(sizeof(rs_error_t) == 4);
    CHECK(sizeof(rs_failure_reason_t) == 4);
    CHECK(sizeof(rs_result_info_t) == 80);
    CHECK(sizeof(rs_connection_state_t) == 4);
    CHECK(sizeof(rs_conn_result_context_t) == 4);
    CHECK(sizeof(rs_auth_method_t) == 4);
    CHECK(sizeof(rs_guard_method_t) == 4);
    CHECK(sizeof(rs_persona_state_t) == 4);
    CHECK(sizeof(rs_friend_relationship_t) == 4);
    CHECK(sizeof(rs_friend_action_t) == 4);
    CHECK(sizeof(rs_privacy_level_t) == 4);
    CHECK(sizeof(rs_chat_msg_state_t) == 4);
    CHECK(sizeof(rs_invite_kind_t) == 4);
    CHECK(sizeof(rs_platform_t) == 4);
    CHECK(sizeof(rs_arch_t) == 4);
    CHECK(sizeof(rs_library_kind_t) == 4);
    CHECK(sizeof(rs_transport_mode_t) == 4);
    CHECK(sizeof(rs_log_level_t) == 4);
    CHECK(sizeof(rs_playing_session_t) == 8);
    CHECK(sizeof(rs_event_kind_t) == 4);

    CHECK(rs_abi_version() == RS_ABI_VERSION);
    CHECK(RS_ABI_VERSION_MAJOR_OF(rs_abi_version()) == RS_ABI_VERSION_MAJOR);
    CHECK(RS_ABI_VERSION_MINOR_OF(rs_abi_version()) == RS_ABI_VERSION_MINOR);
    CHECK(RS_ABI_VERSION_PATCH_OF(rs_abi_version()) == RS_ABI_VERSION_PATCH);
    CHECK(std::string_view(rs_version_string()) == RS_VERSION_STRING);

    const std::pair<rs_error_t, const char*> expected_errors[] = {
        {RS_OK, "ok"},
        {RS_ERR_INVALID_ARG, "invalid_arg"},
        {RS_ERR_ABI_MISMATCH, "abi_mismatch"},
        {RS_ERR_NOT_INITIALIZED, "not_initialized"},
        {RS_ERR_BUSY, "busy"},
        {RS_ERR_CANCELLED, "cancelled"},
        {RS_ERR_TIMEOUT, "timeout"},
        {RS_ERR_NETWORK, "network"},
        {RS_ERR_DISCONNECTED, "disconnected"},
        {RS_ERR_NOT_ONLINE, "not_online"},
        {RS_ERR_RATE_LIMITED, "rate_limited"},
        {RS_ERR_AUTH_REQUIRED, "auth_required"},
        {RS_ERR_AUTH_FAILED, "auth_failed"},
        {RS_ERR_INVALID_GUARD_CODE, "invalid_guard_code"},
        {RS_ERR_CREDENTIALS_REJECTED, "credentials_rejected"},
        {RS_ERR_REMOTE_KICK, "remote_kick"},
        {RS_ERR_NOT_AUTHORIZED, "not_authorized"},
        {RS_ERR_ACCOUNT_MISMATCH, "account_mismatch"},
        {RS_ERR_PROFILE_ISOLATION, "profile_isolation"},
        {RS_ERR_PROTOCOL, "protocol"},
        {RS_ERR_CLOUD_CONFLICT, "cloud_conflict"},
        {RS_ERR_CLOUD_VERSION_CHANGED, "cloud_version_changed"},
        {RS_ERR_CLOUD_INTEGRITY, "cloud_integrity"},
        {RS_ERR_CLOUD_TOO_LARGE, "cloud_too_large"},
        {RS_ERR_IO, "io"},
        {RS_ERR_INTERNAL, "internal"},
        {RS_ERR_NOT_IMPLEMENTED, "not_implemented"},
        {RS_ERR_NOT_FOUND, "not_found"},
        {RS_ERR_ALREADY_EXISTS, "already_exists"},
        {RS_ERR_NOT_A_FRIEND, "not_a_friend"},
        {RS_ERR_REQUEST_NO_LONGER_PENDING, "request_no_longer_pending"},
        {RS_ERR_INVITE_EXPIRED, "invite_expired"},
        {RS_ERR_GAME_JOIN_NOT_PUBLISHED, "game_join_not_published"},
        {RS_ERR_ACHIEVEMENT_SCHEMA_CHANGED, "achievement_schema_changed"},
        {RS_ERR_CHAT_SEND_REJECTED, "chat_send_rejected"},
        {static_cast<rs_error_t>(-9999), "unknown_error"},
    };
    for (const auto& [code, text] : expected_errors) {
        CHECK(std::string_view(rs_error_string(code)) == text);
    }

    // Null-safe explicit destructors
    rs_string_free(nullptr);
    rs_session_snapshot_free(nullptr);
    rs_friends_snapshot_free(nullptr);
    rs_library_snapshot_free(nullptr);
    rs_catalog_details_free(nullptr);
    rs_install_plan_free(nullptr);
    rs_chat_history_free(nullptr);
    rs_achievements_page_free(nullptr);
    rs_cloud_list_result_free(nullptr);
    rs_session_destroy(nullptr);
    rs_runtime_destroy(nullptr);
}

TEST_CASE("C ABI rs_struct_header_t validation, nullability & Phase 3-4 stubs") {
#if defined(__clang__)
#  pragma clang diagnostic push
#  pragma clang diagnostic ignored "-Wnonnull"
#endif
    rs_runtime_t rt = nullptr;
    rs_runtime_config_t bad_rt_cfg{};
    bad_rt_cfg.header = RS_STRUCT_HEADER_INIT(rs_runtime_config_t);

    // Null output pointer / null config
    CHECK(rs_runtime_create(&bad_rt_cfg, nullptr) == RS_ERR_INVALID_ARG);
    CHECK(rs_runtime_create(nullptr, &rt) == RS_ERR_INVALID_ARG);
    CHECK(rt == nullptr);

    // Undersized struct_size -> RS_ERR_ABI_MISMATCH
    bad_rt_cfg.header.struct_size = 4;
    CHECK(rs_runtime_create(&bad_rt_cfg, &rt) == RS_ERR_ABI_MISMATCH);
    CHECK(rt == nullptr);

    // Major ABI version mismatch -> RS_ERR_ABI_MISMATCH
    bad_rt_cfg.header = RS_STRUCT_HEADER_INIT(rs_runtime_config_t);
    bad_rt_cfg.header.abi_version = RS_ABI_VERSION_PACK(RS_ABI_VERSION_MAJOR + 1u, 0u, 0u);
    CHECK(rs_runtime_create(&bad_rt_cfg, &rt) == RS_ERR_ABI_MISMATCH);

    // IPC runtime creation succeeds; session creation validates socket path and HMAC secret
    bad_rt_cfg.header = RS_STRUCT_HEADER_INIT(rs_runtime_config_t);
    bad_rt_cfg.transport_mode = RS_TRANSPORT_IPC;
    REQUIRE(rs_runtime_create(&bad_rt_cfg, &rt) == RS_OK);
    REQUIRE(rt != nullptr);
    {
        rs_session_t ipc_sess = nullptr;
        rs_session_config_t ipc_scfg{};
        ipc_scfg.header = RS_STRUCT_HEADER_INIT(rs_session_config_t);
        ipc_scfg.profile_uuid[0] = 0xAA;
        ipc_scfg.generation_uuid[0] = 0xBB;
        CHECK(rs_session_create(rt, &ipc_scfg, nullptr, nullptr, &ipc_sess) == RS_ERR_INVALID_ARG);
        ipc_scfg.ipc_socket_path = "/tmp/nonexistent-readysteam-test.sock";
        CHECK(rs_session_create(rt, &ipc_scfg, nullptr, nullptr, &ipc_sess) == RS_ERR_AUTH_REQUIRED);
        std::array<uint8_t, 32> short_sec{};
        CHECK(rs_session_create_ipc(rt, &ipc_scfg, short_sec.data(), 16, nullptr, nullptr, &ipc_sess) == RS_ERR_INVALID_ARG);
        CHECK(rs_session_create_ipc(rt, &ipc_scfg, short_sec.data(), 32, nullptr, nullptr, &ipc_sess) == RS_ERR_NETWORK);
        rs_runtime_destroy(rt);
        rt = nullptr;
    }

    bad_rt_cfg.transport_mode = 99;
    CHECK(rs_runtime_create(&bad_rt_cfg, &rt) == RS_ERR_INVALID_ARG);

    bad_rt_cfg.transport_mode = RS_TRANSPORT_DIRECT;
    bad_rt_cfg.log_level = 99;
    CHECK(rs_runtime_create(&bad_rt_cfg, &rt) == RS_ERR_INVALID_ARG);

    // Valid runtime creation
    rs_runtime_config_t rt_cfg{};
    rt_cfg.header = RS_STRUCT_HEADER_INIT(rs_runtime_config_t);
    rt_cfg.transport_mode = RS_TRANSPORT_DIRECT;
    rt_cfg.log_level = RS_LOG_WARN;
    REQUIRE(rs_runtime_create(&rt_cfg, &rt) == RS_OK);
    REQUIRE(rt != nullptr);

    // rs_session_create validation
    rs_session_t sess = nullptr;
    rs_session_config_t sess_cfg{};
    sess_cfg.header = RS_STRUCT_HEADER_INIT(rs_session_config_t);
    sess_cfg.profile_uuid[0] = 1;
    sess_cfg.generation_uuid[0] = 1;

    CHECK(rs_session_create(rt, &sess_cfg, nullptr, nullptr, nullptr) == RS_ERR_INVALID_ARG);
    CHECK(rs_session_create(nullptr, &sess_cfg, nullptr, nullptr, &sess) == RS_ERR_NOT_INITIALIZED);
    CHECK(rs_session_create(rt, nullptr, nullptr, nullptr, &sess) == RS_ERR_INVALID_ARG);

    sess_cfg.header.struct_size = 8;
    CHECK(rs_session_create(rt, &sess_cfg, nullptr, nullptr, &sess) == RS_ERR_ABI_MISMATCH);

    sess_cfg.header = RS_STRUCT_HEADER_INIT(rs_session_config_t);
    sess_cfg.header.abi_version = RS_ABI_VERSION_PACK(2, 0, 0);
    CHECK(rs_session_create(rt, &sess_cfg, nullptr, nullptr, &sess) == RS_ERR_ABI_MISMATCH);

    sess_cfg.header = RS_STRUCT_HEADER_INIT(rs_session_config_t);
    REQUIRE(rs_session_create(rt, &sess_cfg, nullptr, nullptr, &sess) == RS_OK);
    REQUIRE(sess != nullptr);

    rs_request_id_t req_id = 42;

    // Invalid arg / ABI mismatch checks on Phase 1-2 entrypoints
    rs_auth_credentials_request_t cred_req{};
    cred_req.header = RS_STRUCT_HEADER_INIT(rs_auth_credentials_request_t);
    cred_req.username = "";
    cred_req.password = "pw";
    CHECK(rs_auth_begin_credentials(sess, &cred_req, &req_id, dummy_auth_cb, nullptr) == RS_ERR_INVALID_ARG);
    CHECK(req_id == RS_REQUEST_ID_INVALID);

    cred_req.username = "alice";
    cred_req.password = "";
    CHECK(rs_auth_begin_credentials(sess, &cred_req, &req_id, dummy_auth_cb, nullptr) == RS_ERR_INVALID_ARG);

    cred_req.header.struct_size = 4;
    CHECK(rs_auth_begin_credentials(sess, &cred_req, &req_id, dummy_auth_cb, nullptr) == RS_ERR_ABI_MISMATCH);

    rs_connect_request_t conn_req{};
    conn_req.header = RS_STRUCT_HEADER_INIT(rs_connect_request_t);
    conn_req.username = "";
    conn_req.refresh_token = "tok";
    CHECK(rs_session_connect(sess, &conn_req, &req_id, dummy_connect_cb, nullptr) == RS_ERR_INVALID_ARG);

    conn_req.username = "alice";
    conn_req.refresh_token = "";
    CHECK(rs_session_connect(sess, &conn_req, &req_id, dummy_connect_cb, nullptr) == RS_ERR_INVALID_ARG);

    CHECK(rs_auth_select_guard_method(sess, "", RS_GUARD_DEVICE_CODE) == RS_ERR_INVALID_ARG);
    CHECK(rs_auth_select_guard_method(sess, "chal", UINT32_MAX) == RS_ERR_INVALID_ARG);
    CHECK(rs_auth_select_guard_method(sess, "chal", RS_GUARD_EMAIL_CODE) == RS_ERR_AUTH_REQUIRED);
    CHECK(rs_auth_select_guard_method(sess, "chal", RS_GUARD_DEVICE_CONFIRMATION) == RS_ERR_AUTH_REQUIRED);

    rs_auth_guard_request_t guard_req{};
    guard_req.header = RS_STRUCT_HEADER_INIT(rs_auth_guard_request_t);
    guard_req.challenge_id = "chal";
    guard_req.code = "12345";
    CHECK(rs_auth_submit_guard_code(sess, &guard_req, &req_id, dummy_status_cb, nullptr) == RS_ERR_AUTH_REQUIRED);

    guard_req.code = "bad-code!";
    CHECK(rs_auth_submit_guard_code(sess, &guard_req, &req_id, dummy_status_cb, nullptr) == RS_ERR_INVALID_ARG);

    CHECK(rs_request_cancel(sess, RS_REQUEST_ID_INVALID) == RS_ERR_INVALID_ARG);
    CHECK(rs_session_get_snapshot(sess, nullptr) == RS_ERR_INVALID_ARG);
    CHECK(rs_social_set_presence(sess, 999, &req_id, dummy_status_cb, nullptr) == RS_ERR_INVALID_ARG);

    rs_friends_fetch_request_t friends_req{};
    friends_req.header = RS_STRUCT_HEADER_INIT(rs_friends_fetch_request_t);
    friends_req.limit = RS_MAX_FRIENDS_ITEMS + 1;
    CHECK(rs_friends_fetch(sess, &friends_req, &req_id, dummy_friends_cb, nullptr) == RS_ERR_INVALID_ARG);

    // Phase 3-4 wired offline & validation checks -> RS_ERR_NOT_ONLINE / RS_ERR_INVALID_ARG
    rs_catalog_details_request_t cat_req{};
    cat_req.header = RS_STRUCT_HEADER_INIT(rs_catalog_details_request_t);
    cat_req.app_id = 440;
    CHECK(rs_catalog_fetch_details(sess, &cat_req, &req_id, dummy_catalog_cb, nullptr) == RS_ERR_NOT_ONLINE);
    cat_req.app_id = RS_APP_ID_INVALID;
    CHECK(rs_catalog_fetch_details(sess, &cat_req, &req_id, dummy_catalog_cb, nullptr) == RS_ERR_INVALID_ARG);

    rs_game_auth_request_t ga_req{};
    ga_req.header = RS_STRUCT_HEADER_INIT(rs_game_auth_request_t);
    ga_req.app_id = 440;
    CHECK(rs_licensing_authorize_game(sess, &ga_req, &req_id, dummy_game_auth_cb, nullptr) == RS_ERR_NOT_ONLINE);

    rs_install_plan_request_t ip_req{};
    ip_req.header = RS_STRUCT_HEADER_INIT(rs_install_plan_request_t);
    ip_req.app_id = 440;
    CHECK(rs_content_get_install_size_overview(sess, &ip_req, &req_id, dummy_install_plan_cb, nullptr) == RS_ERR_INVALID_ARG);
    CHECK(rs_content_build_install_plan(sess, &ip_req, true, &req_id, dummy_install_plan_cb, nullptr) == RS_ERR_INVALID_ARG);
    ip_req.platform = RS_PLATFORM_WINDOWS;
    CHECK(rs_content_get_install_size_overview(sess, &ip_req, &req_id, dummy_install_plan_cb, nullptr) == RS_ERR_NOT_ONLINE);
    CHECK(rs_content_build_install_plan(sess, &ip_req, true, &req_id, dummy_install_plan_cb, nullptr) == RS_ERR_NOT_ONLINE);

    CHECK(rs_social_set_persona_name(sess, "Ready", &req_id, dummy_social_mutation_cb, nullptr) == RS_ERR_NOT_ONLINE);
    CHECK(rs_social_set_persona_name(sess, "", &req_id, dummy_social_mutation_cb, nullptr) == RS_ERR_INVALID_ARG);
    CHECK(rs_social_friend_action(sess, RS_FRIEND_ACTION_ADD, 76561198000000001ULL, &req_id, dummy_social_mutation_cb, nullptr) == RS_ERR_NOT_ONLINE);
    CHECK(rs_social_friend_action(sess, 99, 76561198000000001ULL, &req_id, dummy_social_mutation_cb, nullptr) == RS_ERR_INVALID_ARG);
    CHECK(rs_social_get_privacy(sess, &req_id, dummy_privacy_cb, nullptr) == RS_ERR_NOT_ONLINE);
    CHECK(rs_social_get_presence(sess, &req_id, dummy_presence_cb, nullptr) == RS_ERR_NOT_ONLINE);
    CHECK(rs_social_chat_history(sess, 76561198000000001ULL, &req_id, dummy_chat_history_cb, nullptr) == RS_ERR_NOT_ONLINE);

    rs_chat_send_request_t chat_req{};
    chat_req.header = RS_STRUCT_HEADER_INIT(rs_chat_send_request_t);
    chat_req.peer_steam_id = 76561198000000001ULL;
    chat_req.message_uuid = "uuid-1";
    chat_req.text = "hello";
    CHECK(rs_social_chat_send(sess, &chat_req, &req_id, dummy_chat_send_cb, nullptr) == RS_ERR_INVALID_ARG);
    chat_req.message_uuid = "12345678-1234-4234-8234-1234567890ab";
    CHECK(rs_social_chat_send(sess, &chat_req, &req_id, dummy_chat_send_cb, nullptr) == RS_ERR_NOT_ONLINE);

    CHECK(rs_social_request_rich_presence(sess, 76561198000000001ULL, &req_id, dummy_status_cb, nullptr) == RS_ERR_NOT_ONLINE);
    CHECK(rs_social_get_game_join_state(sess, 440, &req_id, dummy_join_state_cb, nullptr) == RS_ERR_NOT_ONLINE);
    CHECK(rs_social_invite_to_game(sess, 76561198000000001ULL, 440, &req_id, dummy_status_cb, nullptr) == RS_ERR_NOT_ONLINE);
    CHECK(rs_social_prepare_join(sess, "inv-1", &req_id, dummy_prepare_join_cb, nullptr) == RS_ERR_NOT_ONLINE);
    CHECK(rs_social_dismiss_invite(sess, "inv-1", &req_id, dummy_status_cb, nullptr) == RS_ERR_NOT_ONLINE);

    rs_achievements_request_t ach_req{};
    ach_req.header = RS_STRUCT_HEADER_INIT(rs_achievements_request_t);
    ach_req.app_id = 440;
    CHECK(rs_achievements_fetch(sess, &ach_req, &req_id, dummy_achievements_cb, nullptr) == RS_ERR_NOT_ONLINE);

    rs_cloud_list_request_t cl_req{};
    cl_req.header = RS_STRUCT_HEADER_INIT(rs_cloud_list_request_t);
    cl_req.app_id = 440;
    CHECK(rs_cloud_list(sess, &cl_req, &req_id, dummy_cloud_list_cb, nullptr) == RS_ERR_NOT_ONLINE);

    rs_cloud_download_request_t cd_req{};
    cd_req.header = RS_STRUCT_HEADER_INIT(rs_cloud_download_request_t);
    cd_req.app_id = 440;
    cd_req.name = "save.dat";
    cd_req.expected_sha1_hex = "da39a3ee5e6b4b0d3255bfef95601890afd80709";
    cd_req.destination_path = "/tmp/save.dat";
    CHECK(rs_cloud_download(sess, &cd_req, &req_id, dummy_cloud_transfer_cb, nullptr) == RS_ERR_NOT_ONLINE);

    rs_cloud_upload_request_t cu_req{};
    cu_req.header = RS_STRUCT_HEADER_INIT(rs_cloud_upload_request_t);
    cu_req.app_id = 440;
    cu_req.name = "save.dat";
    cu_req.source_path = "/tmp/save.dat";
    cu_req.backup_path = "/tmp/save.bak";
    CHECK(rs_cloud_upload(sess, &cu_req, &req_id, dummy_cloud_transfer_cb, nullptr) == RS_ERR_NOT_ONLINE);
    cu_req.expected_remote_sha1_hex = "bad";
    CHECK(rs_cloud_upload(sess, &cu_req, &req_id, dummy_cloud_transfer_cb, nullptr) == RS_ERR_INVALID_ARG);

    rs_session_destroy(sess);
    rs_runtime_destroy(rt);
#if defined(__clang__)
#  pragma clang diagnostic pop
#endif
}

// ============================================================================
// 2. Core/Crypto
// ============================================================================

TEST_CASE("Core/Crypto SecretBuffer lifecycle & zeroization") {
    using readysteam::core::SecretBuffer;

    SecretBuffer empty_buf;
    CHECK(empty_buf.empty());
    CHECK(empty_buf.size() == 0);

    SecretBuffer sized(16);
    CHECK(sized.size() == 16);
    for (uint8_t b : sized.span()) {
        CHECK(b == 0);
    }

    SecretBuffer secret("super-secret-password");
    CHECK(secret.size() == 21);
    CHECK(secret.as_string_view() == "super-secret-password");

    // Copy & move semantics
    SecretBuffer copied(secret);
    CHECK(copied.as_string_view() == "super-secret-password");

    SecretBuffer moved(std::move(copied));
    CHECK(moved.as_string_view() == "super-secret-password");
    CHECK(copied.empty());

    SecretBuffer assigned;
    assigned = moved;
    CHECK(assigned.as_string_view() == "super-secret-password");
    assigned.assign(std::span<const uint8_t>(reinterpret_cast<const uint8_t*>("abc"), 3));
    CHECK(assigned.size() == 3);
    CHECK(assigned.as_string_view() == "abc");

    // Shrink and re-grow verifies tail was cleansed rather than retaining stale secret bytes
    secret.resize(5);
    CHECK(secret.as_string_view() == "super");
    secret.resize(21);
    for (size_t i = 5; i < 21; ++i) {
        CHECK(secret.data()[i] == 0);
    }

    // Verify clear() cleanses backing capacity before dropping size
    const uint8_t* const ptr_before_clear = moved.data();
    const size_t cap_seen = moved.size();
    REQUIRE(ptr_before_clear != nullptr);
    REQUIRE(cap_seen == 21);
    moved.clear();
    CHECK(moved.empty());
    CHECK(moved.size() == 0);
    moved.resize(cap_seen);
    for (size_t i = 0; i < cap_seen; ++i) {
        CHECK(moved.data()[i] == 0);
    }
    moved.clear();
    CHECK(moved.empty());
}

TEST_CASE("Core/Crypto hashes, HMAC, constant_time_equal, base64, random_bytes") {
    namespace crypto = readysteam::core;

    std::array<uint8_t, 32> rnd{};
    REQUIRE(crypto::random_bytes(rnd));
    bool any_nonzero = false;
    for (uint8_t b : rnd) {
        if (b != 0) any_nonzero = true;
    }
    CHECK(any_nonzero);
    CHECK(crypto::random_bytes(std::span<uint8_t>{}));

    // SHA-1("") and SHA-1("abc")
    std::array<uint8_t, 20> sha1_out{};
    REQUIRE(crypto::sha1({}, sha1_out));
    CHECK(crypto::hex_encode(sha1_out) == "da39a3ee5e6b4b0d3255bfef95601890afd80709");

    const uint8_t abc[] = {'a', 'b', 'c'};
    REQUIRE(crypto::sha1(abc, sha1_out));
    CHECK(crypto::hex_encode(sha1_out) == "a9993e364706816aba3e25717850c26c9cd0d89d");

    // SHA-256("") and SHA-256("abc")
    std::array<uint8_t, 32> sha256_out{};
    REQUIRE(crypto::sha256({}, sha256_out));
    CHECK(crypto::hex_encode(sha256_out) == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");

    REQUIRE(crypto::sha256(abc, sha256_out));
    CHECK(crypto::hex_encode(sha256_out) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");

    // RFC 4231 Test Case 1 HMAC-SHA256
    std::array<uint8_t, 20> hmac_key{};
    hmac_key.fill(0x0b);
    const std::string_view hi_there = "Hi There";
    std::array<uint8_t, 32> mac{};
    REQUIRE(crypto::hmac_sha256(
        hmac_key,
        std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(hi_there.data()), hi_there.size()),
        mac));
    CHECK(crypto::hex_encode(mac) == "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7");

    // constant_time_equal
    const uint8_t a1[] = {1, 2, 3, 4};
    const uint8_t a2[] = {1, 2, 3, 4};
    const uint8_t b1[] = {1, 2, 3, 5};
    const uint8_t c1[] = {1, 2, 3};
    CHECK(crypto::constant_time_equal({}, {}));
    CHECK(crypto::constant_time_equal(a1, a2));
    CHECK_FALSE(crypto::constant_time_equal(a1, b1));
    CHECK_FALSE(crypto::constant_time_equal(a1, c1));

    // RFC 4648 Base64 vectors
    const std::pair<std::string_view, std::string_view> b64_cases[] = {
        {"", ""},
        {"f", "Zg=="},
        {"fo", "Zm8="},
        {"foo", "Zm9v"},
        {"foob", "Zm9vYg=="},
        {"fooba", "Zm9vYmE="},
        {"foobar", "Zm9vYmFy"},
    };
    for (const auto& [plain, enc] : b64_cases) {
        std::span<const uint8_t> sp(reinterpret_cast<const uint8_t*>(plain.data()), plain.size());
        CHECK(crypto::base64_encode(sp) == enc);
        std::vector<uint8_t> decoded;
        REQUIRE(crypto::base64_decode(enc, decoded));
        CHECK(std::string_view(reinterpret_cast<const char*>(decoded.data()), decoded.size()) == plain);
    }

    // Whitespace stripping in base64_decode & invalid input rejection
    std::vector<uint8_t> decoded;
    REQUIRE(crypto::base64_decode("Zm9v\n YmFy\r\n", decoded));
    CHECK(std::string_view(reinterpret_cast<const char*>(decoded.data()), decoded.size()) == "foobar");
    CHECK_FALSE(crypto::base64_decode("abc", decoded));
    CHECK_FALSE(crypto::base64_decode("   ", decoded));
    CHECK_FALSE(crypto::base64_decode("!!!!", decoded));
}

TEST_CASE("Core/Crypto AES-256-CBC, AES-256-ECB & RSA PKCS#1 encryption") {
    namespace crypto = readysteam::core;

    std::array<uint8_t, 32> key{};
    std::array<uint8_t, 16> iv{};
    for (size_t i = 0; i < key.size(); ++i) key[i] = static_cast<uint8_t>(i + 1);
    for (size_t i = 0; i < iv.size(); ++i) iv[i] = static_cast<uint8_t>(0xA0 + i);

    const std::string_view msg = "ReadySteam AES-256 test payload 1234567890!";
    const std::span<const uint8_t> plain_sp(reinterpret_cast<const uint8_t*>(msg.data()), msg.size());

    // CBC with PKCS7 padding
    const auto cbc_cipher = aes_256_encrypt_for_test(EVP_aes_256_cbc(), key, iv.data(), plain_sp, true);
    std::vector<uint8_t> plain_out;
    REQUIRE(crypto::aes_256_cbc_decrypt(key, iv, cbc_cipher, true, plain_out));
    CHECK(std::string_view(reinterpret_cast<const char*>(plain_out.data()), plain_out.size()) == msg);

    // Wrong key fails PKCS7 padding check (or corrupts plaintext)
    auto bad_key = key;
    bad_key[0] ^= 0xFFu;
    CHECK_FALSE(crypto::aes_256_cbc_decrypt(bad_key, iv, cbc_cipher, true, plain_out));

    // Empty or non-block-aligned ciphertext rejected
    CHECK_FALSE(crypto::aes_256_cbc_decrypt(key, iv, {}, true, plain_out));
    const uint8_t short_buf[15]{};
    CHECK_FALSE(crypto::aes_256_cbc_decrypt(key, iv, short_buf, true, plain_out));

    // ECB without padding (exact 32 bytes)
    const std::array<uint8_t, 32> exact_block = {
        0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,
        0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f,
        0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27,
        0x28, 0x29, 0x2a, 0x2b, 0x2c, 0x2d, 0x2e, 0x2f,
    };
    const auto ecb_cipher = aes_256_encrypt_for_test(EVP_aes_256_ecb(), key, nullptr, exact_block, false);
    REQUIRE(crypto::aes_256_ecb_decrypt(key, ecb_cipher, false, plain_out));
    REQUIRE(plain_out.size() == exact_block.size());
    CHECK(std::memcmp(plain_out.data(), exact_block.data(), exact_block.size()) == 0);

    // Generate ephemeral 2048-bit RSA keypair via OpenSSL EVP
    EVP_PKEY* pkey = EVP_RSA_gen(2048);
    REQUIRE(pkey != nullptr);

    BIGNUM* bn_n = nullptr;
    BIGNUM* bn_e = nullptr;
    REQUIRE(EVP_PKEY_get_bn_param(pkey, "n", &bn_n) == 1);
    REQUIRE(EVP_PKEY_get_bn_param(pkey, "e", &bn_e) == 1);
    char* hex_n = BN_bn2hex(bn_n);
    char* hex_e = BN_bn2hex(bn_e);
    REQUIRE(hex_n != nullptr);
    REQUIRE(hex_e != nullptr);

    const std::string_view rsa_secret = "MySteamPassword!42";
    std::vector<uint8_t> rsa_cipher;
    REQUIRE(crypto::rsa_encrypt_pkcs1(
        hex_n,
        hex_e,
        std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(rsa_secret.data()), rsa_secret.size()),
        rsa_cipher));
    CHECK(rsa_cipher.size() == 256);

    // Decrypt using OpenSSL private key
    EVP_PKEY_CTX* dec_ctx = EVP_PKEY_CTX_new(pkey, nullptr);
    REQUIRE(dec_ctx != nullptr);
    REQUIRE(EVP_PKEY_decrypt_init(dec_ctx) == 1);
    REQUIRE(EVP_PKEY_CTX_set_rsa_padding(dec_ctx, RSA_PKCS1_PADDING) == 1);
    size_t dec_len = 0;
    REQUIRE(EVP_PKEY_decrypt(dec_ctx, nullptr, &dec_len, rsa_cipher.data(), rsa_cipher.size()) == 1);
    std::vector<uint8_t> rsa_plain(dec_len);
    REQUIRE(EVP_PKEY_decrypt(dec_ctx, rsa_plain.data(), &dec_len, rsa_cipher.data(), rsa_cipher.size()) == 1);
    rsa_plain.resize(dec_len);
    CHECK(std::string_view(reinterpret_cast<const char*>(rsa_plain.data()), rsa_plain.size()) == rsa_secret);

    // Invalid modulus/exponent rejected
    CHECK_FALSE(crypto::rsa_encrypt_pkcs1("", hex_e, rsa_plain, rsa_cipher));
    CHECK_FALSE(crypto::rsa_encrypt_pkcs1(hex_n, "", rsa_plain, rsa_cipher));
    CHECK_FALSE(crypto::rsa_encrypt_pkcs1("ZZZZ", hex_e, rsa_plain, rsa_cipher));

    EVP_PKEY_CTX_free(dec_ctx);
    OPENSSL_free(hex_n);
    OPENSSL_free(hex_e);
    BN_free(bn_n);
    BN_free(bn_e);
    EVP_PKEY_free(pkey);
}

// ============================================================================
// 3. Core/ErrorMapping, Core/Logging & Core/StringUtils
// ============================================================================

TEST_CASE("Core/ErrorMapping, Core/Logging redaction & Core/StringUtils") {
    using namespace readysteam::core;

    // ErrorMapping
    CHECK(std::string_view(eresult_name(EResult::OK)) == "OK");
    CHECK(std::string_view(eresult_name(EResult::RateLimitExceeded)) == "RateLimitExceeded");
    CHECK(std::string_view(eresult_name(static_cast<EResult>(9999))) == "Unknown");

    CHECK(map_eresult_to_rs_error(EResult::OK) == RS_OK);
    CHECK(map_eresult_to_rs_error(EResult::InvalidPassword) == RS_ERR_CREDENTIALS_REJECTED);
    CHECK(map_eresult_to_rs_error(EResult::TwoFactorCodeMismatch) == RS_ERR_INVALID_GUARD_CODE);
    CHECK(map_eresult_to_rs_error(EResult::RateLimitExceeded) == RS_ERR_RATE_LIMITED);
    CHECK(map_eresult_to_rs_error(EResult::LoggedInElsewhere) == RS_ERR_REMOTE_KICK);
    CHECK(map_eresult_to_rs_error(EResult::NotLoggedOn) == RS_ERR_NOT_ONLINE);
    CHECK(map_eresult_to_rs_error(EResult::TryAnotherCM) == RS_ERR_NETWORK);
    CHECK(map_eresult_to_rs_error(EResult::AccessDenied) == RS_ERR_NOT_AUTHORIZED);
    CHECK(map_eresult_to_rs_error(EResult::ParseFailure) == RS_ERR_PROTOCOL);

    CHECK(map_ownership_eresult(EResult::OK) == RS_ERR_PROTOCOL);
    CHECK(map_ownership_eresult(EResult::NotLoggedOn) == RS_ERR_AUTH_REQUIRED);
    CHECK(map_ownership_eresult(EResult::Timeout) == RS_ERR_TIMEOUT);

    CHECK(eresult_invalidates_credentials(EResult::Expired));
    CHECK(eresult_invalidates_credentials(EResult::Revoked));
    CHECK_FALSE(eresult_invalidates_credentials(EResult::TryAnotherCM));

    CHECK(eresult_is_remote_kick(EResult::LoggedInElsewhere));
    CHECK(eresult_is_remote_kick(EResult::LogonSessionReplaced));
    CHECK_FALSE(eresult_is_remote_kick(EResult::Timeout));

    CHECK(eresult_is_startup_transient(EResult::TryAnotherCM));
    CHECK(eresult_is_startup_transient(EResult::ServiceUnavailable));
    CHECK_FALSE(eresult_is_startup_transient(EResult::InvalidPassword));

    CHECK(std::string_view(logoff_reason_code(EResult::Expired, false)) == "session_expired");
    CHECK(std::string_view(logoff_reason_code(EResult::InvalidPassword, true)) == "invalid_password");
    CHECK(std::string_view(logoff_reason_code(EResult::LoggedInElsewhere, false)) == "logged_in_elsewhere");

    const auto ok_info = make_ok_result_info();
    CHECK(ok_info.error == RS_OK);
    CHECK(ok_info.steam_eresult == 1u);

    const auto rate_info = make_result_info(RS_ERR_RATE_LIMITED, 84, RS_FAIL_REASON_UM_RESULT, 30, "throttled");
    CHECK(rate_info.error == RS_ERR_RATE_LIMITED);
    CHECK(rate_info.steam_eresult == 84u);
    CHECK(rate_info.reason_enum == RS_FAIL_REASON_UM_RESULT);
    CHECK(rate_info.retry_after_sec == 30u);
    CHECK(std::string_view(rate_info.detail_code) == "throttled");

    // Logging redaction
    CHECK(Logger::redact_url("https://user:supersecret@api.steampowered.com/ISteam/Get?key=MYSECRETKEY#frag") ==
          "https://[REDACTED]@api.steampowered.com/ISteam/Get?[REDACTED]");
    CHECK(Logger::redact_url("wss://cmp1-sea1.steamserver.net:443/cmsocket/") ==
          "wss://cmp1-sea1.steamserver.net:443/cmsocket/");

    const std::string raw_msg =
        "Auth fail url=https://u:p@s.team/a?token=TOPSECRET "
        "jwt=eyJhbGciOiJIUzI1NiJ9.eyJzdWIiOiIxMjM0NSJ9.signaturepart12345 "
        "refresh_token=RT_SECRET_123 \"password\":\"Hunter2!\" "
        "depot_key: DEADBEEF ticket=TKT123 rdyauth1=COOKIE99\nline2";
    const std::string redacted = Logger::redact_message(raw_msg);
    CHECK(redacted.find("supersecret") == std::string::npos);
    CHECK(redacted.find("TOPSECRET") == std::string::npos);
    CHECK(redacted.find("eyJhbGciOiJIUzI1NiJ9") == std::string::npos);
    CHECK(redacted.find("RT_SECRET_123") == std::string::npos);
    CHECK(redacted.find("Hunter2!") == std::string::npos);
    CHECK(redacted.find("DEADBEEF") == std::string::npos);
    CHECK(redacted.find("TKT123") == std::string::npos);
    CHECK(redacted.find("COOKIE99") == std::string::npos);
    CHECK(redacted.find('\n') == std::string::npos);
    CHECK(redacted.find("[REDACTED_JWT]") != std::string::npos);
    CHECK(redacted.find("[REDACTED]") != std::string::npos);

    // Logger callback filtering and redaction
    struct LogCapture {
        rs_log_level_t last_level{RS_LOG_NONE};
        std::string last_sub;
        std::string last_msg;
        int count{0};
    } cap;

    Logger logger;
    logger.configure(
        RS_LOG_WARN,
        [](rs_log_level_t lvl, const char* sub, const char* msg, void* ud) {
            auto* c = static_cast<LogCapture*>(ud);
            c->last_level = lvl;
            c->last_sub = sub;
            c->last_msg = msg;
            ++c->count;
        },
        &cap);
    logger.info("Test", "should be filtered");
    CHECK(cap.count == 0);
    logger.warn("Sub\n1", "password=SecretValue");
    CHECK(cap.count == 1);
    CHECK(cap.last_level == RS_LOG_WARN);
    CHECK(cap.last_sub == "Sub_1");
    CHECK(cap.last_msg.find("SecretValue") == std::string::npos);

    // StringUtils
    char small[4]{};
    copy_bounded(small, "abcdef");
    CHECK(std::string_view(small) == "abc");

    const uint8_t bytes[] = {0x00, 0x0f, 0xab, 0xff};
    CHECK(hex_encode(bytes, false) == "000fabff");
    CHECK(hex_encode(bytes, true) == "000FABFF");
    std::vector<uint8_t> hex_out;
    REQUIRE(hex_decode("000fABff", hex_out));
    REQUIRE(hex_out.size() == 4);
    CHECK(std::memcmp(hex_out.data(), bytes, 4) == 0);
    CHECK_FALSE(hex_decode("abc", hex_out));
    CHECK_FALSE(hex_decode("zz", hex_out));

    const std::array<uint8_t, 16> uuid = {
        0x12, 0x34, 0x56, 0x78, 0x9a, 0xbc, 0x4d, 0xef,
        0x80, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77
    };
    const std::string uuid_str = format_uuid(uuid);
    CHECK(uuid_str == "12345678-9abc-4def-8011-223344556677");
    std::array<uint8_t, 16> parsed_uuid{};
    REQUIRE(parse_uuid(uuid_str, parsed_uuid));
    CHECK(parsed_uuid == uuid);
    CHECK_FALSE(parse_uuid("not-a-uuid", parsed_uuid));

    CHECK(is_valid_individual_steam_id(76561198000000001ULL));
    CHECK_FALSE(is_valid_individual_steam_id(0));
    CHECK_FALSE(is_valid_individual_steam_id(0x0110000100000000ULL));

    CHECK(trim("  \t hello \r\n ") == "hello");
    CHECK(ascii_tolower("TeSt123!") == "test123!");
    CHECK(ascii_iequals("TeamFortress", "teamfortress"));
    CHECK_FALSE(ascii_iequals("abc", "abcd"));
}

// ============================================================================
// 4. Protocol/KeyValue (Binary KV1 & Text VDF)
// ============================================================================

TEST_CASE("Protocol/KeyValue binary KV1 and text VDF roundtrips, malformed & depth limits") {
    using readysteam::protocol::KeyValue;

    // Build and roundtrip binary KV1
    KeyValue root("MessageObject");
    root.children.emplace_back("BB3", "deadbeef");
    KeyValue nested("nested");
    nested.children.emplace_back("k1", "v1");
    nested.children.emplace_back("num", "42");
    nested.children.emplace_back("flag", "1");
    root.children.push_back(std::move(nested));

    std::vector<uint8_t> bin;
    REQUIRE(root.serialize_binary(bin));

    KeyValue parsed_bin;
    REQUIRE(KeyValue::parse_binary(bin, parsed_bin));
    CHECK(parsed_bin.name == "MessageObject");
    CHECK(parsed_bin["bb3"].as_string() == "deadbeef");
    CHECK(parsed_bin["NESTED"]["K1"].as_string() == "v1");
    CHECK(parsed_bin["nested"]["num"].as_int() == 42);
    CHECK(parsed_bin["nested"]["num"].as_uint() == 42u);
    CHECK(parsed_bin["nested"]["num"].as_int64() == 42);
    CHECK(parsed_bin["nested"]["num"].as_uint64() == 42ULL);
    CHECK(parsed_bin["nested"]["flag"].as_bool() == true);
    CHECK_FALSE(parsed_bin["missing"].is_valid());
    CHECK(parsed_bin["missing"].as_string("fallback") == "fallback");

    // Binary KV1 with typed scalar fields (Int32, Float32, UInt64, Int64, Color, Pointer, AlternateEnd)
    std::vector<uint8_t> typed_bin = {
        0x00, 'r', 'o', 'o', 't', 0x00,
        0x02, 'i', '3', '2', 0x00, 0xFE, 0xFF, 0xFF, 0xFF, // -2
        0x03, 'f', '3', '2', 0x00, 0x00, 0x00, 0x20, 0x40, // 2.5f
        0x07, 'u', '6', '4', 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, // (1ULL<<32)|1
        0x0A, 'i', '6', '4', 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, // -1
        0x06, 'c', 'o', 'l', 0x00, 0x10, 0x00, 0x00, 0x00, // 16
        0x04, 'p', 't', 'r', 0x00, 0x20, 0x00, 0x00, 0x00, // 32
        0x08, // end root children
        0x0B, // AlternateEnd outer
    };
    KeyValue typed_kv;
    REQUIRE(KeyValue::parse_binary(typed_bin, typed_kv));
    CHECK(typed_kv["i32"].as_int() == -2);
    CHECK(typed_kv["f32"].as_float() == doctest::Approx(2.5f));
    CHECK(typed_kv["u64"].as_uint64() == ((1ULL << 32) | 1ULL));
    CHECK(typed_kv["i64"].as_int64() == -1LL);
    CHECK(typed_kv["col"].as_int() == 16);
    CHECK(typed_kv["ptr"].as_int() == 32);

    // Malformed / truncated binary rejection
    KeyValue bad;
    CHECK_FALSE(KeyValue::parse_binary({}, bad));
    const std::vector<uint8_t> truncated(bin.begin(), bin.end() - 2);
    CHECK_FALSE(KeyValue::parse_binary(truncated, bad));
    const uint8_t wide_str_bin[] = {0x00, 'r', 0x00, 0x05, 'w', 0x00, 'a', 0x00, 0x00, 0x00, 0x08, 0x08};
    CHECK_FALSE(KeyValue::parse_binary(wide_str_bin, bad));
    const uint8_t non_none_root[] = {0x01, 'a', 0x00, 'b', 0x00};
    CHECK_FALSE(KeyValue::parse_binary(non_none_root, bad));

    // Binary depth limit enforcement
    std::vector<uint8_t> deep_bin = {
        0x00, 'a', 0x00,
        0x00, 'b', 0x00,
        0x00, 'c', 0x00,
        0x01, 'k', 0x00, 'v', 0x00,
        0x08, 0x08, 0x08, 0x08
    };
    CHECK_FALSE(KeyValue::parse_binary(deep_bin, bad, 2));
    REQUIRE(KeyValue::parse_binary(deep_bin, bad, 4));
    std::vector<uint8_t> deep_ser;
    CHECK_FALSE(bad.serialize_binary(deep_ser, 2));

    // Text VDF parsing & serialization roundtrip with UTF-8 BOM, comments, escapes, conditionals
    const std::string vdf_text =
        "\xEF\xBB\xBF"
        "// leading comment\n"
        "\"Root\" [$WIN32]\n"
        "{\n"
        "\t\"escaped\"\t\"line1\\n\\\"quoted\\\"\\\\end\"\n"
        "\t\"cond_val\"\t\"yes\" [$POSIX]\n"
        "\t\"sub\"\n"
        "\t{\n"
        "\t\t\"count\"\t\"7\"\n"
        "\t}\n"
        "}\n";
    KeyValue vdf_kv;
    REQUIRE(KeyValue::parse_text(vdf_text, vdf_kv));
    CHECK(vdf_kv.name == "Root");
    CHECK(vdf_kv["escaped"].as_string() == "line1\n\"quoted\"\\end");
    CHECK(vdf_kv["cond_val"].as_string() == "yes");
    CHECK(vdf_kv["sub"]["count"].as_int() == 7);

    std::string serialized_vdf;
    REQUIRE(vdf_kv.serialize_text(serialized_vdf));
    KeyValue vdf_roundtrip;
    REQUIRE(KeyValue::parse_text(serialized_vdf, vdf_roundtrip));
    CHECK(vdf_roundtrip["escaped"].as_string() == "line1\n\"quoted\"\\end");
    CHECK(vdf_roundtrip["sub"]["count"].as_int() == 7);

    // Malformed text VDF & depth limit
    CHECK_FALSE(KeyValue::parse_text("", bad));
    CHECK_FALSE(KeyValue::parse_text("\"root\" { \"k\" \"unterminated }", bad));
    CHECK_FALSE(KeyValue::parse_text("\"root\" { \"k\" \"v\"", bad));
    CHECK_FALSE(KeyValue::parse_text("\"a\" { \"b\" { \"c\" { \"d\" \"1\" } } }", bad, 2));
    CHECK_FALSE(vdf_roundtrip.serialize_text(serialized_vdf, 1));
}

// ============================================================================
// 5. Protocol/Compression
// ============================================================================

TEST_CASE("Protocol/Compression gzip, zlib, deflate, zstd roundtrip & bounded cap") {
    namespace proto = readysteam::protocol;

    const std::string payload =
        "ReadySteam compression test string repeated to compress nicely. "
        "ReadySteam compression test string repeated to compress nicely. "
        "ReadySteam compression test string repeated to compress nicely.";
    const std::span<const uint8_t> plain_sp(reinterpret_cast<const uint8_t*>(payload.data()), payload.size());

    // GZip
    const auto gz = compress_with_zlib(plain_sp, 16 + MAX_WBITS);
    std::vector<uint8_t> out;
    REQUIRE(proto::gzip_inflate(gz, out));
    CHECK(std::string_view(reinterpret_cast<const char*>(out.data()), out.size()) == payload);

    // Zlib
    const auto zl = compress_with_zlib(plain_sp, MAX_WBITS);
    REQUIRE(proto::zlib_inflate(zl, out));
    CHECK(std::string_view(reinterpret_cast<const char*>(out.data()), out.size()) == payload);

    // Raw deflate
    const auto rd = compress_with_zlib(plain_sp, -MAX_WBITS);
    REQUIRE(proto::raw_deflate_inflate(rd, out));
    CHECK(std::string_view(reinterpret_cast<const char*>(out.data()), out.size()) == payload);

    // Zstd
    std::vector<uint8_t> zs_buf(ZSTD_compressBound(plain_sp.size()));
    const size_t zs_len = ZSTD_compress(zs_buf.data(), zs_buf.size(), plain_sp.data(), plain_sp.size(), 3);
    REQUIRE_FALSE(ZSTD_isError(zs_len));
    zs_buf.resize(zs_len);
    REQUIRE(proto::zstd_decompress(zs_buf, out));
    CHECK(std::string_view(reinterpret_cast<const char*>(out.data()), out.size()) == payload);

    // Bounded expansion cap rejection (both > max_output_bytes and > 64 MiB)
    const std::vector<uint8_t> zeros(4096, 0);
    const auto gz_zeros = compress_with_zlib(zeros, 16 + MAX_WBITS);
    CHECK_FALSE(proto::gzip_inflate(gz_zeros, out, 512));
    CHECK_FALSE(proto::gzip_inflate(gz_zeros, out, proto::kMaxDecompressedBytes + 1));
    CHECK_FALSE(proto::gzip_inflate({}, out));
    const uint8_t corrupt_gz[] = {0x1f, 0x8b, 0x08, 0x00, 0xde, 0xad, 0xbe, 0xef};
    CHECK_FALSE(proto::gzip_inflate(corrupt_gz, out));

    std::vector<uint8_t> zstd_zeros(ZSTD_compressBound(zeros.size()));
    const size_t zstd_zeros_len = ZSTD_compress(zstd_zeros.data(), zstd_zeros.size(), zeros.data(), zeros.size(), 3);
    REQUIRE_FALSE(ZSTD_isError(zstd_zeros_len));
    zstd_zeros.resize(zstd_zeros_len);
    CHECK_FALSE(proto::zstd_decompress(zstd_zeros, out, 512));
    CHECK_FALSE(proto::zstd_decompress(zstd_zeros, out, proto::kMaxDecompressedBytes + 1));
    CHECK_FALSE(proto::zstd_decompress({}, out));
    CHECK_FALSE(proto::zstd_decompress(corrupt_gz, out));
}

// ============================================================================
// 6. Protocol/PacketFraming
// ============================================================================

TEST_CASE("Protocol/PacketFraming proto, extended, basic MsgHdr & EMsg::Multi") {
    namespace proto = readysteam::protocol;

    // 1. Proto packet roundtrip
    CMsgProtoBufHeader hdr;
    hdr.set_steamid(76561198000000123ULL);
    hdr.set_client_sessionid(9988);
    hdr.set_jobid_source(101);
    hdr.set_jobid_target(202);
    const std::vector<uint8_t> body1 = {0x01, 0x02, 0x03, 0x04};
    const auto proto_frame = proto::encode_proto_packet(proto::EMsg::ClientLogon, hdr, body1);
    REQUIRE(proto_frame.size() >= 8 + body1.size());
    CHECK((proto_frame[3] & 0x80u) != 0); // EMsg | 0x80000000

    proto::DecodedPacket decoded;
    REQUIRE(proto::decode_packet(proto_frame, decoded));
    CHECK(decoded.emsg == proto::EMsg::ClientLogon);
    CHECK(decoded.is_proto);
    CHECK_FALSE(decoded.is_extended);
    CHECK(decoded.steam_id == 76561198000000123ULL);
    CHECK(decoded.session_id == 9988);
    CHECK(decoded.source_job_id == 101);
    CHECK(decoded.target_job_id == 202);
    CHECK(decoded.body == body1);

    // 2. Extended non-proto header (headerSize=36, headerVersion=2, canary=239)
    proto::ExtendedClientMsgHdr ext;
    ext.msg = proto::EMsg::ClientAccountInfo;
    ext.target_job_id = 555;
    ext.source_job_id = 666;
    ext.steam_id = 76561198000000777ULL;
    ext.session_id = 4321;
    const std::vector<uint8_t> body2 = {0xAA, 0xBB, 0xCC};
    const auto ext_frame = proto::encode_extended_packet(ext, body2);
    REQUIRE(ext_frame.size() == proto::kExtendedHeaderSize + body2.size());
    CHECK(ext_frame[4] == 36);
    CHECK(ext_frame[5] == 2);
    CHECK(ext_frame[6] == 0);
    CHECK(ext_frame[23] == 239);

    REQUIRE(proto::decode_packet(ext_frame, decoded));
    CHECK(decoded.emsg == proto::EMsg::ClientAccountInfo);
    CHECK_FALSE(decoded.is_proto);
    CHECK(decoded.is_extended);
    CHECK(decoded.target_job_id == 555);
    CHECK(decoded.source_job_id == 666);
    CHECK(decoded.steam_id == 76561198000000777ULL);
    CHECK(decoded.session_id == 4321);
    CHECK(decoded.body == body2);

    // 3. Basic MsgHdr (ChannelEncryptRequest)
    proto::MsgHdr basic;
    basic.msg = proto::EMsg::ChannelEncryptRequest;
    basic.target_job_id = 11;
    basic.source_job_id = 22;
    const std::vector<uint8_t> body3 = {0x01, 0x00, 0x00, 0x00};
    const auto basic_frame = proto::encode_msg_hdr_packet(basic, body3);
    REQUIRE(proto::decode_packet(basic_frame, decoded));
    CHECK(decoded.emsg == proto::EMsg::ChannelEncryptRequest);
    CHECK_FALSE(decoded.is_proto);
    CHECK_FALSE(decoded.is_extended);
    CHECK(decoded.target_job_id == 11);
    CHECK(decoded.source_job_id == 22);
    CHECK(decoded.body == body3);

    // 4. EMsg::Multi plain & gzipped & nested unpacking
    std::vector<uint8_t> stream;
    append_u32_le(stream, static_cast<uint32_t>(proto_frame.size()));
    stream.insert(stream.end(), proto_frame.begin(), proto_frame.end());
    append_u32_le(stream, static_cast<uint32_t>(ext_frame.size()));
    stream.insert(stream.end(), ext_frame.begin(), ext_frame.end());

    // Plain Multi
    CMsgMulti multi_plain;
    multi_plain.set_size_unzipped(0);
    multi_plain.set_message_body(stream.data(), stream.size());
    std::vector<uint8_t> multi_body(multi_plain.ByteSizeLong());
    REQUIRE(multi_plain.SerializeToArray(multi_body.data(), static_cast<int>(multi_body.size())));
    const auto multi_plain_frame = proto::encode_proto_packet(proto::EMsg::Multi, CMsgProtoBufHeader{}, multi_body);

    proto::DecodedPacket multi_pkt;
    REQUIRE(proto::decode_packet(multi_plain_frame, multi_pkt));
    std::vector<proto::EMsg> unpacked_msgs;
    REQUIRE(proto::expand_multi_packet(multi_pkt, [&](proto::DecodedPacket&& sub) {
        unpacked_msgs.push_back(sub.emsg);
        return true;
    }));
    REQUIRE(unpacked_msgs.size() == 2);
    CHECK(unpacked_msgs[0] == proto::EMsg::ClientLogon);
    CHECK(unpacked_msgs[1] == proto::EMsg::ClientAccountInfo);

    // GZip Multi wrapped inside another Multi (nested)
    const auto gz_stream = compress_with_zlib(stream, 16 + MAX_WBITS);
    CMsgMulti multi_gz;
    multi_gz.set_size_unzipped(static_cast<uint32_t>(stream.size()));
    multi_gz.set_message_body(gz_stream.data(), gz_stream.size());
    std::vector<uint8_t> multi_gz_body(multi_gz.ByteSizeLong());
    REQUIRE(multi_gz.SerializeToArray(multi_gz_body.data(), static_cast<int>(multi_gz_body.size())));
    const auto multi_gz_frame = proto::encode_proto_packet(proto::EMsg::Multi, CMsgProtoBufHeader{}, multi_gz_body);

    std::vector<uint8_t> outer_stream;
    append_u32_le(outer_stream, static_cast<uint32_t>(multi_gz_frame.size()));
    outer_stream.insert(outer_stream.end(), multi_gz_frame.begin(), multi_gz_frame.end());
    CMsgMulti multi_outer;
    multi_outer.set_message_body(outer_stream.data(), outer_stream.size());
    std::vector<uint8_t> outer_body(multi_outer.ByteSizeLong());
    REQUIRE(multi_outer.SerializeToArray(outer_body.data(), static_cast<int>(outer_body.size())));
    const auto outer_frame = proto::encode_proto_packet(proto::EMsg::Multi, CMsgProtoBufHeader{}, outer_body);

    REQUIRE(proto::decode_packet(outer_frame, multi_pkt));
    unpacked_msgs.clear();
    REQUIRE(proto::expand_multi_packet(multi_pkt, [&](proto::DecodedPacket&& sub) {
        unpacked_msgs.push_back(sub.emsg);
        return true;
    }, 4));
    REQUIRE(unpacked_msgs.size() == 2);
    CHECK(unpacked_msgs[0] == proto::EMsg::ClientLogon);
    CHECK(unpacked_msgs[1] == proto::EMsg::ClientAccountInfo);

    // Depth cap rejection on nested Multi
    CHECK_FALSE(proto::expand_multi_packet(multi_pkt, [](proto::DecodedPacket&&) { return true; }, 0));

    // Oversized size_unzipped (> 64 MiB) rejected
    CMsgMulti bomb_multi;
    bomb_multi.set_size_unzipped(static_cast<uint32_t>(proto::kMaxDecompressedBytes + 1));
    bomb_multi.set_message_body(gz_stream.data(), gz_stream.size());
    std::vector<uint8_t> bomb_body(bomb_multi.ByteSizeLong());
    REQUIRE(bomb_multi.SerializeToArray(bomb_body.data(), static_cast<int>(bomb_body.size())));
    const auto bomb_frame = proto::encode_proto_packet(proto::EMsg::Multi, CMsgProtoBufHeader{}, bomb_body);
    REQUIRE(proto::decode_packet(bomb_frame, multi_pkt));
    CHECK_FALSE(proto::expand_multi_packet(multi_pkt, [](proto::DecodedPacket&&) { return true; }));

    // Malformed / truncated packet rejection
    proto::DecodedPacket bad;
    const uint8_t tiny[3] = {1, 2, 3};
    CHECK_FALSE(proto::decode_packet(tiny, bad));

    // Proto frame with declared header length exceeding frame size
    std::vector<uint8_t> bad_proto = proto_frame;
    bad_proto[4] = 0x7F;
    bad_proto[5] = 0x00;
    bad_proto[6] = 0x00;
    bad_proto[7] = 0x00;
    CHECK_FALSE(proto::decode_packet(bad_proto, bad));

    // Extended header with invalid version
    std::vector<uint8_t> bad_ext = ext_frame;
    bad_ext[5] = 99;
    CHECK_FALSE(proto::decode_packet(bad_ext, bad));
}

// ============================================================================
// 7. Protocol/JobRegistry
// ============================================================================

TEST_CASE("Protocol/JobRegistry monotonic IDs, completion, timeout, cancel & dedup") {
    namespace proto = readysteam::protocol;

    proto::JobIdGenerator gen(3, 7);
    uint64_t prev = 0;
    for (int i = 0; i < 20; ++i) {
        const uint64_t next = gen.next();
        CHECK(next != proto::kInvalidJobId);
        CHECK(next > prev);
        prev = next;
    }

    proto::JobRegistry reg;
    CHECK(reg.pending_count() == 0);

    // Invalid job ID / null callback rejected
    CHECK_FALSE(reg.register_job(proto::kInvalidJobId, std::chrono::milliseconds(100), [](proto::JobResult&&) {}));
    CHECK_FALSE(reg.register_job(1001, std::chrono::milliseconds(100), nullptr));

    // Complete & duplicate completion protection
    int calls = 0;
    proto::JobStatus last_status = proto::JobStatus::Cancelled;
    REQUIRE(reg.register_job(1001, std::chrono::milliseconds(500), [&](proto::JobResult&& res) {
        ++calls;
        last_status = res.status;
    }));
    CHECK_FALSE(reg.register_job(1001, std::chrono::milliseconds(500), [&](proto::JobResult&&) {}));
    CHECK(reg.pending_count() == 1);

    proto::DecodedPacket pkt;
    pkt.emsg = proto::EMsg::ServiceMethodResponse;
    CHECK(reg.complete(1001, std::move(pkt)));
    CHECK(calls == 1);
    CHECK(last_status == proto::JobStatus::Completed);
    CHECK(reg.pending_count() == 0);

    // Duplicate completion / cancel / fail / heartbeat on already-completed job returns false
    CHECK_FALSE(reg.complete(1001, proto::DecodedPacket{}));
    CHECK_FALSE(reg.cancel(1001));
    CHECK_FALSE(reg.fail(1001));
    CHECK_FALSE(reg.heartbeat(1001));

    // Cancel
    int cancel_calls = 0;
    proto::JobStatus cancel_status = proto::JobStatus::Completed;
    REQUIRE(reg.register_job(1002, std::chrono::milliseconds(500), [&](proto::JobResult&& res) {
        ++cancel_calls;
        cancel_status = res.status;
    }));
    CHECK(reg.cancel(1002));
    CHECK(cancel_calls == 1);
    CHECK(cancel_status == proto::JobStatus::Cancelled);
    CHECK_FALSE(reg.complete(1002, proto::DecodedPacket{}));

    // Fail
    int fail_calls = 0;
    proto::JobStatus fail_status = proto::JobStatus::Completed;
    REQUIRE(reg.register_job(1003, std::chrono::milliseconds(500), [&](proto::JobResult&& res) {
        ++fail_calls;
        fail_status = res.status;
    }));
    CHECK(reg.fail(1003));
    CHECK(fail_calls == 1);
    CHECK(fail_status == proto::JobStatus::RemoteFailed);

    // Timeout expiry & heartbeat extension
    int timeout_calls = 0;
    proto::JobStatus timeout_status = proto::JobStatus::Completed;
    REQUIRE(reg.register_job(1004, std::chrono::milliseconds(25), [&](proto::JobResult&& res) {
        ++timeout_calls;
        timeout_status = res.status;
    }));
    CHECK(reg.heartbeat(1004));
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    CHECK(reg.sweep_timeouts() == 1);
    CHECK(timeout_calls == 1);
    CHECK(timeout_status == proto::JobStatus::TimedOut);
    CHECK(reg.pending_count() == 0);

    // cancel_all
    int bulk_calls = 0;
    REQUIRE(reg.register_job(1005, std::chrono::milliseconds(5000), [&](proto::JobResult&& res) {
        CHECK(res.status == proto::JobStatus::Disconnected);
        ++bulk_calls;
    }));
    REQUIRE(reg.register_job(1006, std::chrono::milliseconds(5000), [&](proto::JobResult&& res) {
        CHECK(res.status == proto::JobStatus::Disconnected);
        ++bulk_calls;
    }));
    reg.cancel_all(proto::JobStatus::Disconnected);
    CHECK(bulk_calls == 2);
    CHECK(reg.pending_count() == 0);
}

// ============================================================================
// 8. Offline Parsing Models: CMDirectory, OwnedGames, LicenseList, FriendsBasic
// ============================================================================

TEST_CASE("Offline CMDirectory JSON parsing, OwnedGames VDF model, LicenseList & FriendsBasic") {
    // CMDirectory::parse_directory_json using offline fixture
    const std::string dir_json = read_text_file(fixture_path("cm_directory_sample.json"));
    std::vector<readysteam::networking::CMServerEndpoint> endpoints;
    REQUIRE(readysteam::networking::CMDirectory::parse_directory_json(dir_json, endpoints));
    REQUIRE(endpoints.size() == 2);
    // Sorted by wtd_load ascending, default :443 added, deduplicated, non-websockets/bad filtered out
    CHECK(endpoints[0].endpoint == "cmp1-iad1.steamserver.net:443");
    CHECK(endpoints[0].websocket_url() == "wss://cmp1-iad1.steamserver.net:443/cmsocket/");
    CHECK(endpoints[1].endpoint == "cmp2-sea1.steamserver.net:443");

    CHECK_FALSE(readysteam::networking::CMDirectory::parse_directory_json("{\"response\":{\"success\":false}}", endpoints));
    CHECK_FALSE(readysteam::networking::CMDirectory::parse_directory_json("{invalid json", endpoints));

    const auto seeds = readysteam::networking::CMDirectory::fallback_seeds();
    CHECK(seeds.size() >= 3);
    for (const auto& s : seeds) {
        CHECK(s.type == "websockets");
        CHECK(s.websocket_url().rfind("wss://", 0) == 0);
    }

    // OwnedGames::build_game_model using sample_appinfo.vdf fixture
    const std::string vdf_text = read_text_file(fixture_path("sample_appinfo.vdf"));
    readysteam::protocol::KeyValue app_kv;
    REQUIRE(readysteam::protocol::KeyValue::parse_text(vdf_text, app_kv));

    readysteam::library::OwnedGameEntry owned;
    owned.app_id = 440;
    owned.name = "Team Fortress 2";
    owned.playtime_minutes = 1234;
    owned.last_played_unix = 1700000000;

    const auto model = readysteam::library::OwnedGames::build_game_model(440, &app_kv, &owned, true, true, true);
    CHECK(model.app_id == 440);
    CHECK(model.title == "Team Fortress 2");
    CHECK(model.library_kind == RS_LIBRARY_KIND_GAME);
    CHECK(model.platforms_mask == (RS_PLATFORM_MASK_WINDOWS | RS_PLATFORM_MASK_MACOS | RS_PLATFORM_MASK_LINUX));
    CHECK(model.release_date == "2007-10-10");
    CHECK(model.short_description == "Nine distinct classes provide a broad range of tactical  abilities.");
    CHECK(model.playtime_minutes == 1234);
    CHECK(model.last_played_unix == 1700000000);
    REQUIRE(model.developers.size() == 1);
    CHECK(model.developers[0] == "Valve");
    REQUIRE(model.publishers.size() == 1);
    CHECK(model.publishers[0] == "Valve");
    REQUIRE(model.launch_entries.size() == 1);
    CHECK(model.launch_entries[0].executable == "tf.exe");

    // LicenseList synthetic packet
    CMsgClientLicenseList lic_msg;
    lic_msg.set_eresult(1);
    auto* lic1 = lic_msg.add_licenses();
    lic1->set_package_id(100);
    lic1->set_access_token(987654321ULL);
    std::vector<uint8_t> lic_bytes(lic_msg.ByteSizeLong());
    REQUIRE(lic_msg.SerializeToArray(lic_bytes.data(), static_cast<int>(lic_bytes.size())));

    readysteam::protocol::DecodedPacket lic_pkt;
    lic_pkt.emsg = readysteam::protocol::EMsg::ClientLicenseList;
    lic_pkt.is_proto = true;
    lic_pkt.body = lic_bytes;

    readysteam::licensing::LicenseList license_list;
    CHECK_FALSE(license_list.is_ready());
    license_list.on_packet(lic_pkt);
    CHECK(license_list.is_ready());
    readysteam::core::EResult lic_er = readysteam::core::EResult::Invalid;
    const auto licenses = license_list.snapshot(&lic_er);
    CHECK(lic_er == readysteam::core::EResult::OK);
    REQUIRE(licenses.size() == 1);
    CHECK(licenses[0].package_id == 100);
    CHECK(licenses[0].access_token == 987654321ULL);
    license_list.reset();
    CHECK_FALSE(license_list.is_ready());

    // FriendsBasic offline roster + persona + pagination
    readysteam::social::FriendsBasic friends;
    const uint64_t self_id = 76561198000000001ULL;
    const uint64_t friend1_id = 76561198000000002ULL;
    const uint64_t friend2_id = 76561198000000003ULL;
    friends.set_self(self_id, "alice");

    CMsgClientFriendsList fl_msg;
    fl_msg.set_bincremental(false);
    auto* f1 = fl_msg.add_friends();
    f1->set_ulfriendid(friend1_id);
    f1->set_efriendrelationship(RS_FRIEND_REL_FRIEND);
    auto* f2 = fl_msg.add_friends();
    f2->set_ulfriendid(friend2_id);
    f2->set_efriendrelationship(RS_FRIEND_REL_FRIEND);

    readysteam::protocol::DecodedPacket fl_pkt;
    fl_pkt.emsg = readysteam::protocol::EMsg::ClientFriendsList;
    fl_pkt.is_proto = true;
    fl_pkt.body.resize(fl_msg.ByteSizeLong());
    REQUIRE(fl_msg.SerializeToArray(fl_pkt.body.data(), static_cast<int>(fl_pkt.body.size())));

    readysteam::networking::CMDirectory dummy_dir;
    readysteam::networking::SteamCMClient offline_cm(nullptr, &dummy_dir);
    bool incremental = true;
    std::vector<readysteam::social::FriendRecord> roster;
    REQUIRE(friends.on_friends_list(fl_pkt, offline_cm, incremental, roster));
    CHECK_FALSE(incremental);
    REQUIRE(roster.size() == 2);

    CMsgClientPersonaState ps_msg;
    ps_msg.set_status_flags(2u | 16u | 256u);
    auto* pe = ps_msg.add_friends();
    pe->set_friendid(friend1_id);
    pe->set_player_name("Bob");
    pe->set_persona_state(RS_PERSONA_ONLINE);
    pe->set_game_played_app_id(440);
    pe->set_game_name("Team Fortress 2");

    readysteam::protocol::DecodedPacket ps_pkt;
    ps_pkt.emsg = readysteam::protocol::EMsg::ClientPersonaState;
    ps_pkt.is_proto = true;
    ps_pkt.body.resize(ps_msg.ByteSizeLong());
    REQUIRE(ps_msg.SerializeToArray(ps_pkt.body.data(), static_cast<int>(ps_pkt.body.size())));

    std::vector<readysteam::social::FriendRecord> updated;
    const auto [self_upd, friends_upd] = friends.on_persona_state(ps_pkt, updated);
    CHECK_FALSE(self_upd);
    CHECK(friends_upd);
    REQUIRE(updated.size() == 1);
    CHECK(updated[0].display_name == "Bob");
    CHECK(updated[0].game_app_id == 440);

    uint32_t total = 0, next_off = 0;
    bool has_more = false;
    const auto page0 = friends.fetch_page(0, 1, total, next_off, has_more);
    CHECK(total == 2);
    CHECK(next_off == 1);
    CHECK(has_more);
    REQUIRE(page0.size() == 1);
    CHECK(page0[0].steam_id == friend1_id);
}

// ============================================================================
// 9. SessionManager, ProfileSession & Direct C ABI Lifecycle
// ============================================================================

TEST_CASE("SessionManager, ProfileSession & Direct C ABI offline lifecycle, isolation, epoch & shutdown") {
    struct EventCollector {
        std::mutex mutex;
        std::vector<rs_event_kind_t> kinds;
        std::vector<rs_connection_state_t> states;
        std::vector<uint64_t> epochs;
    } events;

    auto on_event = [](const rs_event_t* ev, void* ud) {
        auto* c = static_cast<EventCollector*>(ud);
        std::lock_guard<std::mutex> lock(c->mutex);
        c->kinds.push_back(ev->kind);
        c->epochs.push_back(ev->session_epoch);
        if (ev->kind == RS_EVENT_STATE) {
            c->states.push_back(ev->data.state.state);
        }
    };

    rs_runtime_config_t rt_cfg{};
    rt_cfg.header = RS_STRUCT_HEADER_INIT(rs_runtime_config_t);
    rt_cfg.device_friendly_name = "Ready Unit Test";
    rt_cfg.transport_mode = RS_TRANSPORT_DIRECT;
    rt_cfg.log_level = RS_LOG_WARN;

    rs_runtime_t rt = nullptr;
    REQUIRE(rs_runtime_create(&rt_cfg, &rt) == RS_OK);
    REQUIRE(rt != nullptr);

    rs_session_config_t cfg1{};
    cfg1.header = RS_STRUCT_HEADER_INIT(rs_session_config_t);
    cfg1.profile_uuid[0] = 0xAA;
    cfg1.generation_uuid[0] = 0x01;

    rs_session_t sess1 = nullptr;
    REQUIRE(rs_session_create(rt, &cfg1, on_event, &events, &sess1) == RS_OK);
    REQUIRE(sess1 != nullptr);

    // Duplicate (profile_uuid, generation_uuid) rejected with RS_ERR_BUSY
    rs_session_t dup_sess = nullptr;
    CHECK(rs_session_create(rt, &cfg1, nullptr, nullptr, &dup_sess) == RS_ERR_BUSY);
    CHECK(dup_sess == nullptr);

    // Different generation_uuid with same profile_uuid succeeds
    rs_session_config_t cfg1_gen2 = cfg1;
    cfg1_gen2.generation_uuid[0] = 0x02;
    rs_session_t sess1_gen2 = nullptr;
    REQUIRE(rs_session_create(rt, &cfg1_gen2, nullptr, nullptr, &sess1_gen2) == RS_OK);
    REQUIRE(sess1_gen2 != nullptr);

    // Different profile_uuid succeeds (profile isolation)
    rs_session_config_t cfg2{};
    cfg2.header = RS_STRUCT_HEADER_INIT(rs_session_config_t);
    cfg2.profile_uuid[0] = 0xBB;
    cfg2.generation_uuid[0] = 0x01;
    rs_session_t sess2 = nullptr;
    REQUIRE(rs_session_create(rt, &cfg2, nullptr, nullptr, &sess2) == RS_OK);
    REQUIRE(sess2 != nullptr);

    // Initial snapshot check
    rs_session_snapshot_t* snap = nullptr;
    REQUIRE(rs_session_get_snapshot(sess1, &snap) == RS_OK);
    REQUIRE(snap != nullptr);
    CHECK(snap->connection_state == RS_CONN_OFFLINE);
    CHECK(snap->session_epoch == 1);
    CHECK_FALSE(snap->has_account);
    rs_session_snapshot_free(snap);
    snap = nullptr;

    // Offline error paths
    rs_request_id_t req_id = 0;
    rs_library_fetch_request_t lib_req{};
    lib_req.header = RS_STRUCT_HEADER_INIT(rs_library_fetch_request_t);
    CHECK(rs_library_fetch(sess1, &lib_req, &req_id, dummy_library_cb, nullptr) == RS_ERR_NOT_ONLINE);
    CHECK(req_id == RS_REQUEST_ID_INVALID);

    rs_friends_fetch_request_t fr_req{};
    fr_req.header = RS_STRUCT_HEADER_INIT(rs_friends_fetch_request_t);
    CHECK(rs_friends_fetch(sess1, &fr_req, &req_id, dummy_friends_cb, nullptr) == RS_ERR_NOT_ONLINE);
    CHECK(rs_social_set_presence(sess1, RS_PERSONA_ONLINE, &req_id, dummy_status_cb, nullptr) == RS_ERR_NOT_ONLINE);
    CHECK(rs_session_reconnect(sess1, &req_id, dummy_connect_cb, nullptr) == RS_ERR_AUTH_REQUIRED);

    // Idempotent cancel on unknown request ID
    CHECK(rs_request_cancel(sess1, 999999) == RS_OK);

    // Epoch fencing: go_offline increments session_epoch and emits RS_EVENT_STATE
    SyncWaiter offline_waiter;
    REQUIRE(rs_session_go_offline(
        sess1,
        &req_id,
        [](rs_request_id_t id, const rs_result_info_t* info, void* ctx) {
            static_cast<SyncWaiter*>(ctx)->complete(id, info);
        },
        &offline_waiter) == RS_OK);
    CHECK(req_id != RS_REQUEST_ID_INVALID);
    REQUIRE(offline_waiter.wait());
    CHECK(offline_waiter.result.error == RS_OK);

    REQUIRE(rs_session_get_snapshot(sess1, &snap) == RS_OK);
    CHECK(snap->connection_state == RS_CONN_OFFLINE);
    CHECK(snap->session_epoch == 2);
    rs_session_snapshot_free(snap);
    snap = nullptr;

    // Epoch fencing: logout increments session_epoch again and transitions to RS_CONN_LOGGED_OUT
    SyncWaiter logout_waiter;
    REQUIRE(rs_session_logout(
        sess1,
        true,
        &req_id,
        [](rs_request_id_t id, const rs_result_info_t* info, void* ctx) {
            static_cast<SyncWaiter*>(ctx)->complete(id, info);
        },
        &logout_waiter) == RS_OK);
    REQUIRE(logout_waiter.wait());
    CHECK(logout_waiter.result.error == RS_OK);

    REQUIRE(rs_session_get_snapshot(sess1, &snap) == RS_OK);
    CHECK(snap->connection_state == RS_CONN_LOGGED_OUT);
    CHECK(snap->session_epoch == 3);
    rs_session_snapshot_free(snap);
    snap = nullptr;

    // sess2 remains isolated in its original state & epoch
    REQUIRE(rs_session_get_snapshot(sess2, &snap) == RS_OK);
    CHECK(snap->connection_state == RS_CONN_OFFLINE);
    CHECK(snap->session_epoch == 1);
    rs_session_snapshot_free(snap);
    snap = nullptr;

    {
        std::lock_guard<std::mutex> lock(events.mutex);
        REQUIRE(events.states.size() == 2);
        CHECK(events.states[0] == RS_CONN_OFFLINE);
        CHECK(events.states[1] == RS_CONN_LOGGED_OUT);
        CHECK(events.epochs[0] == 2);
        CHECK(events.epochs[1] == 3);
    }

    // Destroy sess1 and verify a new session with same UUIDs can now be created
    rs_session_destroy(sess1);
    sess1 = nullptr;
    REQUIRE(rs_session_create(rt, &cfg1, nullptr, nullptr, &sess1) == RS_OK);
    REQUIRE(sess1 != nullptr);

    rs_session_destroy(sess1);
    rs_session_destroy(sess1_gen2);
    rs_session_destroy(sess2);
    rs_runtime_destroy(rt);
}

TEST_CASE("C ABI re-entrant rs_session_destroy inside callback drains cleanly") {
    rs_runtime_config_t rt_cfg{};
    rt_cfg.header = RS_STRUCT_HEADER_INIT(rs_runtime_config_t);
    rt_cfg.transport_mode = RS_TRANSPORT_DIRECT;
    rt_cfg.log_level = RS_LOG_WARN;

    rs_runtime_t rt = nullptr;
    REQUIRE(rs_runtime_create(&rt_cfg, &rt) == RS_OK);

    rs_session_config_t cfg{};
    cfg.header = RS_STRUCT_HEADER_INIT(rs_session_config_t);
    cfg.profile_uuid[0] = 0x55;
    cfg.generation_uuid[0] = 0x66;

    rs_session_t sess = nullptr;
    REQUIRE(rs_session_create(rt, &cfg, nullptr, nullptr, &sess) == RS_OK);

    struct ReentrantState {
        rs_session_t sess{nullptr};
        std::mutex mutex;
        std::condition_variable cv;
        bool done{false};
    } state;
    state.sess = sess;

    rs_request_id_t req_id = 0;
    REQUIRE(rs_session_go_offline(
        sess,
        &req_id,
        [](rs_request_id_t, const rs_result_info_t* info, void* ctx) {
            auto* st = static_cast<ReentrantState*>(ctx);
            CHECK(info != nullptr);
            CHECK(info->error == RS_OK);
            rs_session_destroy(st->sess);
            std::lock_guard<std::mutex> lock(st->mutex);
            st->done = true;
            st->cv.notify_all();
        },
        &state) == RS_OK);

    {
        std::unique_lock<std::mutex> lock(state.mutex);
        REQUIRE(state.cv.wait_for(lock, std::chrono::milliseconds(3000), [&]() { return state.done; }));
    }

    // Re-creating a session with the same UUIDs succeeds because destroy removed it from SessionManager
    rs_session_t sess_again = nullptr;
    REQUIRE(rs_session_create(rt, &cfg, nullptr, nullptr, &sess_again) == RS_OK);
    rs_session_destroy(sess_again);
    rs_runtime_destroy(rt);
}

#if RS_HAS_SESSION_INTERNALS
TEST_CASE("SessionManager & ProfileSession post-destroy RS_ERR_NOT_INITIALIZED and re-entrant shutdown") {
    using namespace readysteam::session;

    SessionManager mgr(RuntimeConfig{});
    ProfileSessionConfig cfg;
    cfg.profile_uuid[0] = 0x11;
    cfg.generation_uuid[0] = 0x22;

    std::shared_ptr<ProfileSession> sess;
    REQUIRE(mgr.create_session(cfg, nullptr, nullptr, sess) == RS_OK);
    REQUIRE(sess != nullptr);

    // Trigger go_offline and verify re-entrant destroy works cleanly
    std::atomic<bool> callback_ran{false};
    struct ReentrantCtx {
        ProfileSession* sess;
        std::atomic<bool>* ran;
    } rctx{sess.get(), &callback_ran};

    rs_request_id_t req_id = 0;
    REQUIRE(sess->go_offline(
        &req_id,
        [](rs_request_id_t, const rs_result_info_t*, void* ctx) {
            auto* r = static_cast<ReentrantCtx*>(ctx);
            r->sess->destroy();
            r->ran->store(true, std::memory_order_release);
        },
        &rctx) == RS_OK);

    // Wait briefly for worker callback to finish (re-entrant destroy inside callback)
    for (int i = 0; i < 100 && !callback_ran.load(std::memory_order_acquire); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK(callback_ran.load(std::memory_order_acquire));
    // Double destroy is safe
    sess->destroy();
    CHECK(sess->is_destroyed());

    // Post-destroy calls return RS_ERR_NOT_INITIALIZED
    rs_session_snapshot_t* snap = nullptr;
    CHECK(sess->get_snapshot(&snap) == RS_ERR_NOT_INITIALIZED);
    CHECK(sess->go_offline(&req_id, dummy_status_cb, nullptr) == RS_ERR_NOT_INITIALIZED);
    CHECK(sess->logout(false, &req_id, dummy_status_cb, nullptr) == RS_ERR_NOT_INITIALIZED);
    CHECK(sess->fetch_library(false, true, true, 50, "english", &req_id, dummy_library_cb, nullptr) == RS_ERR_NOT_INITIALIZED);
    CHECK(sess->fetch_friends(0, 10, &req_id, dummy_friends_cb, nullptr) == RS_ERR_NOT_INITIALIZED);
    CHECK(sess->set_presence(RS_PERSONA_ONLINE, &req_id, dummy_status_cb, nullptr) == RS_ERR_NOT_INITIALIZED);
    CHECK(sess->reconnect(&req_id, dummy_connect_cb, nullptr) == RS_ERR_NOT_INITIALIZED);

    // SessionManager::shutdown() prevents new sessions
    mgr.shutdown();
    std::shared_ptr<ProfileSession> after_shutdown;
    ProfileSessionConfig cfg2;
    cfg2.profile_uuid[0] = 0x33;
    CHECK(mgr.create_session(cfg2, nullptr, nullptr, after_shutdown) == RS_ERR_NOT_INITIALIZED);
    CHECK(after_shutdown == nullptr);
}
#endif
