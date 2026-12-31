// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "Core/Session.hpp"

namespace ready::epic {
bool isSocialOperation(std::string_view operation);
JSON runSocial(Session& session, std::string_view operation, const JSON& options);
}
