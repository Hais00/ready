// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <cstdint>

namespace ready::library {

// Each payload contains one UTF-8 line without a terminating newline.
// The owner can set draw, backdrop and osd to 0 or 1, send scale and cursor
// in logical coordinates, and seal a group of changes with revision <uint64>.
// overlay <0|1> <CLOCK_UPTIME_RAW nanoseconds> <initial opacity> uses the
// same transition duration as the owner. Frame revision is initially zero.
//
// In scanout mode, where games share the card with the library:
// game <0|1>        A game session is on the monitor. While it is and no menu is wanted
//                   the client draws nothing, and the game's pictures go there directly.
// overlay           As above. The client composes over the game's live picture from the
//                   first frame until the closing transition has ended.
// configure <width> <height> <millihertz> [connector]
//                   Another mode, zeros for the output's own. Answered by "configured".
enum ClientMessageKind : uint32_t {
    clientCommand = 1, // Owner to client. Includes the existing Ready input lines.
    clientAction = 2,   // Client to owner. "action {json}".
    clientError = 3,    // Client to owner. Diagnostic text.
    clientState = 4,    // Client to owner. "(ready|page) {page,modal}" after a frame.
    clientStats = 5,    // Client to owner. One READY_LIBRARY_CLIENT cadence line, at most 512 bytes.
    // Client to owner, scanout mode only. "shown <revision>" once per revision, and
    // "monitor <width> <height> <millihertz>" at the start, zeros without a monitor,
    // then "display-capabilities {connector,mode,modes,connectors}", both again after a
    // change of the mode. "direct <0|1>": a game's own picture is on the monitor.
    // "overlay-shown <0|1>": the menu has reached it, or it is the game's again.
    // "configured <0 or a negative Linux error>": -22 when the monitor has no such mode.
    clientShown = 6,
};

} // namespace ready::library
