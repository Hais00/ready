// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <ReadySteam/ReadySteamVersion.h>

namespace readysteam::host {

class HostApp final {
public:
    static int run(int argc, char** argv);
};

} // namespace readysteam::host
