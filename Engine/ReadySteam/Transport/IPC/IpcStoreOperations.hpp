// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <cstdint>
#include <memory>
#include <span>

namespace readysteam::session { class ProfileSession; }

namespace readysteam::transport::ipc {
class IpcRequestContext;

// Returns false for message types owned by other parts of the session.
bool dispatch_store_operation(const std::shared_ptr<session::ProfileSession>& profile,
                              const std::shared_ptr<IpcRequestContext>& request,
                              std::span<const uint8_t> body);
}
