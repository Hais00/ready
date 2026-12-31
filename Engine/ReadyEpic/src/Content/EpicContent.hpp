// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "../Core/Session.hpp"

namespace ready::epic {

JSON fetchAssets(Session& session, std::string_view platform);
bool isContentOperation(std::string_view operation) noexcept;
JSON runContent(Session& session, std::string_view operation, const JSON& options);

// Present only exact, unambiguous Live matches for installed titles.
JSON contentVersions(const JSON& assets, const JSON& installations, std::string_view platform);

} // namespace ready::epic
