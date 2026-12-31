// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "Session.hpp"

namespace ready::epic {
JSON library(Session& session);
JSON launchInfo(Session& session, const JSON& options);
}
