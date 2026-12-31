// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <deque>

// Relative deltas stay authoritative. During continuous motion, sample
// between adjacent input positions on a regular frame timeline. A short
// buffer absorbs AppKit batching. Never extrapolate past real input.
class ReadyPointerTimeline {
public:
    struct Position { double x, y; };

    void reset(double x, double y) {
        latest = {x, y};
        history.clear();
        frameTime = 0;
    }

    void move(double dx, double dy, double maxX, double maxY, int64_t timestamp) {
        latest.x = std::clamp(latest.x + dx, 0.0, std::max(maxX, 0.0));
        latest.y = std::clamp(latest.y + dy, 0.0, std::max(maxY, 0.0));
        if (!history.empty() && (timestamp < history.back().time || timestamp - history.back().time > 50000000))
            reset(latest.x, latest.y);
        if (!history.empty() && timestamp == history.back().time) history.pop_back();
        history.push_back({timestamp, latest});
        while (history.size() > 64) history.pop_front();
    }

    Position sample(int64_t now, uint32_t milliHz, bool exact = false) {
        if (exact || !milliHz) {
            reset(latest.x, latest.y);
            return latest;
        }
        if (history.size() < 2) return latest;
        const int64_t period = 1000000000000LL / milliHz;
        const int64_t delay = std::clamp<int64_t>(period * 5 / 4, 8000000, 12000000);
        const int64_t delta = now - (frameTime + period);
        // Keep sub-frame wakeup jitter out of pointer velocity. Resynchronize
        // immediately after a missed tick, a pause, or a mode change.
        frameTime = std::abs(delta) < period / 2 ? frameTime + period + delta / 8 : now;
        const int64_t t = frameTime - delay;
        while (history.size() > 1 && history[1].time <= t) history.pop_front();
        if (history.size() == 1 || t <= history.front().time) return history.front().pos;
        const auto &a = history[0], &b = history[1];
        const double f = double(t - a.time) / double(b.time - a.time);
        return {a.pos.x + (b.pos.x - a.pos.x) * f, a.pos.y + (b.pos.y - a.pos.y) * f};
    }

    bool pending() const { return history.size() > 1; }

private:
    struct Sample { int64_t time; Position pos; };
    Position latest{};
    std::deque<Sample> history;
    int64_t frameTime = 0;
};
