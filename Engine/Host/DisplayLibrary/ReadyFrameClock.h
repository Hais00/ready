// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <cstdint>

// Deadlines are in monotonic nanoseconds. Qt 6.7 schedules timers in whole
// milliseconds, so round the remaining time, never the frame period itself.
class ReadyFrameClock {
    static constexpr int64_t nsPerMs = 1000000;
    int64_t period = 0;
    int64_t deadline = 0;
public:
    static constexpr uint32_t rate(uint32_t milliHz) {
        return milliHz >= 1000 && milliHz <= 1000000 ? milliHz : 60000;
    }

    int nextDelayMs(int64_t now, uint32_t milliHz) {
        const auto hz = rate(milliHz);
        const int64_t interval = (1000000000000LL + hz / 2) / hz;
        if (interval != period) {
            period = interval;
            deadline = now;
        }
        deadline += period;
        if (deadline <= now) {
            // Drop old deadlines after a stall. Allow one immediate tick,
            // without rendering a burst to catch up with the wall clock.
            deadline += ((now - deadline) / period) * period;
            return 0;
        }
        return int((deadline - now + nsPerMs / 2) / nsPerMs);
    }
};
