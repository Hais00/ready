// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "Session.hpp"

namespace ready::epic {
JSON dispatch(std::string_view operation, JSON credentials, const JSON& options,
              Transport transport = systemHTTPS, const JSON& configuration = nullptr,
              Cancelled cancelled = {}, Progress progress = {});
}
