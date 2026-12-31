// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "Content/BuildPatch.hpp"

namespace ready::epic::cloud {
std::string writeManifest(const content::Manifest& manifest);
std::string writeChunk(std::string bytes, content::Chunk& descriptor);
}
