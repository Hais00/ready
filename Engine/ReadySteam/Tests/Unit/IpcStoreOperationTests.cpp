// SPDX-License-Identifier: GPL-3.0-only
#include <doctest/doctest.h>

#include "IPC/IpcServer.hpp"
#include "IPC/IpcSessionCodec.hpp"

#include <ReadySteam/ReadySteam.h>

#include <chrono>
#include <cstring>
#include <filesystem>
#include <future>
#include <string>

#if !defined(_WIN32)
#include <unistd.h>

using namespace readysteam::transport::ipc;

namespace {
struct CloudReply {
    rs_error_t error{RS_ERR_INTERNAL};
    std::string name;
    bool has_more{false};
};

void collect_cloud(rs_request_id_t, const rs_result_info_t* status, const rs_cloud_list_result_t* page, void* context) {
    CloudReply result;
    result.error = status->error;
    if (page && page->count == 1) {
        result.name = page->files[0].name;
        result.has_more = page->has_more;
    }
    static_cast<std::promise<CloudReply>*>(context)->set_value(std::move(result));
}

struct CSessions {
    rs_runtime_t runtime{};
    rs_session_t session{};
    ~CSessions() {
        if (session) rs_session_destroy(session);
        if (runtime) rs_runtime_destroy(runtime);
    }
};
}

TEST_CASE("RDSM store routes forward the caller account and reject malformed result payloads") {
    constexpr rs_steam_id_t account = 76561197960265730ULL;
    const auto path = std::filesystem::temp_directory_path() / ("steam-store-ipc-" + std::to_string(getpid()) + ".sock");
    IpcServerConfig server_config;
    server_config.session_secret.fill(0x71);
    server_config.profile_uuid[0] = 0x37;
    IpcServer server(server_config);
    server.set_request_handler([&](auto request) {
        BinaryWriter reply;
        if (request->msg_type() == static_cast<uint32_t>(IpcMsgType::Handshake)) {
            BinaryReader handshake(request->payload());
            uint32_t version = 0, tag = 0, features = 0;
            if (!handshake.read_u32(version) || !handshake.read_u32(tag) || !handshake.read_u32(features) ||
                version != RS_ABI_VERSION || tag != 0x52534631u || !handshake.at_end()) {
                request->reply_error(RS_ERR_PROTOCOL);
                return;
            }
            reply.write_u32(1);
            reply.write_u32(RS_ABI_VERSION);
            reply.write_u64(1);
            reply.write_u64(static_cast<uint64_t>(getpid()));
            reply.write_u32(tag);
            reply.write_u32(features & (1u << 1));
            request->reply(reply.data());
            return;
        }
        if (request->msg_type() != static_cast<uint32_t>(IpcMsgType::CloudList)) {
            request->reply_error(RS_ERR_NOT_IMPLEMENTED);
            return;
        }
        BinaryReader reader(request->payload());
        uint32_t app = 0, offset = 0;
        uint64_t expected = 0;
        if (!reader.read_u32(app) || !reader.read_u32(offset) || !reader.read_u64(expected) || !reader.at_end()) {
            request->reply_error(RS_ERR_INVALID_ARG);
            return;
        }
        if (expected != account) {
            request->reply_error(RS_ERR_ACCOUNT_MISMATCH, 0, RS_FAIL_REASON_NONE, 0, "cloud_account_changed");
            return;
        }
        reply.write_u32(app);
        reply.write_u32(offset);
        reply.write_u32(offset + 1);
        reply.write_bool(true);
        reply.write_u32(1);
        reply.write_u32(12);
        reply.write_i64(123456);
        reply.write_str(std::string(40, '1'));
        reply.write_str("fixture.sav");
        if (offset > 0) reply.write_u8(0); // Trailing bytes are rejected.
        request->reply(reply.data());
    });
    REQUIRE(server.start_listen(path.string()));

    CSessions sessions;
    rs_runtime_config_t runtime{};
    runtime.header = RS_STRUCT_HEADER_INIT(rs_runtime_config_t);
    runtime.transport_mode = RS_TRANSPORT_IPC;
    REQUIRE(rs_runtime_create(&runtime, &sessions.runtime) == RS_OK);
    rs_session_config_t config{};
    config.header = RS_STRUCT_HEADER_INIT(rs_session_config_t);
    std::memcpy(config.profile_uuid, server_config.profile_uuid.data(), sizeof(config.profile_uuid));
    config.generation_uuid[0] = 0x13;
    const auto endpoint = path.string();
    config.ipc_socket_path = endpoint.c_str();
    REQUIRE(rs_session_create_ipc(sessions.runtime, &config, server_config.session_secret.data(), kIpcSecretBytes,
                                  nullptr, nullptr, &sessions.session) == RS_OK);

    const auto list = [&](uint32_t offset, rs_steam_id_t account_id, bool old_layout = false) {
        std::promise<CloudReply> promise;
        auto reply = promise.get_future();
        rs_cloud_list_request_t request{};
        request.header = RS_STRUCT_HEADER_INIT(rs_cloud_list_request_t);
        if (old_layout) request.header.struct_size = offsetof(rs_cloud_list_request_t, expected_account);
        request.app_id = 440;
        request.offset = offset;
        request.expected_account = account_id;
        rs_request_id_t id = 0;
        REQUIRE(rs_cloud_list(sessions.session, &request, &id, collect_cloud, &promise) == RS_OK);
        if (reply.wait_for(std::chrono::seconds(3)) != std::future_status::ready) {
            rs_session_destroy(sessions.session);
            sessions.session = nullptr;
            FAIL("RDSM store reply timed out");
            return CloudReply{};
        }
        return reply.get();
    };
    const auto result = list(0, account);
    CHECK(result.error == RS_OK);
    CHECK(result.name == "fixture.sav");
    CHECK(result.has_more);
    CHECK(list(0, account - 1).error == RS_ERR_ACCOUNT_MISMATCH);
    CHECK(list(0, account, true).error == RS_ERR_ACCOUNT_MISMATCH); // Legacy caller omitted the field.
    CHECK(list(1, account).error == RS_ERR_PROTOCOL);

    auto other_profile = config;
    other_profile.profile_uuid[0] ^= 0x4F;
    rs_session_t rejected = nullptr;
    CHECK(rs_session_create_ipc(sessions.runtime, &other_profile, server_config.session_secret.data(), kIpcSecretBytes,
                                 nullptr, nullptr, &rejected) != RS_OK);
    CHECK(rejected == nullptr);
    if (rejected) rs_session_destroy(rejected);
}
#endif
