// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "../Core/Session.hpp"

namespace ready::epic {
bool isPayloadOperation(std::string_view operation) noexcept;
JSON runPayload(Session& session, std::string_view operation, const JSON& options);
}
