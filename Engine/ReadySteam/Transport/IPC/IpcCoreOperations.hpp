// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "IPC/IpcSessionCodec.hpp"
#include <ReadySteam/ReadySteam.h>

#include <array>
#include <memory>

namespace readysteam::session { class ProfileSession; }

namespace readysteam::transport::ipc {
class IpcRequestContext;

struct WireInstallPlan {
    rs_install_plan_t result{};
    std::vector<rs_selected_depot_t> depots;
    std::vector<rs_launch_entry_t> launch;
    std::vector<std::array<std::string, 7>> launch_strings;
};

bool encode_install_plan(BinaryWriter& output, const rs_install_plan_t& result);
bool decode_install_plan(BinaryReader& input, WireInstallPlan& result);
bool dispatch_core_operation(
    const std::shared_ptr<session::ProfileSession>& session,
    const std::shared_ptr<IpcRequestContext>& request,
    std::span<const uint8_t> body);
} // namespace readysteam::transport::ipc
