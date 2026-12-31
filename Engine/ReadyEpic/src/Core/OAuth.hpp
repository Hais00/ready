// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "Session.hpp"

namespace ready::epic {
bool isOAuthOperation(std::string_view operation);
JSON runOAuth(std::string_view operation, const JSON& configuration, const JSON& credentials,
              const JSON& options, Transport transport, Cancelled cancelled);
}
