// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "RHGOverlayTransition.h"

// Use the same timeline as AppKit's live game overlay. A change of direction
// keeps the previous curve until the new one starts.
class ReadyGameOverlayMotion {
public:
    bool targetVisible() const { return current.to != 0; }

    void setVisible(bool visible, double now)
    {
        if (targetVisible() == visible) return;
        const double start = now + RHG_OVERLAY_TRANSITION_LEAD_SECONDS;
        if (now >= current.began) previous = current;
        current = {RHGOverlayTransitionValue(previous, start), visible ? 1.0 : 0.0,
                   start, RHG_OVERLAY_TRANSITION_SECONDS};
    }

    float progress(double now) const
    {
        return static_cast<float>(RHGOverlayTransitionTrackValue(current, previous, now));
    }

private:
    RHGOverlayTransition current = {};
    RHGOverlayTransition previous = {};
};
