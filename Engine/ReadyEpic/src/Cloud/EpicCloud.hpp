// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "Core/Session.hpp"

namespace ready::epic {
bool isCloudOperation(std::string_view operation);
JSON runCloud(Session& session, std::string_view operation, const JSON& options);
}
